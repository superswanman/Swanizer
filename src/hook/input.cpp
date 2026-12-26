// 仮想のマウスとキーボード。共有メモリの入力を、OSのキューから来たように対象へ返す。
// 対応していない経路では黙って別の方法に切り替えず、セッションを止める。
#include "hook/state.h"

#include <utility>
#include <windowsx.h>

#include <algorithm>
#include <deque>

namespace hook {
namespace {

using namespace swan;

HANDLE g_inputEvent = nullptr;

#define ORIG(name) decltype(&::name) o_##name = nullptr
ORIG(GetMessageW);
ORIG(GetMessageA);
ORIG(PeekMessageW);
ORIG(PeekMessageA);
BOOL(WINAPI* o_NtPeekMessage)(LPMSG, HWND, UINT, UINT, UINT, BOOL) = nullptr;
ORIG(WaitMessage);
ORIG(MsgWaitForMultipleObjects);
ORIG(MsgWaitForMultipleObjectsEx);
ORIG(GetQueueStatus);
ORIG(GetInputState);
ORIG(TranslateMessage);
ORIG(GetKeyState);
ORIG(GetAsyncKeyState);
ORIG(GetKeyboardState);
ORIG(SetKeyboardState);
ORIG(GetCursorPos);
ORIG(SetCursorPos);
ORIG(ClipCursor);
ORIG(GetClipCursor);
ORIG(GetCursorInfo);
ORIG(SetCapture);
ORIG(ReleaseCapture);
ORIG(GetCapture);
ORIG(TrackMouseEvent);
ORIG(WindowFromPoint);
ORIG(GetMessagePos);
ORIG(GetMessageTime);
ORIG(GetRawInputData);
ORIG(GetRawInputBuffer);
ORIG(SendInput);
ORIG(DragDetect);
ORIG(TrackPopupMenu);
ORIG(TrackPopupMenuEx);
ORIG(EndMenu);
#undef ORIG

struct Pending {
    MSG msg{};
    wchar_t character = 0;  // VK_PACKETの文字
};

struct InputThread {
    std::deque<Pending> pending;
    Pending last;              // 最後に渡した仮想のメッセージ
    Pending lastKey;           // 最後に渡した仮想のキー。文字に変換する前に、別のメッセージが取り出されることがある
    bool lastVirtual = false;  // GetMessageTimeが、どちらの値を返すか
    LONG position = 0;         // 最後にメッセージを渡した時点の、仮想カーソルの位置
    HWND leave = nullptr;      // WM_MOUSELEAVEを待つ窓
    Shared* unmarked = nullptr;  // 窓の印を外し終えたセッション
    HHOOK cbt = nullptr;         // 人のクリックによるアクティブ化を断る、このスレッドだけのフック
    HHOOK mouse = nullptr;       // 人のマウス入力を捨てる、このスレッドだけのフック
    HWND clickWindow = nullptr;
    UINT clickMessage = 0;
    DWORD clickTime = 0;
    POINT clickPoint{};
    // タイトルバーや枠の操作
    HWND frame = nullptr;
    int frameHit = 0;
    POINT frameStart{};
    RECT frameRect{};
    bool altTap = false;  // Alt（またはF10）だけが押され、離されるのを待っている
    bool direct = false;  // 次のNtUserPeekMessageは、このDLLが本物のキューを見るための呼び出し
    const Shared* session = nullptr;  // このスレッドが参加しているセッション
    LONG taken = 0;       // 最後に取り出した入力の、次の位置
    DWORD noted = 0;      // メッセージを見ていることを、最後にWindowsへ伝えた時刻
};

thread_local InputThread* t_input = nullptr;

InputThread& Input() {
    if (!t_input) t_input = new InputThread;  // DLLは終了まで残るので、解放しない
    return *t_input;
}

void Unsupported(HookId id) { Stop(g_shared, kUnsupported, id); }

POINT Cursor() { return UnpackPoint(g_shared->cursor); }

HWND ToWindow(LONG value) { return static_cast<HWND>(LongToHandle(value)); }

// ---- 入力先の決定 ----

struct HitContext {
    POINT point;
    HWND found;
};

// セッション内のトップレベルウィンドウを手前から調べる。人の窓に隠れていても構わない。
HWND HitTopLevel(POINT p) {
    HitContext c{p, nullptr};
    EnumWindows(
        [](HWND h, LPARAM param) -> BOOL {
            auto& ctx = *reinterpret_cast<HitContext*>(param);
            RECT r;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (!Contains(g_shared, pid) || !IsWindowVisible(h) || IsIconic(h) ||
                !GetWindowRect(h, &r) || !PtInRect(&r, ctx.point)) {
                return TRUE;
            }
            constexpr LONG kClickThrough = WS_EX_TRANSPARENT | WS_EX_LAYERED;
            if ((GetWindowLongW(h, GWL_EXSTYLE) & kClickThrough) == kClickThrough) return TRUE;
            ctx.found = h;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&c));
    return c.found;
}

// 子ウィンドウをたどる。自分のスレッドの窓にはWM_NCHITTESTを尋ね、透過する窓は飛ばす。
// askがfalseなら尋ねずに位置だけで決める（入力先のスレッドを調べる場合）。
HWND HitWindow(HWND parent, POINT p, LRESULT& hit, bool ask = true) {
    RECT client;
    GetClientRect(parent, &client);
    MapWindowPoints(parent, nullptr, reinterpret_cast<POINT*>(&client), 2);
    if (PtInRect(&client, p)) {
        for (HWND c = GetWindow(parent, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
            RECT r;
            if (!IsWindowVisible(c) || !IsWindowEnabled(c) || !GetWindowRect(c, &r) ||
                !PtInRect(&r, p)) {
                continue;
            }
            if (HWND found = HitWindow(c, p, hit, ask)) return found;
        }
    }
    hit = HTCLIENT;
    if (ask && OwnedBy(parent, GetCurrentThreadId())) {
        hit = SendMessageW(parent, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y));
        if (hit == HTTRANSPARENT) return nullptr;
    }
    return parent;
}

bool IsKeyEvent(const InputEvent& e) {
    return e.type == kEventKeyDown || e.type == kEventKeyUp || e.type == kEventChar;
}

// 行き先がなく、届かなかった入力を数える。sendがエラーにする。離す操作は、押した窓が閉じれば
// 行き先がなくて普通。移動も、窓のない所を通ることがある。
void Drop(const InputEvent& e) {
    if (e.type == kEventKeyUp || e.type == kEventButtonUp || e.type == kEventMove) return;
    InterlockedIncrement(&g_shared->dropped);
}

// この入力を処理すべきスレッド。行き先がなければ0。
DWORD Route(const InputEvent& e) {
    if (!IsKeyEvent(e)) {
        HWND h = VirtualCapture();
        LRESULT hit = 0;
        if (!h) h = HitTopLevel({e.x, e.y});
        if (h && !VirtualCapture()) h = HitWindow(h, {e.x, e.y}, hit, false);
        if (h) return GetWindowThreadProcessId(h, nullptr);
    }
    const HWND fg = ToWindow(g_shared->foreground);
    return fg && IsWindow(fg) ? GetWindowThreadProcessId(fg, nullptr) : 0;
}

// ---- RawInput ----

constexpr LPARAM kRawMagic = 0x53570000;
RAWINPUT g_raw[256];
volatile LONG g_rawNext = 0;

bool IsVirtualRaw(LPARAM l) { return (l & ~static_cast<LPARAM>(0xFF)) == kRawMagic; }

// 登録はWindowsが持つ本物の一覧を使う。注入前に済んだ登録にも対応できる。
bool FindRaw(USHORT usage, RAWINPUTDEVICE& out) {
    RAWINPUTDEVICE list[64];
    UINT count = 64;
    const UINT got = GetRegisteredRawInputDevices(list, &count, sizeof(RAWINPUTDEVICE));
    if (got == static_cast<UINT>(-1)) return false;
    for (UINT i = 0; i < got; ++i) {
        if (list[i].usUsagePage == 1 && list[i].usUsage == usage) {
            out = list[i];
            return true;
        }
    }
    return false;
}

Pending Make(HWND h, UINT m, WPARAM w, LPARAM l, const InputEvent& e, wchar_t character) {
    Pending p;
    p.msg.hwnd = h;
    p.msg.message = m;
    p.msg.wParam = w;
    p.msg.lParam = l;
    p.msg.time = e.time;
    p.msg.pt = {e.x, e.y};
    p.character = character;
    return p;
}

void Push(HWND h, UINT m, WPARAM w, LPARAM l, const InputEvent& e, wchar_t character = 0) {
    Input().pending.push_back(Make(h, m, w, l, e, character));
}

// 同じプロセスの別スレッドあてのメッセージ。RawInputの登録先は、入力先の窓とは別のスレッドのことがある。
struct Inbox {
    SRWLOCK lock = SRWLOCK_INIT;
    std::deque<std::pair<DWORD, Pending>> items;
    volatile LONG count = 0;
};
Inbox g_inbox;

void PushTo(DWORD tid, const Pending& p) {
    AcquireSRWLockExclusive(&g_inbox.lock);
    // 受け取らないスレッドのために、際限なくためない
    if (g_inbox.items.size() >= 1024) g_inbox.items.pop_front();
    g_inbox.items.emplace_back(tid, p);
    g_inbox.count = static_cast<LONG>(g_inbox.items.size());
    ReleaseSRWLockExclusive(&g_inbox.lock);
    SetEvent(g_inputEvent);
}

bool InboxHas(DWORD tid) {
    if (!g_inbox.count) return false;
    AcquireSRWLockShared(&g_inbox.lock);
    const bool found = std::any_of(g_inbox.items.begin(), g_inbox.items.end(),
                                   [&](const auto& i) { return i.first == tid; });
    ReleaseSRWLockShared(&g_inbox.lock);
    return found;
}

void ReceiveInbox() {
    if (!g_inbox.count) return;
    const DWORD tid = GetCurrentThreadId();
    AcquireSRWLockExclusive(&g_inbox.lock);
    for (auto it = g_inbox.items.begin(); it != g_inbox.items.end();) {
        if (it->first == tid) {
            Input().pending.push_back(it->second);
            it = g_inbox.items.erase(it);
        } else {
            ++it;
        }
    }
    g_inbox.count = static_cast<LONG>(g_inbox.items.size());
    ReleaseSRWLockExclusive(&g_inbox.lock);
}

// 登録があればWM_INPUTを積む。通常のメッセージも必要ならtrue。
bool PushRaw(USHORT usage, RAWINPUT raw, const InputEvent& e) {
    RAWINPUTDEVICE device{};
    if (!FindRaw(usage, device)) return true;
    const DWORD tid = GetCurrentThreadId();
    HWND target = device.hwndTarget ? device.hwndTarget : FocusOf(tid);
    if (!target) target = ActiveOf(tid);
    if (target) {
        DWORD pid = 0;
        const DWORD owner = GetWindowThreadProcessId(target, &pid);
        if (pid != GetCurrentProcessId()) {
            Unsupported(kHookCrossThread);
            return false;
        }
        // 装置のハンドルは、Windowsが注入された入力に使うのと同じNULLのままにする
        raw.header.wParam = RIM_INPUT;
        const LONG slot = InterlockedIncrement(&g_rawNext) & 0xFF;
        g_raw[slot] = raw;
        if (owner == tid) Push(target, WM_INPUT, RIM_INPUT, kRawMagic | slot, e);
        else PushTo(owner, Make(target, WM_INPUT, RIM_INPUT, kRawMagic | slot, e, 0));
    }
    return (device.dwFlags & RIDEV_NOLEGACY) != RIDEV_NOLEGACY;
}

// ---- 入力の展開 ----

bool Down(int vk) { return (g_shared->syncKeys[vk] & 0x80) != 0; }

void SetSync(int vk, bool down) {
    volatile uint8_t& key = g_shared->syncKeys[vk];
    if (down && !(key & 0x80)) key = static_cast<uint8_t>((key ^ 1) | 0x80);
    if (!down) key = static_cast<uint8_t>(key & 1);
}

WORD MouseKeys() {
    WORD k = 0;
    if (Down(VK_LBUTTON)) k |= MK_LBUTTON;
    if (Down(VK_RBUTTON)) k |= MK_RBUTTON;
    if (Down(VK_MBUTTON)) k |= MK_MBUTTON;
    if (Down(VK_XBUTTON1)) k |= MK_XBUTTON1;
    if (Down(VK_XBUTTON2)) k |= MK_XBUTTON2;
    if (Down(VK_SHIFT)) k |= MK_SHIFT;
    if (Down(VK_CONTROL)) k |= MK_CONTROL;
    return k;
}

struct ButtonInfo {
    int vk;
    UINT down;
    UINT up;
    USHORT rawDown;
    USHORT rawUp;
    WORD x;
};
constexpr ButtonInfo kButtons[] = {
    {VK_LBUTTON, WM_LBUTTONDOWN, WM_LBUTTONUP, RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP, 0},
    {VK_RBUTTON, WM_RBUTTONDOWN, WM_RBUTTONUP, RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP, 0},
    {VK_MBUTTON, WM_MBUTTONDOWN, WM_MBUTTONUP, RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, 0},
    {VK_XBUTTON1, WM_XBUTTONDOWN, WM_XBUTTONUP, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP, XBUTTON1},
    {VK_XBUTTON2, WM_XBUTTONDOWN, WM_XBUTTONUP, RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP, XBUTTON2},
};

void SetVirtualCapture(HWND h) {
    InterlockedExchange(&g_shared->capture, static_cast<LONG>(HandleToLong(h)));
}

// 標準の移動、サイズ変更、枠のボタンは、カーネル内で本物のマウスを追うため自前で行う。
void BeginFrame(HWND h, int hit, POINT p) {
    // タイトルバーではWM_MOUSEACTIVATEの答えがMA_NOACTIVATEになり、標準処理がここで切り替える
    if (hit == HTCAPTION) {
        ActivateLocal(GetAncestor(h, GA_ROOT));
        RaiseAmongTargets(GetAncestor(h, GA_ROOT));
    }
    InputThread& t = Input();
    t.frame = h;
    t.frameHit = hit;
    t.frameStart = p;
    GetWindowRect(h, &t.frameRect);
    SetVirtualCapture(h);
    if (hit != HTCLOSE && hit != HTMINBUTTON && hit != HTMAXBUTTON) {
        SendMessageW(h, WM_ENTERSIZEMOVE, 0, 0);
    }
}

void ContinueFrame(const InputEvent& e) {
    InputThread& t = Input();
    const HWND h = t.frame;
    const int hit = t.frameHit;
    const bool button = hit == HTCLOSE || hit == HTMINBUTTON || hit == HTMAXBUTTON;
    if (!button && e.type == kEventMove) {
        RECT r = t.frameRect;
        const LONG dx = e.x - t.frameStart.x, dy = e.y - t.frameStart.y;
        if (hit == HTCAPTION) OffsetRect(&r, dx, dy);
        if (hit == HTLEFT || hit == HTTOPLEFT || hit == HTBOTTOMLEFT) r.left += dx;
        if (hit == HTRIGHT || hit == HTTOPRIGHT || hit == HTBOTTOMRIGHT) r.right += dx;
        if (hit == HTTOP || hit == HTTOPLEFT || hit == HTTOPRIGHT) r.top += dy;
        if (hit == HTBOTTOM || hit == HTBOTTOMLEFT || hit == HTBOTTOMRIGHT) r.bottom += dy;
        SetWindowPos(h, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }
    if (e.type != kEventButtonUp || e.data != VK_LBUTTON) return;
    t.frame = nullptr;
    SetVirtualCapture(nullptr);
    if (!button) {
        SendMessageW(h, WM_EXITSIZEMOVE, 0, 0);
        return;
    }
    const LPARAM at = MAKELPARAM(e.x, e.y);
    if (SendMessageW(h, WM_NCHITTEST, 0, at) != hit) return;  // 離す前に外れたら取り消し
    const WPARAM command = hit == HTCLOSE       ? SC_CLOSE
                           : hit == HTMINBUTTON ? SC_MINIMIZE
                           : IsZoomed(h)        ? SC_RESTORE
                                                : SC_MAXIMIZE;
    SendMessageW(h, WM_SYSCOMMAND, command, at);
}

bool IsFrameHit(LRESULT hit) {
    return hit == HTCAPTION || (hit >= HTLEFT && hit <= HTBOTTOMRIGHT) || hit == HTCLOSE ||
           hit == HTMINBUTTON || hit == HTMAXBUTTON;
}

void ExpandMouse(const InputEvent& e) {
    InputThread& t = Input();
    const ButtonInfo* button = nullptr;
    const bool isDown = e.type == kEventButtonDown;
    RAWINPUT raw{};
    raw.header.dwType = RIM_TYPEMOUSE;
    raw.header.dwSize = sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE);
    raw.data.mouse.usFlags = MOUSE_MOVE_RELATIVE;
    if (isDown || e.type == kEventButtonUp) {
        for (const ButtonInfo& b : kButtons) {
            if (b.vk == static_cast<int>(e.data)) button = &b;
        }
        if (!button) return;
        SetSync(button->vk, isDown);
        t.altTap = false;
        raw.data.mouse.usButtonFlags = isDown ? button->rawDown : button->rawUp;
    } else if (e.type == kEventWheel) {
        raw.data.mouse.usButtonFlags = RI_MOUSE_WHEEL;
        raw.data.mouse.usButtonData = static_cast<USHORT>(static_cast<SHORT>(e.data));
    } else {
        raw.data.mouse.lLastX = e.dx;
        raw.data.mouse.lLastY = e.dy;
    }
    if (!PushRaw(2, raw, e)) return;

    if (t.frame && IsWindow(t.frame)) {
        ContinueFrame(e);
        return;
    }
    t.frame = nullptr;

    const POINT p = {e.x, e.y};
    const HWND capture = VirtualCapture();
    LRESULT hit = HTCLIENT;
    HWND h = capture;
    if (!h) {
        const HWND top = HitTopLevel(p);
        if (!top || !IsWindowEnabled(top)) return;  // モーダルの親など
        h = HitWindow(top, p, hit);
    }
    if (t.leave && t.leave != h) {
        Push(t.leave, WM_MOUSELEAVE, 0, 0, e);
        t.leave = nullptr;
    }
    if (!h || hit == HTNOWHERE || hit == HTERROR) return;
    if (!OwnedBy(h, GetCurrentThreadId())) {
        Unsupported(kHookCrossThread);
        return;
    }
    if (e.type == kEventWheel) {
        Push(h, WM_MOUSEWHEEL, MAKEWPARAM(MouseKeys(), static_cast<SHORT>(e.data)),
             MAKELPARAM(p.x, p.y), e);
        return;
    }

    UINT m = WM_MOUSEMOVE;
    if (button) m = isDown ? button->down : button->up;
    const HWND root = GetAncestor(h, GA_ROOT);
    if (isDown && button->vk == VK_LBUTTON) {
        // これらはカーネル内で本物のマウスを追い続けるため、始めさせない
        wchar_t cls[32] = L"";
        GetClassNameW(h, cls, 32);
        if (hit == HTVSCROLL || hit == HTHSCROLL || !lstrcmpiW(cls, L"ScrollBar")) {
            Unsupported(kHookScrollBar);
            return;
        }
    }
    if (isDown && !capture) {
        const LRESULT answer = SendMessageW(h, WM_MOUSEACTIVATE, reinterpret_cast<WPARAM>(root),
                                            MAKELPARAM(hit, m));
        if (answer != MA_NOACTIVATE && answer != MA_NOACTIVATEANDEAT) {
            ActivateLocal(root);
            RaiseAmongTargets(root);
        }
        if (answer == MA_ACTIVATEANDEAT || answer == MA_NOACTIVATEANDEAT) return;
    }
    if (!capture) {
        SendMessageW(h, WM_SETCURSOR, reinterpret_cast<WPARAM>(h), MAKELPARAM(hit, m));
    }
    if (isDown) {
        const bool twice = t.clickWindow == h && t.clickMessage == m &&
                           e.time - t.clickTime <= GetDoubleClickTime() &&
                           abs(p.x - t.clickPoint.x) <= GetSystemMetrics(SM_CXDOUBLECLK) / 2 &&
                           abs(p.y - t.clickPoint.y) <= GetSystemMetrics(SM_CYDOUBLECLK) / 2;
        t.clickWindow = twice ? nullptr : h;
        t.clickMessage = m;
        t.clickTime = e.time;
        t.clickPoint = p;
        // DOWN、UP、DBLCLKの番号は、どのボタンでもこの順に並ぶ
        if (twice && (hit != HTCLIENT || (GetClassLongPtrW(h, GCL_STYLE) & CS_DBLCLKS))) m += 2;
    }
    if (hit == HTCLIENT) {
        POINT c = p;
        ScreenToClient(h, &c);
        Push(h, m, MAKEWPARAM(MouseKeys(), button ? button->x : 0), MAKELPARAM(c.x, c.y), e);
        return;
    }
    wchar_t cls[16] = L"";
    GetClassNameW(h, cls, 16);
    if (m == WM_LBUTTONDOWN && IsFrameHit(hit) && !lstrcmpW(cls, L"#32770")) {
        // ダイアログの標準処理は、差し替えたDefWindowProcを通らない可能性がある
        BeginFrame(h, static_cast<int>(hit), p);
        return;
    }
    const UINT nc = m >= WM_XBUTTONDOWN ? m - WM_XBUTTONDOWN + WM_NCXBUTTONDOWN
                                        : m - WM_MOUSEMOVE + WM_NCMOUSEMOVE;
    Push(h, nc, MAKEWPARAM(hit, button ? button->x : 0), MAKELPARAM(p.x, p.y), e);
}

void ExpandKey(const InputEvent& e) {
    const DWORD tid = GetCurrentThreadId();
    const bool down = e.type != kEventKeyUp;
    const bool packet = e.type == kEventChar;
    const int vk = packet ? VK_PACKET : static_cast<int>(e.data & 0xFF);
    const bool was = !packet && Down(vk);
    const UINT scan = packet ? 0 : MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    const bool extended = (e.flags & kKeyExtended) != 0;
    if (packet || (vk != VK_MENU && down)) Input().altTap = false;
    if (!packet && down && !was && (vk == VK_MENU || vk == VK_F10)) Input().altTap = true;
    if (!packet) {
        SetSync(vk, down);
        if (vk == VK_SHIFT) SetSync(VK_LSHIFT, down);
        if (vk == VK_CONTROL) SetSync(VK_LCONTROL, down);
        if (vk == VK_MENU) SetSync(VK_LMENU, down);
        // Altだけを伴うキーは、システムキーとして届く
        const bool sys = (Down(VK_MENU) || vk == VK_MENU || vk == VK_F10) && !Down(VK_CONTROL);
        RAWINPUT raw{};
        raw.header.dwType = RIM_TYPEKEYBOARD;
        raw.header.dwSize = sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD);
        raw.data.keyboard.MakeCode = static_cast<USHORT>(scan);
        raw.data.keyboard.Flags =
            static_cast<USHORT>((down ? RI_KEY_MAKE : RI_KEY_BREAK) | (extended ? RI_KEY_E0 : 0));
        raw.data.keyboard.VKey = static_cast<USHORT>(vk);
        raw.data.keyboard.Message = sys ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP)
                                        : (down ? WM_KEYDOWN : WM_KEYUP);
        if (!PushRaw(6, raw, e)) return;
    }
    HWND h = FocusOf(tid);
    bool sys = !packet && (Down(VK_MENU) || vk == VK_MENU || vk == VK_F10) && !Down(VK_CONTROL);
    if (!h) {
        h = ActiveOf(tid);
        sys = true;
    }
    if (!h) {
        Drop(e);
        return;
    }
    LPARAM l = 1 | (static_cast<LPARAM>(scan & 0xFF) << 16);
    if (extended) l |= 1 << 24;
    if (sys && Down(VK_MENU)) l |= 1 << 29;
    if (was || !down) l |= 1 << 30;
    if (!down) l |= static_cast<LPARAM>(static_cast<LONG>(0x80000000));
    const UINT m = sys ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP) : (down ? WM_KEYDOWN : WM_KEYUP);
    Push(h, m, static_cast<WPARAM>(vk), l, e, packet ? static_cast<wchar_t>(e.data) : 0);
}

bool QueueEmpty() { return g_shared->head == g_shared->tail; }

// 先頭の入力が自分あてなら取り出して展開する。順序を守るため、他のスレッドあてなら待つ。
bool Pump() {
    InputThread& t = Input();
    while (t.pending.empty()) {
        const LONG head = g_shared->head;
        if (head == g_shared->tail) {
            ResetEvent(g_inputEvent);
            if (!QueueEmpty()) SetEvent(g_inputEvent);  // 直前に追加された場合
            return false;
        }
        const InputEvent e =
            const_cast<const InputEvent&>(g_shared->events[static_cast<ULONG>(head) % kEventCapacity]);
        const DWORD tid = Route(e);
        if (tid && tid != GetCurrentThreadId()) return false;
        // 取り出せた場合だけ、写した内容が有効
        if (InterlockedCompareExchange(&g_shared->head, head + 1, head) != head) continue;
        if (!tid) {
            Drop(e);
            continue;
        }
        t.taken = head + 1;
        IsKeyEvent(e) ? ExpandKey(e) : ExpandMouse(e);
        if (!Active()) return !t.pending.empty();
    }
    return true;
}

bool HasInput() {
    if (!Input().pending.empty() || InboxHas(GetCurrentThreadId())) return true;
    const LONG head = g_shared->head;
    if (head == g_shared->tail) return false;
    const InputEvent e =
        const_cast<const InputEvent&>(g_shared->events[static_cast<ULONG>(head) % kEventCapacity]);
    const DWORD tid = Route(e);
    return !tid || tid == GetCurrentThreadId();
}

// ---- メッセージの取得 ----

bool IsInputMessage(UINT m) {
    return (m >= WM_KEYFIRST && m <= WM_KEYLAST) || (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) ||
           (m >= WM_NCMOUSEMOVE && m <= WM_NCXBUTTONDBLCLK) || m == WM_INPUT;
}

bool InRange(UINT m, UINT lo, UINT hi) { return (!lo && !hi) || (m >= lo && m <= hi); }

bool WantsInput(UINT lo, UINT hi) {
    if (!lo && !hi) return true;
    const auto overlaps = [&](UINT a, UINT b) { return lo <= b && hi >= a; };
    return overlaps(WM_KEYFIRST, WM_KEYLAST) || overlaps(WM_MOUSEFIRST, WM_MOUSELAST) ||
           overlaps(WM_NCMOUSEMOVE, WM_NCXBUTTONDBLCLK) || overlaps(WM_INPUT, WM_INPUT) ||
           overlaps(WM_MOUSELEAVE, WM_MOUSELEAVE);
}

bool MatchWindow(HWND filter, HWND h) {
    if (!filter) return true;
    if (filter == reinterpret_cast<HWND>(static_cast<LONG_PTR>(-1))) return !h;
    return h == filter || IsChild(filter, h);
}

bool TakeVirtual(MSG* msg, HWND h, UINT lo, UINT hi, bool remove, bool ansi) {
    InputThread& t = Input();
    ReceiveInbox();
    if (t.pending.empty() && (!WantsInput(lo, hi) || !Pump())) return false;
    for (auto it = t.pending.begin(); it != t.pending.end(); ++it) {
        if (!InRange(it->msg.message, lo, hi) || !MatchWindow(h, it->msg.hwnd)) continue;
        *msg = it->msg;
        if (ansi && (msg->message == WM_CHAR || msg->message == WM_SYSCHAR)) {
            const wchar_t wide = static_cast<wchar_t>(msg->wParam);
            char narrow[4] = {};
            const int n = WideCharToMultiByte(CP_ACP, 0, &wide, 1, narrow, 4, nullptr, nullptr);
            msg->wParam = n == 1 ? static_cast<BYTE>(narrow[0])
                                 : MAKEWORD(narrow[1], narrow[0]);
        }
        if (remove) {
            t.last = *it;
            t.lastVirtual = true;
            t.position = PackPoint(it->msg.pt);
            if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) t.lastKey = *it;
            t.pending.erase(it);
            InterlockedIncrement(&g_shared->delivered);
        }
        return true;
    }
    return false;
}

// 本物の入力か。アプリが自分で投函したメッセージは、出どころが「不明」になる。
bool IsRealInput(const MSG& m) {
    if (!IsInputMessage(m.message)) return false;
    if (m.message == WM_INPUT) return true;
    INPUT_MESSAGE_SOURCE source{};
    return GetCurrentInputMessageSource(&source) && source.originId != IMO_UNAVAILABLE;
}

using PeekFn = decltype(&::PeekMessageW);

BOOL RealPeek(PeekFn peek, MSG* msg, HWND h, UINT lo, UINT hi, UINT flags) {
    Input().direct = true;
    const BOOL found = peek(msg, h, lo, hi, flags);
    Input().direct = false;  // user32の判断で、カーネルまで行かないことがある
    return found;
}

// 人の操作による、本物のアクティブ化と最小化を断る。
// クリックでは、入力を捨てていても、その前にカーネルが窓をアクティブにする。WS_EX_NOACTIVATEでは防げず、
// AIの入力先まで動く（実機で確認）。操作中の対象は本物のアクティブにならないので、切り替えなども含めて断る。
// 最小化と復元は、対象が自分でするもの（kShowProp）だけを通す。Win+Dなどは対象の外から届く。
LRESULT CALLBACK RefuseHuman(int code, WPARAM w, LPARAM l) {
    if (code == HCBT_ACTIVATE && Active()) return 1;
    if (code == HCBT_MINMAX && Active()) {
        const HWND h = reinterpret_cast<HWND>(w);
        const LONG own = HandleToLong(GetPropW(h, kShowProp));
        if (own == 2) RemovePropW(h, kShowProp);
        if (!own && !(GetWindowLongW(h, GWL_STYLE) & WS_CHILD)) return 1;
    }
    return CallNextHookEx(nullptr, code, w, l);
}

// メッセージとして取り出してから捨てるのでは遅い。カーネルはその前に、クリック先の窓へWM_MOUSEACTIVATEと
// WM_SETCURSORを直接送る。Unityでは、その間にAIが開いたメニューが閉じた（実機で確認。理由は推測）。
LRESULT CALLBACK DropMouse(int code, WPARAM w, LPARAM l) {
#ifdef SWAN_TRACE
    // 調査用: カーネルが、人のマウスを窓のどの部分と判断したか。変わったときだけ残す
    if (code >= 0) {
        const auto& s = *reinterpret_cast<const MOUSEHOOKSTRUCT*>(l);
        static thread_local WPARAM lastMessage;
        static thread_local UINT lastHit;
        if (std::exchange(lastMessage, w) != w || std::exchange(lastHit, s.wHitTestCode) != s.wHitTestCode) {
            lastHit = s.wHitTestCode;
            char line[160];
            sprintf_s(line, "MOUSE h=%p m=%X hit=%u at=%ld,%ld", s.hwnd, static_cast<UINT>(w), s.wHitTestCode, s.pt.x, s.pt.y);
            TraceLine(line);
        }
    }
#endif
    if (code >= 0 && Active() && !RealForegroundIsOurs()) {
        InterlockedIncrement(&g_shared->blocked);
        return 1;
    }
    return CallNextHookEx(nullptr, code, w, l);
}

// 参加中のセッションが終わっていれば、仮想の状態を片付けて本物に合わせる。始まっていれば参加する。
void SyncSession() {
    InputThread& t = Input();
    const bool active = Active();
    if (t.session && (!active || t.session != g_shared)) {
        const bool same = t.session == g_shared;
        t.session = nullptr;
        // 一時的に固まっていた制御側が戻っても、同じセッションでは再開しない
        if (same) Stop(g_shared, kControllerLost, 0);
        if (t.cbt) UnhookWindowsHookEx(t.cbt);
        if (t.mouse) UnhookWindowsHookEx(t.mouse);
        t.cbt = t.mouse = nullptr;
        t.pending.clear();
        t.lastVirtual = t.altTap = false;
        t.lastKey = {};
        t.leave = nullptr;
        t.taken = 0;
        const HWND frame = t.frame;
        t.frame = nullptr;
        const HWND capture = same ? VirtualCapture() : nullptr;
        if (OwnedBy(capture, GetCurrentThreadId())) {
            // 途中のドラッグは、離したことにせず取り消す
            SetVirtualCapture(nullptr);
            SendMessageW(capture, WM_CANCELMODE, 0, 0);
            SendMessageW(capture, WM_CAPTURECHANGED, 0, 0);
        }
        if (frame && IsWindow(frame)) SendMessageW(frame, WM_EXITSIZEMOVE, 0, 0);
        LeaveLocal();
        LeaveClipboard();
    }
    // 参加する前に終わった場合や、別のスレッドが印を付けた場合もあるので、参加とは別に見る
    if (!active && t.unmarked != g_shared) {
        t.unmarked = g_shared;
        UnmarkWindows();
    }
    if (active && !t.session && Active()) {
        t.session = g_shared;
        t.position = g_shared->cursor;
        MarkWindows();
        GateDropTargets();
        t.cbt = SetWindowsHookExW(WH_CBT, RefuseHuman, nullptr, GetCurrentThreadId());
        t.mouse = SetWindowsHookExW(WH_MOUSE, DropMouse, nullptr, GetCurrentThreadId());
        if (!t.cbt || !t.mouse) Unsupported(kHookSetActiveWindow);  // 断れないまま続けない
    }
    if (t.session && Active()) {
        RetryLocal();
        JoinLocal();
    }
}

bool NeedsSync() {
    const InputThread& t = Input();
    if (!Active()) return t.session != nullptr;
    return LocalStale();
}

// 対象が本物の前面になった。AIを止め、この入力から人に渡す。
void HandOver() {
    Stop(g_shared, kForegroundMoved, static_cast<LONG>(GetCurrentProcessId()));
    SyncSession();
}

// 人の操作が、入力とは別の形で対象に届いたもの。どの窓でも効くショートカット、ファイルのドロップ、人のコピー。
bool IsHumanNotice(UINT m) { return m == WM_HOTKEY || m == WM_DROPFILES || m == WM_CLIPBOARDUPDATE; }

// 本物のキューから取り出す。人のマウスとキーボードの入力は捨てる。
bool TakeReal(PeekFn peek, MSG* msg, HWND h, UINT lo, UINT hi, UINT flags) {
    while (RealPeek(peek, msg, h, lo, hi, flags)) {
        if (IsHumanNotice(msg->message) && Active()) {
            if (!(flags & PM_REMOVE) && !RealPeek(peek, msg, h, msg->message, msg->message, PM_REMOVE)) continue;
            if (msg->message == WM_CLIPBOARDUPDATE) AddClipboardListener(msg->hwnd);
            if (msg->message == WM_DROPFILES) GlobalFree(reinterpret_cast<HGLOBAL>(msg->wParam));  // DragFinishと同じ
            InterlockedIncrement(&g_shared->blocked);
            continue;
        }
        if (IsInputMessage(msg->message)) {
            if (RealForegroundIsOurs()) {
                HandOver();
                return true;
            }
            const bool removed = (flags & PM_REMOVE) != 0;
            // 出どころは取り出した後でないと分からない
            if (!removed && !RealPeek(peek, msg, h, msg->message, msg->message, PM_REMOVE)) continue;
            if (IsRealInput(*msg)) {
                if (msg->message == WM_INPUT) {
                    ::DefWindowProcW(msg->hwnd, WM_INPUT, msg->wParam, msg->lParam);  // 後始末
                }
                InterlockedIncrement(&g_shared->blocked);
                continue;
            }
            msg->pt = Cursor();
            if (!removed) {
                Pending p;
                p.msg = *msg;
                Input().pending.push_front(p);
                return true;
            }
        }
        if (Active()) msg->pt = Cursor();  // 本物のメッセージにも、人のカーソルの位置を載せない
        if (flags & PM_REMOVE) {
            Input().lastVirtual = false;
            Input().position = PackPoint(msg->pt);
        }
        return true;
    }
    return false;
}

// Windowsと同じく、投函されたメッセージ、入力、描画とタイマーの順に見る。
bool Next(PeekFn peek, MSG* msg, HWND h, UINT lo, UINT hi, UINT flags, bool ansi) {
    constexpr UINT kPosted = PM_QS_POSTMESSAGE | PM_QS_SENDMESSAGE;
    const UINT kinds = flags & 0xFFFF0000;
    const UINT base = flags & 0xFFFF;
    // 次を取りに来たので、前に渡した入力の処理は終わっている
    InputThread& t = Input();
    if (t.pending.empty() && t.taken) {
        InterlockedExchange(&g_shared->settled, t.taken);
        t.taken = 0;
    }
    // 下のように投函されたものだけを先に見ると、続けて全部を見ても、Windowsはメッセージを見たと数えない。
    // 待たずに繰り返すアプリが5秒で「応答なし」になるので、ときどきカーネルまで行く。何も待たないので、
    // 届いたメッセージの印は変えない。
    if (const DWORD now = GetTickCount(); now - t.noted >= 1000) {
        t.noted = now;
        o_MsgWaitForMultipleObjectsEx(0, nullptr, 0, 0, 0);
    }
    if ((!kinds || (kinds & kPosted)) &&
        TakeReal(peek, msg, h, lo, hi, base | (kinds ? kinds & kPosted : kPosted))) {
        return true;
    }
    if ((!kinds || (kinds & PM_QS_INPUT)) &&
        TakeVirtual(msg, h, lo, hi, (flags & PM_REMOVE) != 0, ansi)) {
        return true;
    }
    return TakeReal(peek, msg, h, lo, hi, flags);
}

BOOL Get(decltype(&::GetMessageW) original, PeekFn peek, MSG* msg, HWND h, UINT lo, UINT hi, bool ansi) {
    const bool filtered = h || lo || hi;
    const bool valid = !h || h == reinterpret_cast<HWND>(static_cast<LONG_PTR>(-1)) || IsWindow(h);
    SyncSession();
    while (valid && msg && Active()) {
        if (NeedsSync()) SyncSession();  // 眠っている間に、別のスレッドの窓へ前面が移った
        if (Next(peek, msg, h, lo, hi, PM_REMOVE, ansi)) return msg->message != WM_QUIT;
        // 他のスレッドあての入力が先頭にある間は、イベントが立ったままなので短く待つ
        const bool others = !QueueEmpty();
        o_MsgWaitForMultipleObjectsEx(others ? 0 : 1, &g_inputEvent, others ? 5 : filtered ? 10 : 100,
                                      QS_ALLINPUT, filtered ? 0 : MWMO_INPUTAVAILABLE);
    }
    SyncSession();
    return original(msg, h, lo, hi);
}

BOOL WINAPI H_GetMessageW(LPMSG m, HWND h, UINT lo, UINT hi) {
    return Get(o_GetMessageW, o_PeekMessageW, m, h, lo, hi, false);
}
BOOL WINAPI H_GetMessageA(LPMSG m, HWND h, UINT lo, UINT hi) {
    return Get(o_GetMessageA, o_PeekMessageA, m, h, lo, hi, true);
}
BOOL WINAPI H_PeekMessageW(LPMSG m, HWND h, UINT lo, UINT hi, UINT flags) {
    SyncSession();
    if (!m || !Active()) return o_PeekMessageW(m, h, lo, hi, flags);
    return Next(o_PeekMessageW, m, h, lo, hi, flags, false);
}
BOOL WINAPI H_PeekMessageA(LPMSG m, HWND h, UINT lo, UINT hi, UINT flags) {
    SyncSession();
    if (!m || !Active()) return o_PeekMessageA(m, h, lo, hi, flags);
    return Next(o_PeekMessageA, m, h, lo, hi, flags, true);
}
// 64bitのDialogBoxの待機ループは、公開関数を通らずにこれを直接呼ぶ
BOOL WINAPI H_NtPeekMessage(LPMSG m, HWND h, UINT lo, UINT hi, UINT flags, BOOL extra) {
    InputThread& t = Input();
    if (!t.direct) SyncSession();
    if (t.direct || !m || !Active()) {
        t.direct = false;  // この中で呼ばれるウィンドウプロシージャには引き継がない
        return o_NtPeekMessage(m, h, lo, hi, flags, extra);
    }
    return Next(o_PeekMessageW, m, h, lo, hi, flags, false);
}

DWORD WINAPI H_MsgWaitForMultipleObjectsEx(DWORD n, const HANDLE* handles, DWORD timeout, DWORD mask,
                                           DWORD flags) {
    constexpr DWORD kInput = QS_INPUT;
    HANDLE all[MAXIMUM_WAIT_OBJECTS];
    const ULONGLONG begin = GetTickCount64();
    DWORD left = timeout;
    // 引き渡しの処理はメッセージを取りに来たときに行うので、入力があるように見せて取りに来させる
    if ((mask & kInput) && !(flags & MWMO_WAITALL) && NeedsSync()) return WAIT_OBJECT_0 + n;
    while ((mask & kInput) && !(flags & MWMO_WAITALL) && n + 1 < MAXIMUM_WAIT_OBJECTS && Active()) {
        if (HasInput()) return WAIT_OBJECT_0 + n;
        const bool others = !QueueEmpty();
        std::copy(handles, handles + n, all);
        all[n] = g_inputEvent;
        const DWORD extra = others ? 0 : 1;
        // 停止にすぐ気づけるよう、待ち時間を区切る
        const DWORD r = o_MsgWaitForMultipleObjectsEx(n + extra, all, std::min<DWORD>(left, others ? 5 : 100),
                                                      mask, flags);
        if (r == WAIT_OBJECT_0 + n + extra) return WAIT_OBJECT_0 + n;
        if (r != WAIT_TIMEOUT && !(extra && r == WAIT_OBJECT_0 + n)) return r;
        if (timeout != INFINITE) {
            const ULONGLONG used = GetTickCount64() - begin;
            if (used >= timeout) return WAIT_TIMEOUT;
            left = timeout - static_cast<DWORD>(used);
        }
    }
    if ((mask & kInput) && !(flags & MWMO_WAITALL) && NeedsSync()) return WAIT_OBJECT_0 + n;
    return o_MsgWaitForMultipleObjectsEx(n, handles, left, mask, flags);
}

DWORD WINAPI H_MsgWaitForMultipleObjects(DWORD n, const HANDLE* handles, BOOL all, DWORD timeout,
                                         DWORD mask) {
    if (!Active()) return o_MsgWaitForMultipleObjects(n, handles, all, timeout, mask);
    return H_MsgWaitForMultipleObjectsEx(n, handles, timeout, mask, all ? MWMO_WAITALL : 0);
}

BOOL WINAPI H_WaitMessage() {
    if (!Active()) return o_WaitMessage();
    return H_MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, 0) != WAIT_FAILED;
}

DWORD WINAPI H_GetQueueStatus(UINT flags) {
    const DWORD real = o_GetQueueStatus(flags);
    if (!Active() || !HasInput()) return real;
    const WORD add = static_cast<WORD>(flags & QS_INPUT);
    return real | MAKELONG(add, add);
}

BOOL WINAPI H_GetInputState() { return Active() ? HasInput() : o_GetInputState(); }

BOOL WINAPI H_TranslateMessage(const MSG* m) {
    if (!m || !Active()) return o_TranslateMessage(m);
    InputThread& t = Input();
    const MSG& last = t.lastKey.msg;
    if (m->hwnd != last.hwnd || m->message != last.message ||
        m->wParam != last.wParam || m->lParam != last.lParam ||
        (m->message != WM_KEYDOWN && m->message != WM_SYSKEYDOWN)) {
        return o_TranslateMessage(m);
    }
    // 本物のキー状態やIMEを通さず、仮想のキー状態から文字を決める
    wchar_t text[8] = {};
    int n = 0;
    if (m->wParam == VK_PACKET) {
        text[0] = t.lastKey.character;
        n = 1;
    } else {
        BYTE keys[256];
        for (int i = 0; i < 256; ++i) keys[i] = g_shared->syncKeys[i];
        n = ToUnicodeEx(static_cast<UINT>(m->wParam), (m->lParam >> 16) & 0xFF, keys, text, 8,
                        1 << 2, GetKeyboardLayout(0));  // 1<<2: キーボードの状態を変えない
    }
    for (int i = n - 1; i >= 0; --i) {
        Pending p = t.lastKey;
        p.msg.message = m->message == WM_SYSKEYDOWN ? WM_SYSCHAR : WM_CHAR;
        p.msg.wParam = text[i];
        t.pending.push_front(p);
    }
    return TRUE;
}

// ---- キー状態とカーソル ----

SHORT WINAPI H_GetKeyState(int vk) {
    if (!Active()) return o_GetKeyState(vk);
    const uint8_t k = g_shared->syncKeys[vk & 0xFF];
    return static_cast<SHORT>(((k & 0x80) ? 0xFF80 : 0) | (k & 1));
}

SHORT WINAPI H_GetAsyncKeyState(int vk) {
    if (!Active()) return o_GetAsyncKeyState(vk);
    const int i = vk & 0xFF;
    const bool pressed = g_shared->asyncPressed[i] != 0;
    g_shared->asyncPressed[i] = 0;
    return static_cast<SHORT>((g_shared->asyncKeys[i] ? 0x8000 : 0) | (pressed ? 1 : 0));
}

BOOL WINAPI H_GetKeyboardState(PBYTE keys) {
    if (!keys || !Active()) return o_GetKeyboardState(keys);
    for (int i = 0; i < 256; ++i) keys[i] = g_shared->syncKeys[i];
    return TRUE;
}

BOOL WINAPI H_SetKeyboardState(LPBYTE keys) {
    if (!keys || !Active()) return o_SetKeyboardState(keys);
    for (int i = 0; i < 256; ++i) g_shared->syncKeys[i] = keys[i];
    return TRUE;
}

BOOL WINAPI H_GetCursorPos(LPPOINT p) {
    if (!p || !Active()) return o_GetCursorPos(p);
    *p = Cursor();
    return TRUE;
}

BOOL WINAPI H_SetCursorPos(int x, int y) {
    if (!Active()) return o_SetCursorPos(x, y);
    InterlockedExchange(&g_shared->cursor, PackPoint(ClampCursor(g_shared, {x, y})));
    return TRUE;
}

BOOL WINAPI H_ClipCursor(const RECT* r) {
    if (!Active()) return o_ClipCursor(r);
    InterlockedExchange(&g_shared->clipOn, 0);
    if (r) {
        g_shared->clip[0] = r->left;
        g_shared->clip[1] = r->top;
        g_shared->clip[2] = r->right;
        g_shared->clip[3] = r->bottom;
        InterlockedExchange(&g_shared->clipOn, 1);
        InterlockedExchange(&g_shared->cursor, PackPoint(ClampCursor(g_shared, Cursor())));
    }
    return TRUE;
}

BOOL WINAPI H_GetClipCursor(LPRECT r) {
    if (!r || !Active()) return o_GetClipCursor(r);
    *r = CursorBounds(g_shared);
    return TRUE;
}

BOOL WINAPI H_GetCursorInfo(PCURSORINFO info) {
    const BOOL ok = o_GetCursorInfo(info);
    if (ok && Active()) info->ptScreenPos = Cursor();
    return ok;
}

HWND WINAPI H_SetCapture(HWND h) {
    if (!Active()) return o_SetCapture(h);
    if (!OwnedBy(h, GetCurrentThreadId())) return nullptr;
    const HWND old = VirtualCapture();
    const bool mine = OwnedBy(old, GetCurrentThreadId());
    SetVirtualCapture(h);
    if (old != h && mine) SendMessageW(old, WM_CAPTURECHANGED, 0, reinterpret_cast<LPARAM>(h));
    return mine ? old : nullptr;
}

BOOL WINAPI H_ReleaseCapture() {
    if (!Active()) return o_ReleaseCapture();
    const HWND old = VirtualCapture();
    if (OwnedBy(old, GetCurrentThreadId())) {
        SetVirtualCapture(nullptr);
        SendMessageW(old, WM_CAPTURECHANGED, 0, 0);
    }
    return TRUE;
}

HWND WINAPI H_GetCapture() {
    if (!Active()) return o_GetCapture();
    const HWND h = VirtualCapture();
    return OwnedBy(h, GetCurrentThreadId()) ? h : nullptr;
}

// 本物に頼むと、本物のカーソルが外にあるためすぐWM_MOUSELEAVEが届いてしまう。
BOOL WINAPI H_TrackMouseEvent(LPTRACKMOUSEEVENT e) {
    if (!e || !Active() || (e->dwFlags & TME_QUERY)) return o_TrackMouseEvent(e);
    InputThread& t = Input();
    if (e->dwFlags & TME_LEAVE) {
        if (!(e->dwFlags & TME_CANCEL)) t.leave = e->hwndTrack;
        else if (t.leave == e->hwndTrack) t.leave = nullptr;
    }
    return TRUE;
}

HWND WINAPI H_WindowFromPoint(POINT p) {
    if (!Active()) return o_WindowFromPoint(p);
    const HWND top = HitTopLevel(p);
    LRESULT hit = 0;
    const HWND h = top ? HitWindow(top, p, hit) : nullptr;
    return h ? h : o_WindowFromPoint(p);
}

DWORD WINAPI H_GetMessagePos() {
    // 参加する前に取り出したメッセージの位置は、人のカーソルのもの
    return !Active() ? o_GetMessagePos() : static_cast<DWORD>(Joined() ? Input().position : g_shared->cursor);
}

LONG WINAPI H_GetMessageTime() {
    if (!Active() || !Input().lastVirtual) return o_GetMessageTime();
    return static_cast<LONG>(Input().last.msg.time);
}

UINT WINAPI H_GetRawInputData(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT header) {
    const LPARAM l = reinterpret_cast<LPARAM>(handle);
    if (!IsVirtualRaw(l)) return o_GetRawInputData(handle, command, data, size, header);
    if (!size || header != sizeof(RAWINPUTHEADER) || (command != RID_INPUT && command != RID_HEADER)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return static_cast<UINT>(-1);
    }
    const RAWINPUT& raw = g_raw[l & 0xFF];
    const UINT need = command == RID_HEADER ? sizeof(RAWINPUTHEADER) : raw.header.dwSize;
    if (!data) {
        *size = need;
        return 0;
    }
    if (*size < need) {
        *size = need;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return static_cast<UINT>(-1);
    }
    CopyMemory(data, &raw, need);
    return need;
}

// 64bitのWindowsでは、32bitのアプリにも64bitの並びで渡される。
struct RawBlock {
    DWORD type;
    DWORD size;
    ULONGLONG device;
    ULONGLONG param;
    union {
        RAWMOUSE mouse;
        RAWKEYBOARD keyboard;
    } data;
};

UINT RawBlockSize(const RAWINPUT& raw) {
    const UINT body = raw.header.dwType == RIM_TYPEMOUSE ? sizeof(RAWMOUSE) : sizeof(RAWKEYBOARD);
    return (static_cast<UINT>(offsetof(RawBlock, data)) + body + 7) & ~7u;
}

UINT WINAPI H_GetRawInputBuffer(PRAWINPUT data, PUINT size, UINT header) {
    if (!Active()) return o_GetRawInputBuffer(data, size, header);
    if (!size || header != sizeof(RAWINPUTHEADER)) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return static_cast<UINT>(-1);
    }
    if (RealForegroundIsOurs()) {
        HandOver();
        return o_GetRawInputBuffer(data, size, header);
    }
    // 人の入力は、ここでも対象に渡さない
    alignas(8) static thread_local BYTE dropped[4096];
    for (int i = 0; i < 64; ++i) {
        UINT capacity = sizeof(dropped);
        const UINT n = o_GetRawInputBuffer(reinterpret_cast<PRAWINPUT>(dropped), &capacity, header);
        if (!n || n == static_cast<UINT>(-1)) break;
        InterlockedExchangeAdd(&g_shared->blocked, static_cast<LONG>(n));
    }
    InputThread& t = Input();
    ReceiveInbox();
    if (t.pending.empty()) Pump();
    const auto isRaw = [](const Pending& p) { return p.msg.message == WM_INPUT && IsVirtualRaw(p.msg.lParam); };
    auto it = std::find_if(t.pending.begin(), t.pending.end(), isRaw);
    if (!data) {
        *size = it == t.pending.end() ? 0 : RawBlockSize(g_raw[it->msg.lParam & 0xFF]);
        return 0;
    }
    UINT count = 0, used = 0;
    BYTE* out = reinterpret_cast<BYTE*>(data);
    while (it != t.pending.end()) {
        const RAWINPUT& raw = g_raw[it->msg.lParam & 0xFF];
        const UINT need = RawBlockSize(raw);
        if (used + need > *size) {
            if (count) break;
            *size = need;
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return static_cast<UINT>(-1);
        }
        RawBlock block{};
        block.type = raw.header.dwType;
        block.size = need;
        block.param = raw.header.wParam;
        if (block.type == RIM_TYPEMOUSE) block.data.mouse = raw.data.mouse;
        else block.data.keyboard = raw.data.keyboard;
        CopyMemory(out + used, &block, need);
        used += need;
        ++count;
        InterlockedIncrement(&g_shared->delivered);
        it = std::find_if(t.pending.erase(it), t.pending.end(), isRaw);
    }
    return count;
}

// ---- 未対応の経路 ----

// 対象が自分で合成した入力は、人の入力と同じ流れに入ってしまうため通さない。
UINT WINAPI H_SendInput(UINT n, LPINPUT inputs, int size) {
    if (!Active()) return o_SendInput(n, inputs, size);
    Unsupported(kHookSendInput);
    SetLastError(ERROR_ACCESS_DENIED);
    return 0;
}

// 押した左ボタンがドラッグになるかを、離すか、少し動くか、Escまで待って答える。
// 本物は、左ボタンが押されていなければ待たずにFALSEを返す（Unityは右のダブルクリックでも呼ぶ）。
BOOL WINAPI H_DragDetect(HWND h, POINT p) {
    if (!Active()) return o_DragDetect(h, p);
    if (!Down(VK_LBUTTON) || !OwnedBy(h, GetCurrentThreadId())) return FALSE;
    RECT box = {p.x, p.y, p.x + 1, p.y + 1};
    InflateRect(&box, GetSystemMetrics(SM_CXDRAG), GetSystemMetrics(SM_CYDRAG));
    InputThread& t = Input();
    std::deque<Pending> others;  // 判定に関係しない入力は、後でアプリに渡す
    BOOL drag = FALSE, done = FALSE;
    H_SetCapture(h);
    while (!done && Active() && VirtualCapture() == h) {
        MSG m;
        // 送られたメッセージの処理と、人の入力の検知だけを行う
        if (TakeReal(o_PeekMessageW, &m, nullptr, WM_MOUSEFIRST, WM_MOUSELAST, PM_NOREMOVE) && !Active()) break;
        if (!TakeVirtual(&m, nullptr, 0, 0, true, false)) {
            if (t.taken) {
                InterlockedExchange(&g_shared->settled, t.taken);
                t.taken = 0;
            }
            H_MsgWaitForMultipleObjectsEx(0, nullptr, 100, QS_ALLINPUT, 0);
            continue;
        }
        if (m.message == WM_LBUTTONUP || (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE)) {
            done = TRUE;
        } else if (m.message == WM_MOUSEMOVE) {
            done = drag = !PtInRect(&box, m.pt);
        } else if (m.message == WM_INPUT || !IsInputMessage(m.message)) {
            others.push_back(t.last);
            InterlockedDecrement(&g_shared->delivered);
        }
    }
    if (!Active()) return FALSE;  // キャプチャの後片付けは、次にメッセージを取りに来たときに行う
    t.pending.insert(t.pending.begin(), others.begin(), others.end());
    if (VirtualCapture() == h) H_ReleaseCapture();
    return drag;
}

BOOL WINAPI H_TrackPopupMenuEx(HMENU menu, UINT flags, int x, int y, HWND h, LPTPMPARAMS params) {
    if (!Active()) return o_TrackPopupMenuEx(menu, flags, x, y, h, params);
    return PopupMenu(menu, flags, {x, y}, h, params ? &params->rcExclude : nullptr);
}

BOOL WINAPI H_TrackPopupMenu(HMENU menu, UINT flags, int x, int y, int reserved, HWND h, const RECT* r) {
    if (!Active()) return o_TrackPopupMenu(menu, flags, x, y, reserved, h, r);
    return PopupMenu(menu, flags, {x, y}, h, nullptr);
}

BOOL WINAPI H_EndMenu() {
    if (!Active()) return o_EndMenu();
    EndVirtualMenu();
    return TRUE;
}

}  // namespace

HWND VirtualCapture() {
    const HWND h = ToWindow(g_shared->capture);
    return h && IsWindow(h) ? h : nullptr;
}

#ifdef SWAN_TRACE
// 調査用: 標準処理が受けた、枠に関する問い合わせと答え。AIの仮想の入力による問い合わせも含む。
void TraceFrame(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT result) {
    // 窓の大きさと指定が変わる瞬間は、中身も残す
    if (Active() && !(GetWindowLongW(h, GWL_STYLE) & WS_CHILD)) {
        RECT r{};
        GetWindowRect(h, &r);
        char line[200] = "";
        if (m == WM_WINDOWPOSCHANGING || m == WM_WINDOWPOSCHANGED) {
            const auto& p = *reinterpret_cast<const WINDOWPOS*>(l);
            sprintf_s(line, "SIZE h=%p m=%X to=%d,%d %dx%d flags=%X now=%ld,%ld,%ld,%ld", h, m, p.x, p.y, p.cx, p.cy,
                      p.flags, r.left, r.top, r.right, r.bottom);
        } else if (m == WM_STYLECHANGING || m == WM_STYLECHANGED) {
            const auto& p = *reinterpret_cast<const STYLESTRUCT*>(l);
            sprintf_s(line, "STYLE h=%p m=%X index=%d %lX->%lX now=%ld,%ld,%ld,%ld", h, m, static_cast<int>(w),
                      p.styleOld, p.styleNew, r.left, r.top, r.right, r.bottom);
        } else if (m == WM_GETMINMAXINFO) {
            const auto& p = *reinterpret_cast<const MINMAXINFO*>(l);
            sprintf_s(line, "MINMAX h=%p size=%ld,%ld pos=%ld,%ld now=%ld,%ld,%ld,%ld", h, p.ptMaxSize.x, p.ptMaxSize.y,
                      p.ptMaxPosition.x, p.ptMaxPosition.y, r.left, r.top, r.right, r.bottom);
        }
        if (*line) TraceLine(line);
    }
    const bool frame = m == WM_NCHITTEST || (m >= WM_NCMOUSEMOVE && m <= WM_NCXBUTTONDBLCLK) || m == WM_NCMOUSEHOVER ||
                       m == WM_NCMOUSELEAVE || m == WM_GETTITLEBARINFOEX || m == WM_MOUSEACTIVATE ||
                       m == WM_SYSCOMMAND || m == WM_GETOBJECT || m == WM_ACTIVATE || m == WM_NCACTIVATE ||
                       m == WM_WINDOWPOSCHANGING || m == WM_GETMINMAXINFO;
    if (!frame || !Active()) return;
    char line[200];
    sprintf_s(line, "FRAME h=%p m=%X w=%llX l=%llX result=%lld sent=%lX", h, m,
              static_cast<unsigned long long>(w), static_cast<unsigned long long>(l),
              static_cast<long long>(result), InSendMessageEx(nullptr));
    TraceLine(line);
}
#endif

bool InputDefault(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT& result) {
    if (m == WM_INPUT && IsVirtualRaw(l)) {
        result = 0;
        return true;
    }
    if (!Active()) return false;
    result = 0;
    switch (m) {
        case WM_NCLBUTTONDOWN:
            if (w == HTMENU || w == HTSYSMENU) {
                SendMessageW(h, WM_SYSCOMMAND, SC_MOUSEMENU | w, l);
                return true;
            }
            if (!IsFrameHit(static_cast<LRESULT>(w))) return false;
            BeginFrame(h, static_cast<int>(w), {GET_X_LPARAM(l), GET_Y_LPARAM(l)});
            return true;
        case WM_NCLBUTTONDBLCLK:
            if (w == HTSYSMENU) {
                SendMessageW(h, WM_SYSCOMMAND, SC_CLOSE, l);
                return true;
            }
            if (w != HTCAPTION) return false;
            SendMessageW(h, WM_SYSCOMMAND, IsZoomed(h) ? SC_RESTORE : SC_MAXIMIZE, l);
            return true;
        case WM_NCRBUTTONUP:
            if (w != HTCAPTION && w != HTSYSMENU) return false;
            {
                const POINT at = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                SystemMenu(h, &at);
            }
            return true;
        // Altの扱いは、カーネルが本物のキーボードで判断するため自前で行う
        case WM_SYSKEYDOWN:
            if (w == VK_F4 && (l & (1 << 29))) SendMessageW(GetAncestor(h, GA_ROOT), WM_SYSCOMMAND, SC_CLOSE, 0);
            return true;
        case WM_KEYUP: case WM_SYSKEYUP:
            if ((w == VK_MENU || w == VK_F10) && Input().altTap) {
                Input().altTap = false;
                SendMessageW(GetAncestor(h, GA_ROOT), WM_SYSCOMMAND, SC_KEYMENU, 0);
            }
            return m == WM_SYSKEYUP;
        case WM_SYSCHAR:
            if ((l & (1 << 29)) && w >= VK_SPACE) {
                SendMessageW(GetAncestor(h, GA_ROOT), WM_SYSCOMMAND, SC_KEYMENU, static_cast<LPARAM>(w));
            }
            return true;
        case WM_CANCELMODE:
            EndVirtualMenu();
            H_ReleaseCapture();
            return false;
        case WM_SYSCOMMAND:
            switch (w & 0xFFF0) {
                case SC_MINIMIZE: ShowWindow(h, SW_MINIMIZE); return true;
                case SC_RESTORE: ShowWindow(h, SW_RESTORE); return true;
                case SC_MAXIMIZE: ShowWindow(h, SW_SHOWMAXIMIZED); return true;
                case SC_MOUSEMENU: {
                    const POINT at = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
                    if ((w & 0xF) == HTSYSMENU) SystemMenu(h, nullptr);
                    else BarMenu(h, &at, 0);
                    return true;
                }
                case SC_KEYMENU:
                    if (l == VK_SPACE) SystemMenu(h, nullptr);
                    else BarMenu(h, nullptr, static_cast<wchar_t>(l));
                    return true;
                case SC_MOVE: case SC_SIZE: Unsupported(kHookMoveSize); return true;
                case SC_VSCROLL: case SC_HSCROLL: Unsupported(kHookScrollBar); return true;
            }
            return false;
    }
    return false;
}

void NotifyClipboard(HWND h) {
    if (!Active()) return;
    if (const DWORD tid = GetWindowThreadProcessId(h, nullptr)) {
        PushTo(tid, Make(h, WM_CLIPBOARDUPDATE, 0, 0, {}, 0));
    }
}

bool NextMessage(MSG& m) { return Next(o_PeekMessageW, &m, nullptr, 0, 0, PM_REMOVE, false); }

void ClearAltTap() { Input().altTap = false; }

void WaitInput() { H_MsgWaitForMultipleObjectsEx(0, nullptr, 100, QS_ALLINPUT, MWMO_INPUTAVAILABLE); }

HANDLE OpenInput(DWORD controllerPid) {
    return OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, InputEventName(controllerPid).text);
}

bool Joined() { return t_input && t_input->session; }

void UseInput(HANDLE event) { g_inputEvent = event; }

bool CreateInputHooks() {
#define U(name)                                                     \
    Hook(L"user32.dll", #name, reinterpret_cast<void*>(&H_##name), \
         reinterpret_cast<void**>(&o_##name))
#define N(name)                                                               \
    Hook(L"win32u.dll", "NtUser" #name, reinterpret_cast<void*>(&H_##name), \
         reinterpret_cast<void**>(&o_##name))
    // GetPhysicalCursorPosは同じ関数の別名なので、二重には差し替えられない。別物の環境なら漏れになるので失敗にする
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (GetProcAddress(user32, "GetPhysicalCursorPos") != GetProcAddress(user32, "GetCursorPos")) return false;
    // user32の公開関数が転送だけなら、内部からの呼び出しも通るwin32u側を差し替える
    return U(GetMessageW) && U(GetMessageA) && U(PeekMessageW) && U(PeekMessageA) &&
           Hook(L"win32u.dll", "NtUserPeekMessage", reinterpret_cast<void*>(&H_NtPeekMessage),
                reinterpret_cast<void**>(&o_NtPeekMessage)) &&
           N(WaitMessage) &&
           U(MsgWaitForMultipleObjects) && U(MsgWaitForMultipleObjectsEx) && U(GetQueueStatus) &&
           U(GetInputState) && U(TranslateMessage) && U(GetKeyState) && U(GetAsyncKeyState) &&
           N(GetKeyboardState) && N(SetKeyboardState) && U(GetCursorPos) &&
           N(SetCursorPos) && N(ClipCursor) && N(GetClipCursor) && N(GetCursorInfo) && N(SetCapture) &&
           N(ReleaseCapture) && U(GetCapture) && N(TrackMouseEvent) && N(WindowFromPoint) &&
           N(GetMessagePos) && U(GetMessageTime) && N(GetRawInputData) && U(GetRawInputBuffer) &&
           N(SendInput) && N(DragDetect) && U(TrackPopupMenu) && U(TrackPopupMenuEx) &&
           N(EndMenu);
#undef U
#undef N
}

}  // namespace hook
