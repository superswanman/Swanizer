// 対象プロセスに読み込まれるDLL。前面化につながる動作を抑え、仮想の前面を返す。
// スレッドは作らない。制御側の生存と停止の指示は、フックが呼ばれるたびに確かめる。
#include "hook/state.h"

#include <MinHook.h>
#include <ole2.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace hook {

using namespace swan;

Shared* g_shared = nullptr;
HANDLE g_controller = nullptr;

#define ORIG(name) decltype(&::name) o_##name = nullptr
ORIG(SetForegroundWindow);
ORIG(SwitchToThisWindow);
ORIG(SetActiveWindow);
ORIG(SetFocus);
ORIG(ShowWindow);
ORIG(ShowWindowAsync);
ORIG(SetWindowPos);
ORIG(DeferWindowPos);
ORIG(EndDeferWindowPos);
ORIG(MoveWindow);
ORIG(SetWindowPlacement);
ORIG(GetForegroundWindow);
ORIG(GetActiveWindow);
ORIG(GetFocus);
ORIG(DestroyWindow);
ORIG(DefWindowProcW);
ORIG(DefWindowProcA);
ORIG(GetGUIThreadInfo);
ORIG(CreateWindowExW);
ORIG(CreateWindowExA);
ORIG(AllocConsole);
ORIG(CreateProcessW);
ORIG(CreateProcessA);
ORIG(CreateProcessAsUserW);
ORIG(DoDragDrop);
ORIG(GetWindowInfo);
ORIG(GetWindowLongW);
ORIG(GetWindowLongA);
ORIG(SetWindowLongW);
ORIG(SetWindowLongA);
#ifdef _WIN64
ORIG(GetWindowLongPtrW);
ORIG(GetWindowLongPtrA);
ORIG(SetWindowLongPtrW);
ORIG(SetWindowLongPtrA);
#endif
#undef ORIG

// 抑止してよい状態か。制御側が落ちた、固まった、止められた場合はすべて素通しになる。
bool Active() {
    return g_shared->mode == kActive && WaitForSingleObject(g_controller, 0) == WAIT_TIMEOUT &&
           Beating(g_shared);
}

thread_local bool t_leaving = false;

// 前面化に関わる関数を抑えるか。停止した瞬間に、仮想の入力や通知を処理している途中だと、
// 残りの処理が素通しになって前面を奪う。そのため、次にメッセージを取りに来て本物の状態に
// 合わせ直す（SyncSession）までは抑え続ける。その時点で必ず素通しに戻る。
bool Quiet() { return Active() || Joined() || t_leaving; }

void Count(HookId id) { InterlockedIncrement(&g_shared->counts[id]); }

bool IsTopLevel(HWND h) { return IsWindow(h) && !(GetWindowLongW(h, GWL_STYLE) & WS_CHILD); }

bool CanActivate(HWND h) {
    return IsTopLevel(h) && !(GetWindowLongW(h, GWL_STYLE) & WS_DISABLED) &&
           !(GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_NOACTIVATE);
}

// ---- 前面の候補から外す印 ----
// 人が手前の窓を閉じたり最小化したりすると、Windowsは次の窓を前面に選ぶ。AIが操作している間だけ
// WS_EX_NOACTIVATEを付けて、対象が選ばれないようにする。この印のある窓は、WS_EX_APPWINDOWがなければ
// Alt+Tabの一覧とタスクバーにも出ないので、人がうっかり切り替えることもない。
// 変えた分は窓に記録し、アプリには見せない。
constexpr LONG kStripped = 0x2;  // WS_EX_APPWINDOWを外した、という記録。拡張スタイルでは使われていない値

LONG MarkOf(HWND h) { return HandleToLong(GetPropW(h, kMarkProp)); }

// アプリが望む拡張スタイルに対して、変える必要のある分。
LONG MarkFor(LONG ex) {
    return (ex & WS_EX_NOACTIVATE ? 0 : WS_EX_NOACTIVATE) | (ex & WS_EX_APPWINDOW ? kStripped : 0);
}
LONG WithMark(LONG ex, LONG mark) {
    return (ex | (mark & WS_EX_NOACTIVATE)) & ~(mark & kStripped ? WS_EX_APPWINDOW : 0);
}
LONG WithoutMark(LONG ex, LONG mark) {
    return (ex & ~(mark & WS_EX_NOACTIVATE)) | (mark & kStripped ? WS_EX_APPWINDOW : 0);
}

// 対象が自分で最小化や復元をする間、断られないようにする。
struct OwnShow {
    HWND h;
    explicit OwnShow(HWND w) : h(w) { SetPropW(h, kShowProp, LongToHandle(1)); }
    ~OwnShow() { RemovePropW(h, kShowProp); }
    OwnShow(const OwnShow&) = delete;
    OwnShow& operator=(const OwnShow&) = delete;
};

bool SetMark(HWND h, LONG add) {
    if (add) return SetPropW(h, kMarkProp, LongToHandle(add)) != FALSE;
    RemovePropW(h, kMarkProp);
    return true;
}

// 人が最大化ボタンにマウスを重ねると、Windowsは窓の配置の候補を出す。候補を選ぶと対象を前面に出そうとし、
// 対象が断るので、前面の窓がない状態になる（Unityで確認）。題名の帯のどこに重ねたかは、対象に尋ねずに
// カーネルが決めるので、操作の間はボタンがあるという指定を外す。アプリには見せず、AIは今までどおり押せる。
bool NoMaxBox(HWND h) { return GetPropW(h, kMaxProp) != nullptr; }

void HideMaxBox(HWND h) {
    const LONG style = o_GetWindowLongW(h, GWL_STYLE);
    if ((style & WS_MAXIMIZEBOX) && SetPropW(h, kMaxProp, LongToHandle(1))) {
        o_SetWindowLongW(h, GWL_STYLE, style & ~WS_MAXIMIZEBOX);
    }
}

void ShowMaxBox(HWND h) {
    if (RemovePropW(h, kMaxProp)) o_SetWindowLongW(h, GWL_STYLE, o_GetWindowLongW(h, GWL_STYLE) | WS_MAXIMIZEBOX);
}

// 最大化した窓を、アプリが自分で動かそうとする間だけ、外した指定を戻す。普段のWindowsは、指定のある
// 最大化した窓の置き直しを無視することがある。外したままだと通ってしまい、Unityの窓の大きさが変わった。
struct RealMaxBox {
    HWND h = nullptr;
    explicit RealMaxBox(HWND w) {
        if (!NoMaxBox(w) || !IsZoomed(w)) return;
        const LONG style = o_GetWindowLongW(w, GWL_STYLE);
        if (style & WS_MAXIMIZEBOX) return;  // 外側の呼び出しが戻している
        h = w;
        o_SetWindowLongW(h, GWL_STYLE, style | WS_MAXIMIZEBOX);
    }
    ~RealMaxBox() {
        // 途中で操作が終わっていれば、印は外れているので、指定を戻したままにする
        if (h && NoMaxBox(h)) o_SetWindowLongW(h, GWL_STYLE, o_GetWindowLongW(h, GWL_STYLE) & ~WS_MAXIMIZEBOX);
    }
    RealMaxBox(const RealMaxBox&) = delete;
    RealMaxBox& operator=(const RealMaxBox&) = delete;
};

void Unmark(HWND h) {
    ShowMaxBox(h);
    const LONG add = MarkOf(h);
    if (!add) return;
    const LONG ex = o_GetWindowLongW(h, GWL_EXSTYLE);
    SetMark(h, 0);
    o_SetWindowLongW(h, GWL_EXSTYLE, WithoutMark(ex, add));
}

void Mark(HWND h) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != GetCurrentProcessId() || !Active() || !IsTopLevel(h) || MarkOf(h)) return;
    const DWORD error = GetLastError();
    const LONG ex = o_GetWindowLongW(h, GWL_EXSTYLE);
    const LONG add = MarkFor(ex);
    if (add) {
        if (SetMark(h, add)) o_SetWindowLongW(h, GWL_EXSTYLE, WithMark(ex, add));
        // 付けられなければ漏れになるので、続けない
        if (!(o_GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_NOACTIVATE) && IsWindow(h)) {
            Stop(g_shared, kUnsupported, kHookCreateWindow);
        }
        HideMaxBox(h);
        // 付けている間に終わっていたら、窓のスレッドの片付けに間に合わないことがある
        if (!Active()) Unmark(h);
    }
    SetLastError(error);
}

LONG_PTR SeenLong(HWND h, int index, LONG_PTR value) {
    if (index == GWL_STYLE) return !(value & WS_CHILD) && NoMaxBox(h) ? value | WS_MAXIMIZEBOX : value;
    return index == GWL_EXSTYLE && (value & WS_EX_NOACTIVATE)
               ? static_cast<LONG_PTR>(WithoutMark(static_cast<LONG>(value), MarkOf(h)))
               : value;
}

template <class Set, class Value>
Value SetLong(Set original, HWND h, int index, Value value) {
    if (index == GWL_STYLE && MarkOf(h)) {
        const bool before = NoMaxBox(h), wants = (value & WS_MAXIMIZEBOX) && !(value & WS_CHILD);
        if (wants && !before) SetPropW(h, kMaxProp, LongToHandle(1));
        if (!wants && before) RemovePropW(h, kMaxProp);
        const Value old = original(h, index, wants ? value & ~static_cast<Value>(WS_MAXIMIZEBOX) : value);
        return before ? old | WS_MAXIMIZEBOX : old;
    }
    const LONG old = index == GWL_EXSTYLE ? MarkOf(h) : 0;
    if (!old) return original(h, index, value);
    const LONG add = MarkFor(static_cast<LONG>(value));
    SetMark(h, add);
    return static_cast<Value>(WithoutMark(
        static_cast<LONG>(original(h, index, static_cast<Value>(WithMark(static_cast<LONG>(value), add)))), old));
}

LONG WINAPI H_GetWindowLongW(HWND h, int i) { return static_cast<LONG>(SeenLong(h, i, o_GetWindowLongW(h, i))); }
LONG WINAPI H_GetWindowLongA(HWND h, int i) { return static_cast<LONG>(SeenLong(h, i, o_GetWindowLongA(h, i))); }
LONG WINAPI H_SetWindowLongW(HWND h, int i, LONG v) { return SetLong(o_SetWindowLongW, h, i, v); }
LONG WINAPI H_SetWindowLongA(HWND h, int i, LONG v) { return SetLong(o_SetWindowLongA, h, i, v); }
#ifdef _WIN64
LONG_PTR WINAPI H_GetWindowLongPtrW(HWND h, int i) { return SeenLong(h, i, o_GetWindowLongPtrW(h, i)); }
LONG_PTR WINAPI H_GetWindowLongPtrA(HWND h, int i) { return SeenLong(h, i, o_GetWindowLongPtrA(h, i)); }
LONG_PTR WINAPI H_SetWindowLongPtrW(HWND h, int i, LONG_PTR v) { return SetLong(o_SetWindowLongPtrW, h, i, v); }
LONG_PTR WINAPI H_SetWindowLongPtrA(HWND h, int i, LONG_PTR v) { return SetLong(o_SetWindowLongPtrA, h, i, v); }
#endif

BOOL WINAPI H_GetWindowInfo(HWND h, PWINDOWINFO info) {
    const BOOL ok = o_GetWindowInfo(h, info);
    if (ok) info->dwStyle = static_cast<DWORD>(SeenLong(h, GWL_STYLE, static_cast<LONG>(info->dwStyle)));
    if (ok) info->dwExStyle = static_cast<DWORD>(SeenLong(h, GWL_EXSTYLE, static_cast<LONG>(info->dwExStyle)));
    return ok;
}

void SetVirtualForeground(HWND h) {
    InterlockedExchange(&g_shared->foreground, static_cast<LONG>(HandleToLong(h)));
}

// スレッドごとの、仮想のアクティブウィンドウとフォーカス。
// 本物のSetActiveWindowとSetFocusは、許可がある条件では前面を奪うため呼ばない。
struct ThreadState {
    volatile LONG tid;
    HWND active;
    HWND focus;
    HWND owner;  // アクティブなウィンドウが消えたときに戻る先
    bool lost;   // アクティブなウィンドウが消えたのに、戻る先がなかった
};
ThreadState g_threads[256];

ThreadState* FindState(DWORD tid) {
    for (ThreadState& t : g_threads) {
        if (static_cast<DWORD>(t.tid) == tid) return &t;
    }
    return nullptr;
}

bool OwnedBy(HWND h, DWORD tid) { return h && GetWindowThreadProcessId(h, nullptr) == tid; }

// 消えたウィンドウや、番号が再利用されたスレッドの古い値は返さない。
HWND ActiveOf(DWORD tid) {
    const ThreadState* t = FindState(tid);
    return t && OwnedBy(t->active, tid) ? t->active : nullptr;
}
HWND FocusOf(DWORD tid) {
    const ThreadState* t = FindState(tid);
    return t && OwnedBy(t->focus, tid) ? t->focus : nullptr;
}

ThreadState* CurrentState() {
    const DWORD tid = GetCurrentThreadId();
    if (ThreadState* t = FindState(tid)) return t;
    for (ThreadState& t : g_threads) {
        LONG old = t.tid;
        // 空き、または終了したスレッドの枠を使う
        if (old) {
            HANDLE thread = OpenThread(SYNCHRONIZE, FALSE, static_cast<DWORD>(old));
            const bool alive = thread && WaitForSingleObject(thread, 0) == WAIT_TIMEOUT;
            if (thread) CloseHandle(thread);
            if (alive) continue;
        }
        if (InterlockedCompareExchange(&t.tid, static_cast<LONG>(tid), old) == old) {
            t.active = t.focus = t.owner = nullptr;
            t.lost = false;
            return &t;
        }
    }
    return nullptr;
}

// 同じスレッドのウィンドウへ、フォーカスの通知を直接届ける。入力は送らない。
HWND FocusLocal(HWND h);

void ActivateLocal(HWND h) {
    if (h && !CanActivate(h)) return;
    if (h) SetVirtualForeground(h);
    const DWORD tid = GetCurrentThreadId();
    // 別スレッドのウィンドウには通知を届けず、前面の値だけを変える（制限）
    if (h && !OwnedBy(h, tid)) return;
    ThreadState* t = CurrentState();
    if (!t) {
        Stop(g_shared, kUnsupported, kHookSetActiveWindow);
        return;
    }
    const HWND old = ActiveOf(tid);
    if (old == h) return;
    t->active = h;
    t->lost = false;
    t->owner = h ? GetWindow(h, GW_OWNER) : nullptr;
    if (old) {
        SendMessageW(old, WM_NCACTIVATE, FALSE, 0);
        SendMessageW(old, WM_ACTIVATE, WA_INACTIVE, reinterpret_cast<LPARAM>(h));
    }
    if (!h || t->active != h) return;  // 通知の中で、さらに切り替わることがある
    if (!old) SendMessageW(h, WM_ACTIVATEAPP, TRUE, 0);
    SendMessageW(h, WM_NCACTIVATE, TRUE, 0);
    SendMessageW(h, WM_ACTIVATE, WA_ACTIVE, reinterpret_cast<LPARAM>(old));
    // アプリがフォーカス先を決めなかったときは、Windowsと同じくそのウィンドウに置く
    const HWND focus = FocusOf(tid);
    if (t->active == h && (!focus || GetAncestor(focus, GA_ROOT) != h) && !IsIconic(h)) {
        FocusLocal(h);
    }
}

HWND FocusLocal(HWND h) {
    const DWORD tid = GetCurrentThreadId();
    if (h && !OwnedBy(h, tid)) {
        SetLastError(IsWindow(h) ? ERROR_ACCESS_DENIED : ERROR_INVALID_WINDOW_HANDLE);
        return nullptr;
    }
    ThreadState* t = CurrentState();
    if (!t) {
        Stop(g_shared, kUnsupported, kHookSetFocus);
        return nullptr;
    }
    const HWND old = FocusOf(tid);
    if (h) {
        const HWND root = GetAncestor(h, GA_ROOT);
        if (root != ActiveOf(tid)) ActivateLocal(root);
        if (FocusOf(tid) == h) return old;
    }
    const HWND previous = FocusOf(tid);
    if (previous == h) return old;
    t->focus = h;
    if (previous) SendMessageW(previous, WM_KILLFOCUS, reinterpret_cast<WPARAM>(h), 0);
    if (h && t->focus == h) SendMessageW(h, WM_SETFOCUS, reinterpret_cast<WPARAM>(previous), 0);
    return old;
}

// アクティブなウィンドウが消えたり隠れたりしたら、所有者か、同じスレッドの別の窓に移す。
// 移せる窓がなければ、メッセージを取りに来るたびに選び直す。Unityは、保存ダイアログが消えた後で
// 本体を有効に戻す。
void RepairLocal() {
    const DWORD tid = GetCurrentThreadId();
    ThreadState* t = FindState(tid);
    if (!t || (!t->active && !t->lost)) return;
    if (t->active && OwnedBy(t->active, tid) && IsWindowVisible(t->active)) return;
    if (t->lost && g_shared->foreground) {  // 待つ間に、ほかのスレッドの窓が前面になった
        t->lost = false;
        return;
    }
    const HWND gone = t->active, owner = t->owner;
    HWND next = owner;
    if (!OwnedBy(next, tid) || !CanActivate(next) || !IsWindowVisible(next)) {
        next = nullptr;
        EnumThreadWindows(
            tid,
            [](HWND h, LPARAM out) -> BOOL {
                if (!IsWindowVisible(h) || !CanActivate(h)) return TRUE;
                *reinterpret_cast<HWND*>(out) = h;
                return FALSE;
            },
            reinterpret_cast<LPARAM>(&next));
    }
    if (next) {
        ActivateLocal(next);
        return;
    }
    if (t->lost) return;
    ActivateLocal(nullptr);
    if (ActiveOf(tid)) return;  // 通知の中で、アプリが選んだ
    t->active = nullptr;
    t->owner = owner;
    t->lost = true;
    // 消えた窓を前面に残さない。ほかの窓に移っていれば触らない
    InterlockedCompareExchange(&g_shared->foreground, 0, static_cast<LONG>(HandleToLong(gone)));
}

void RetryLocal() {
    const ThreadState* t = FindState(GetCurrentThreadId());
    if (t && t->lost) RepairLocal();
}

bool LocalStale() {
    const HWND h = static_cast<HWND>(LongToHandle(g_shared->foreground));
    if (!h || !IsWindow(h)) return false;
    const DWORD tid = GetCurrentThreadId();
    const HWND active = ActiveOf(tid);
    if (!OwnedBy(h, tid)) return active != nullptr;
    return active != h && CanActivate(h) && IsWindowVisible(h) && !IsIconic(h);
}

void JoinLocal() {
    if (!LocalStale()) return;
    const HWND h = static_cast<HWND>(LongToHandle(g_shared->foreground));
    const DWORD tid = GetCurrentThreadId();
    if (OwnedBy(h, tid)) {
        ActivateLocal(h);
        return;
    }
    ThreadState* t = FindState(tid);
    const HWND active = ActiveOf(tid), focus = FocusOf(tid);
    t->active = t->focus = t->owner = nullptr;
    t->lost = false;
    if (focus) SendMessageW(focus, WM_KILLFOCUS, 0, 0);
    SendMessageW(active, WM_NCACTIVATE, FALSE, 0);
    SendMessageW(active, WM_ACTIVATE, WA_INACTIVE, 0);
    SendMessageW(active, WM_ACTIVATEAPP, FALSE, 0);
}

void MarkWindows() {
    EnumThreadWindows(
        GetCurrentThreadId(),
        [](HWND h, LPARAM) -> BOOL {
            if (IsWindowVisible(h)) Mark(h);
            return TRUE;
        },
        0);
}

void UnmarkWindows() {
    EnumThreadWindows(
        GetCurrentThreadId(),
        [](HWND h, LPARAM) -> BOOL {
            Unmark(h);
            return TRUE;
        },
        0);
}

void LeaveLocal() {
    const DWORD tid = GetCurrentThreadId();
    ThreadState* t = FindState(tid);
    if (!t) return;
    const HWND active = ActiveOf(tid), focus = FocusOf(tid);
    t->active = t->focus = t->owner = nullptr;
    t->lost = false;
    const HWND realActive = o_GetActiveWindow();
    const HWND realFocus = o_GetFocus();
    t_leaving = true;
    if (focus && focus != realFocus) SendMessageW(focus, WM_KILLFOCUS, 0, 0);
    if (active && active != realActive) {
        SendMessageW(active, WM_NCACTIVATE, FALSE, 0);
        SendMessageW(active, WM_ACTIVATE, WA_INACTIVE, 0);
        if (!realActive) SendMessageW(active, WM_ACTIVATEAPP, FALSE, 0);
    }
    t_leaving = false;
    // 人のクリックで本物の前面になったが、仮想化中はWM_ACTIVATEの標準処理を止めていたため、
    // 本物のフォーカスがない。すでに前面のときだけ置くので、前面を奪うことはない。
    if (realActive && !realFocus && OwnedBy(o_GetForegroundWindow(), tid)) {
        o_SetFocus(focus && GetAncestor(focus, GA_ROOT) == realActive ? focus : realActive);
    }
}

bool RealForegroundIsOurs() {
    DWORD pid = 0;
    const HWND fg = o_GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    return pid && Contains(g_shared, pid);
}

// 表示の指定を、アクティブにしないものへ置き換える。対応がなければfalse。
bool QuietShow(int& cmd, bool& activate) {
    activate = false;
    if (cmd == SW_SHOWDEFAULT) {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        GetStartupInfoW(&si);
        cmd = (si.dwFlags & STARTF_USESHOWWINDOW) ? si.wShowWindow : SW_SHOWNORMAL;
    }
    switch (cmd) {
        case SW_SHOWNORMAL:
        case SW_RESTORE:
            cmd = SW_SHOWNOACTIVATE;
            activate = true;
            return true;
        case SW_SHOW:
            cmd = SW_SHOWNA;
            activate = true;
            return true;
        case SW_SHOWMINIMIZED:
        case SW_MINIMIZE:
        case SW_FORCEMINIMIZE:
            cmd = SW_SHOWMINNOACTIVE;
            return true;
        case SW_HIDE:
        case SW_SHOWNOACTIVATE:
        case SW_SHOWMINNOACTIVE:
        case SW_SHOWNA:
            return true;
        default:
            return false;  // SW_SHOWMAXIMIZEDには、アクティブにしない指定がない
    }
}

#ifdef SWAN_TRACE
HANDLE TraceFile() {
    static HANDLE file = [] {
        wchar_t path[1024];
        // 対象の場所ではなく、このDLLの場所（bin/Release）から決める
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<const wchar_t*>(&Active), &self);
        GetModuleFileNameW(self, path, 1024);
        for (int i = 0; i < 3; ++i) {
            if (wchar_t* p = wcsrchr(path, L'\\')) *p = 0;
        }
        wchar_t full[1200];
        swprintf_s(full, L"%s\\logs\\trace-%lu.txt", path, GetCurrentProcessId());
        return CreateFileW(full, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    }();
    return file;
}

void TraceLine(const char* text) {
    const DWORD error = GetLastError();
    char line[256];
    SYSTEMTIME t;
    GetLocalTime(&t);
    const int n = sprintf_s(line, "%02d:%02d:%02d.%03d tid=%lu %s\r\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                            GetCurrentThreadId(), text);
    DWORD written;
    WriteFile(TraceFile(), line, static_cast<DWORD>(n), &written, nullptr);
    SetLastError(error);
}

// 調査用: 呼び出しの直後に、このプロセスの見える窓が本物の前面より手前にあるかを記録する。
void Trace(const char* what, HWND h, HWND after, UINT flags) {
    const DWORD error = GetLastError();
    HWND above = nullptr;
    int guard = 0;
    for (HWND w = GetWindow(o_GetForegroundWindow(), GW_HWNDPREV); w && guard < 5000;
         w = GetWindow(w, GW_HWNDPREV), ++guard) {
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == GetCurrentProcessId() && IsWindowVisible(w)) above = w;
    }
    char cls[64] = "", line[256];
    GetClassNameA(h, cls, 64);
    SYSTEMTIME t;
    GetLocalTime(&t);
    const int n = sprintf_s(line, "%02d.%03d tid=%lu %s h=%p(%s) top=%d after=%p flags=%X above=%p\r\n",
                            t.wSecond, t.wMilliseconds, GetCurrentThreadId(), what, h, cls,
                            IsTopLevel(h), after, flags, above);
    DWORD written;
    WriteFile(TraceFile(), line, static_cast<DWORD>(n), &written, nullptr);
    SetLastError(error);
}
#else
#define Trace(...) ((void)0)
#endif

BOOL WINAPI H_SetForegroundWindow(HWND h) {
    if (!Quiet()) return o_SetForegroundWindow(h);
    Count(kHookSetForegroundWindow);
    Trace("SetForegroundWindow", h, nullptr, 0);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!Contains(g_shared, pid)) return FALSE;
    ActivateLocal(h);
    return TRUE;
}

void WINAPI H_SwitchToThisWindow(HWND h, BOOL alt) {
    if (!Quiet()) return o_SwitchToThisWindow(h, alt);
    Count(kHookSwitchToThisWindow);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (Contains(g_shared, pid)) ActivateLocal(h);
}

HWND WINAPI H_SetActiveWindow(HWND h) {
    if (!Quiet()) return o_SetActiveWindow(h);
    Count(kHookSetActiveWindow);
    const HWND old = ActiveOf(GetCurrentThreadId());
    if (OwnedBy(h, GetCurrentThreadId())) ActivateLocal(h);
    return old;
}

HWND WINAPI H_SetFocus(HWND h) {
    if (!Quiet()) return o_SetFocus(h);
    Count(kHookSetFocus);
    Trace("SetFocus", h, nullptr, 0);
    return FocusLocal(h);
}

HWND WINAPI H_GetActiveWindow() {
    return Quiet() ? ActiveOf(GetCurrentThreadId()) : o_GetActiveWindow();
}

HWND WINAPI H_GetFocus() {
    return Quiet() ? FocusOf(GetCurrentThreadId()) : o_GetFocus();
}

// 標準処理はWM_ACTIVATEを受けると、カーネル内で本物のフォーカスを移す。
// 同じ動作（最小化中でなければ自分にフォーカスを置く）を仮想の側で行う。
bool HandleDefault(HWND h, UINT m, WPARAM w) {
    if (m != WM_ACTIVATE || !Quiet()) return false;
    if (LOWORD(w) != WA_INACTIVE && !HIWORD(w)) FocusLocal(h);
    return true;
}

LRESULT WINAPI H_DefWindowProcW(HWND h, UINT m, WPARAM w, LPARAM l) {
    LRESULT result = 0;
    if (HandleDefault(h, m, w) || InputDefault(h, m, w, l, result)) return result;
    result = o_DefWindowProcW(h, m, w, l);
    TraceFrame(h, m, w, l, result);
    return result;
}

LRESULT WINAPI H_DefWindowProcA(HWND h, UINT m, WPARAM w, LPARAM l) {
    LRESULT result = 0;
    if (HandleDefault(h, m, w) || InputDefault(h, m, w, l, result)) return result;
    result = o_DefWindowProcA(h, m, w, l);
    TraceFrame(h, m, w, l, result);
    return result;
}

// 標準の入力欄などの部品は、公開されたDefWindowProcを通らず、内部からこれを直接呼ぶ。
// 種別の値は非公開で、Windowsのビルドで変わりうる。外れた場合は、本物のメニューなどが始まるので制御側が止める。
constexpr DWORD kCallDefWindowProc = 0x29E;
LRESULT(WINAPI* o_NtMessageCall)(HWND, UINT, WPARAM, LPARAM, void*, DWORD, BOOL) = nullptr;
LRESULT WINAPI H_NtMessageCall(HWND h, UINT m, WPARAM w, LPARAM l, void* out, DWORD type, BOOL ansi) {
    LRESULT result = 0;
    if (type == kCallDefWindowProc && OwnedBy(h, GetCurrentThreadId()) &&
        (HandleDefault(h, m, w) || InputDefault(h, m, w, l, result))) {
        return result;
    }
    return o_NtMessageCall(h, m, w, l, out, type, ansi);
}

BOOL WINAPI H_DestroyWindow(HWND h) {
    const BOOL result = o_DestroyWindow(h);
    if (result && Quiet()) {
        const DWORD error = GetLastError();
        RepairLocal();
        SetLastError(error);
    }
    return result;
}

bool IsTopmost(HWND h) { return (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0; }

// 作業中の窓を覆わないよう、本物の前面ウィンドウのすぐ後ろを指す。
// 前面がデスクトップや最前面の窓なら、通常の窓が覆うことはないのでそのままにする。
HWND BehindForeground(HWND h) {
    const HWND fg = o_GetForegroundWindow();
    if (!fg || fg == h || IsTopmost(h) || IsTopmost(fg)) return HWND_TOP;
    wchar_t cls[16] = L"";
    GetClassNameW(fg, cls, 16);
    if (!lstrcmpW(cls, L"Progman") || !lstrcmpW(cls, L"WorkerW")) return HWND_TOP;
    return fg;
}

void PlaceBehind(HWND h) {
    const HWND after = BehindForeground(h);
    if (after == HWND_TOP) return;
    // 重なり順の変更を、アプリがWM_WINDOWPOSCHANGINGで打ち消せないようにする。
    // 所有関係のある窓をまとめて動かすと、逆に手前へ出ることがあったため、1つずつ動かす。
    [[maybe_unused]] const BOOL ok =
        o_SetWindowPos(h, after, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING |
                           SWP_NOOWNERZORDER);
    Trace(ok ? "PlaceBehind=1" : "PlaceBehind=0", h, after,
          static_cast<UINT>(GetWindowLongW(h, GWL_EXSTYLE)));
}

bool IsAbove(HWND h, HWND base) {
    int guard = 0;
    for (HWND w = GetWindow(base, GW_HWNDPREV); w && guard < 5000; w = GetWindow(w, GW_HWNDPREV), ++guard) {
        if (w == h) return true;
    }
    return false;
}

// 表示で手前に出ていたら後ろへ移す。
void KeepBehind(HWND h) {
    const HWND after = BehindForeground(h);
    if (after == HWND_TOP) return;
    // ダイアログの表示では、所有者も一緒に手前へ出ることがある
    const HWND owner = GetAncestor(h, GA_ROOTOWNER);
    if (owner && owner != h && IsAbove(owner, after)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(owner, &pid);
        if (Contains(g_shared, pid)) PlaceBehind(owner);
    }
    if (IsAbove(h, after)) PlaceBehind(h);
}

// クリックされた窓を、対象の窓の中でいちばん手前にする。対象でない窓との順番は、
// すでに対象のいちばん上の窓がある位置までしか変えず、作業中の窓も覆わない。
void RaiseAmongTargets(HWND h) {
    if (!IsTopLevel(h) || IsTopmost(h)) return;
    struct Context {
        HWND root;
        HWND first;                // 対象のいちばん上の窓
        std::vector<HWND> family;  // hと所有関係でつながる窓。上から順
    } c{GetAncestor(h, GA_ROOTOWNER), nullptr, {}};
    EnumWindows(
        [](HWND w, LPARAM param) -> BOOL {
            auto& ctx = *reinterpret_cast<Context*>(param);
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            if (!Contains(g_shared, pid) || !IsWindowVisible(w) || IsIconic(w) || IsTopmost(w)) return TRUE;
            if (!ctx.first) ctx.first = w;
            if (GetAncestor(w, GA_ROOTOWNER) == ctx.root) ctx.family.push_back(w);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&c));
    // 所有する窓は、所有される窓より手前に出さない
    const bool owns = std::any_of(c.family.begin(), c.family.end(),
                                  [&](HWND w) { return GetWindow(w, GW_OWNER) == h; });
    const auto self = std::find(c.family.begin(), c.family.end(), h);
    if (self == c.family.end()) return;
    if (!owns) std::rotate(c.family.begin(), self, self + 1);
    if (c.first == c.family.front()) return;
    HWND after = GetWindow(c.first, GW_HWNDPREV);
    if (!after) return;  // 対象が全体の一番上にある。作業中の窓がないので、動かす基準もない
    for (const HWND w : c.family) {
        if (w == after) continue;
        o_SetWindowPos(w, after, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOOWNERZORDER |
                           (OwnedBy(w, GetCurrentThreadId()) ? 0u : SWP_ASYNCWINDOWPOS));
        after = w;
    }
    KeepBehind(h);
}

// 最大化。ShowWindowにはアクティブにしない指定がないため、最大化の状態と位置だけを設定する。
bool MaximizeQuietly(HWND h) {
    const OwnShow own(h);
    if (IsIconic(h)) o_ShowWindow(h, SW_SHOWNOACTIVATE);
    if (!IsZoomed(h)) {
        // 元に戻すときの位置を、Windowsに覚えさせておく
        WINDOWPLACEMENT place{};
        place.length = sizeof(place);
        if (!GetWindowPlacement(h, &place)) return false;
        place.showCmd = IsWindowVisible(h) ? SW_SHOWNA : SW_HIDE;
        if (!o_SetWindowPlacement(h, &place)) return false;
    }
    MONITORINFO mi{}, primary{};
    mi.cbSize = primary.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi) ||
        !GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &primary)) {
        return false;
    }
    const LONG style = GetWindowLongW(h, GWL_STYLE);
    const UINT dpi = GetDpiForWindow(h);
    const int border = (style & WS_THICKFRAME) ? GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) +
                                                     GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi)
                                               : 0;
    // タイトルバーと最大化ボタンのある窓は、タスクバーを避ける
    const bool work = (style & WS_CAPTION) == WS_CAPTION && (style & WS_MAXIMIZEBOX);
    const RECT area = work ? mi.rcWork : mi.rcMonitor;
    MINMAXINFO info{};
    const LONG width = primary.rcMonitor.right - primary.rcMonitor.left;
    const LONG height = primary.rcMonitor.bottom - primary.rcMonitor.top;
    info.ptMaxSize = {width + 2 * border, height + 2 * border};
    info.ptMaxPosition = {-border, -border};
    info.ptMinTrackSize = {GetSystemMetricsForDpi(SM_CXMINTRACK, dpi), GetSystemMetricsForDpi(SM_CYMINTRACK, dpi)};
    info.ptMaxTrackSize = {GetSystemMetricsForDpi(SM_CXMAXTRACK, dpi), GetSystemMetricsForDpi(SM_CYMAXTRACK, dpi)};
    const MINMAXINFO before = info;
    SendMessageW(h, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&info));
    int x = area.left - border, y = area.top - border;
    int cx = area.right - area.left + 2 * border, cy = area.bottom - area.top + 2 * border;
    if (memcmp(&info.ptMaxSize, &before.ptMaxSize, sizeof(POINT))) {  // アプリが大きさを決めた
        cx = info.ptMaxSize.x;
        cy = info.ptMaxSize.y;
    }
    if (memcmp(&info.ptMaxPosition, &before.ptMaxPosition, sizeof(POINT))) {
        x = mi.rcMonitor.left + info.ptMaxPosition.x;
        y = mi.rcMonitor.top + info.ptMaxPosition.y;
    }
    SetWindowLongW(h, GWL_STYLE, style | WS_MAXIMIZE);
    const bool placed = o_SetWindowPos(h, BehindForeground(h), x, y, cx, cy,
                                       SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW) != FALSE;
    KeepBehind(h);
    return placed;
}

BOOL ShowQuietly(HWND h, int cmd, HookId id, decltype(&::ShowWindow) original) {
    if (!IsTopLevel(h) || !Quiet()) return original(h, cmd);
    int quiet = cmd;
    bool activate = false;
    if (cmd == SW_SHOWMAXIMIZED) {
        Count(id);
        const BOOL visible = IsWindowVisible(h);
        Mark(h);
        if (!OwnedBy(h, GetCurrentThreadId()) || !MaximizeQuietly(h)) Stop(g_shared, kUnsupported, id);
        else ActivateLocal(h);
        return visible;
    }
    if (!QuietShow(quiet, activate)) {
        Stop(g_shared, kUnsupported, id);
        return original(h, cmd);
    }
    if (quiet != cmd) Count(id);
    const bool shows = quiet == SW_SHOWNOACTIVATE || quiet == SW_SHOWNA;
    if (quiet != SW_HIDE) Mark(h);
    if (shows) PlaceBehind(h);  // 一瞬でも手前に出ないよう、表示の前に置く
    if (id == kHookShowWindowAsync) {  // 後で、窓のスレッドが行う
        if ((quiet == SW_SHOWMINNOACTIVE) != (IsIconic(h) != FALSE)) SetPropW(h, kShowProp, LongToHandle(2));
    } else {
        SetPropW(h, kShowProp, LongToHandle(1));
    }
    const BOOL result = original(h, quiet);
    if (id != kHookShowWindowAsync) RemovePropW(h, kShowProp);
    Trace("ShowWindow", h, nullptr, static_cast<UINT>(quiet));
    if (shows) KeepBehind(h);
    Trace("ShowWindow後", h, nullptr, static_cast<UINT>(quiet));
    if (activate) ActivateLocal(h);
    if (cmd == SW_HIDE) RepairLocal();
    return result;
}

BOOL WINAPI H_ShowWindow(HWND h, int cmd) {
    return ShowQuietly(h, cmd, kHookShowWindow, o_ShowWindow);
}

BOOL WINAPI H_ShowWindowAsync(HWND h, int cmd) {
    return ShowQuietly(h, cmd, kHookShowWindowAsync, o_ShowWindowAsync);
}

// アクティブ化を外す。一番手前に出す指定は、作業中の窓のすぐ後ろに読み替える。
bool QuietPos(HWND h, HWND& after, UINT& flags) {
    if (!IsTopLevel(h)) return false;
    if (flags & SWP_SHOWWINDOW) Mark(h);
    if (after == HWND_TOP && !(flags & SWP_NOZORDER)) after = BehindForeground(h);
    if (flags & SWP_NOACTIVATE) return false;
    const bool activate =
        !(flags & SWP_HIDEWINDOW) && (!(flags & SWP_NOZORDER) || (flags & SWP_SHOWWINDOW));
    flags |= SWP_NOACTIVATE;
    return activate;
}

BOOL WINAPI H_SetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (!Quiet()) return o_SetWindowPos(h, after, x, y, cx, cy, flags);
    const bool hide = (flags & SWP_HIDEWINDOW) != 0;
    const bool raises = IsTopLevel(h) && (!(flags & SWP_NOZORDER) || (flags & SWP_SHOWWINDOW));
    const bool activate = QuietPos(h, after, flags);
    if (activate) Count(kHookSetWindowPos);
    constexpr UINT kStay = SWP_NOMOVE | SWP_NOSIZE;
    const BOOL result = [&] {
        const RealMaxBox box((flags & kStay) == kStay ? nullptr : h);
        return o_SetWindowPos(h, after, x, y, cx, cy, flags);
    }();
    Trace("SetWindowPos", h, after, flags);
    if (activate && result) ActivateLocal(h);
    // 所有関係や別の窓を基準にした指定で、手前に出ることもある
    if (raises && result && IsWindowVisible(h)) KeepBehind(h);
    if (hide && result) RepairLocal();
    return result;
}

HDWP WINAPI H_DeferWindowPos(HDWP d, HWND h, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (Quiet() && QuietPos(h, after, flags)) Count(kHookDeferWindowPos);
    return o_DeferWindowPos(d, h, after, x, y, cx, cy, flags);
}

BOOL WINAPI H_EndDeferWindowPos(HDWP d) {
    // どの窓が含まれるかは調べられないので、このスレッドの最大化した窓すべてで戻す
    std::vector<std::unique_ptr<RealMaxBox>> boxes;
    if (Quiet()) {
        EnumThreadWindows(
            GetCurrentThreadId(),
            [](HWND h, LPARAM out) -> BOOL {
                auto box = std::make_unique<RealMaxBox>(h);
                if (box->h) reinterpret_cast<decltype(boxes)*>(out)->push_back(std::move(box));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&boxes));
    }
    return o_EndDeferWindowPos(d);
}

BOOL WINAPI H_MoveWindow(HWND h, int x, int y, int cx, int cy, BOOL repaint) {
    const RealMaxBox box(Quiet() ? h : nullptr);
    return o_MoveWindow(h, x, y, cx, cy, repaint);
}

BOOL WINAPI H_SetWindowPlacement(HWND h, const WINDOWPLACEMENT* p) {
    if (!p || !IsTopLevel(h) || !Quiet()) return o_SetWindowPlacement(h, p);
    WINDOWPLACEMENT copy = *p;
    int cmd = static_cast<int>(copy.showCmd);
    bool activate = false;
    if (cmd == SW_SHOWMAXIMIZED) {
        copy.showCmd = IsWindowVisible(h) ? SW_SHOWNOACTIVATE : SW_HIDE;
        const OwnShow own(h);
        if (!o_SetWindowPlacement(h, &copy)) return FALSE;
        H_ShowWindow(h, SW_SHOWMAXIMIZED);
        return TRUE;
    }
    if (!QuietShow(cmd, activate)) {
        Stop(g_shared, kUnsupported, kHookSetWindowPlacement);
        return o_SetWindowPlacement(h, p);
    }
    if (cmd != static_cast<int>(copy.showCmd)) Count(kHookSetWindowPlacement);
    copy.showCmd = static_cast<UINT>(cmd);
    if (cmd != SW_HIDE) Mark(h);
    const OwnShow own(h);
    const BOOL result = o_SetWindowPlacement(h, &copy);
    if (result && IsWindowVisible(h)) KeepBehind(h);
    if (activate && result) ActivateLocal(h);
    return result;
}

HWND VirtualForeground() {
    const HWND h = static_cast<HWND>(LongToHandle(g_shared->foreground));
    return h && IsWindow(h) ? h : ActiveOf(GetCurrentThreadId());
}

HWND WINAPI H_GetForegroundWindow() {
    return Quiet() ? VirtualForeground() : o_GetForegroundWindow();
}

BOOL WINAPI H_GetGUIThreadInfo(DWORD tid, PGUITHREADINFO info) {
    if (tid == 0 && Quiet()) {
        const HWND h = VirtualForeground();
        tid = h ? GetWindowThreadProcessId(h, nullptr) : GetCurrentThreadId();
    }
    const BOOL result = o_GetGUIThreadInfo(tid, info);
    if (result && Quiet() && FindState(tid)) {
        info->hwndActive = ActiveOf(tid);
        info->hwndFocus = FocusOf(tid);
        const HWND capture = VirtualCapture();
        info->hwndCapture = OwnedBy(capture, tid) ? capture : nullptr;
    }
    return result;
}

// 最初から表示する指定を外して作り、アクティブにしない方法で表示する。
bool HideAtCreate(DWORD ex, DWORD& style, HWND parent) {
    if ((style & WS_CHILD) || !(style & WS_VISIBLE) || (ex & WS_EX_NOACTIVATE) ||
        parent == HWND_MESSAGE || !Quiet()) {
        return false;
    }
    Count(kHookCreateWindow);
    style &= ~static_cast<DWORD>(WS_VISIBLE | WS_MAXIMIZE);
    return true;
}

void ShowCreated(HWND h, DWORD style) {
    if (!h) return;
    const DWORD error = GetLastError();
    H_ShowWindow(h, (style & WS_MINIMIZE) ? SW_SHOWMINNOACTIVE : (style & WS_MAXIMIZE) ? SW_SHOWMAXIMIZED : SW_SHOW);
    SetLastError(error);
}

HWND WINAPI H_CreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int cx,
                              int cy, HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    const DWORD asked = style;
    const bool hidden = HideAtCreate(ex, style, parent);
    const HWND h =
        o_CreateWindowExW(ex, cls, name, style, x, y, cx, cy, parent, menu, inst, param);
    Trace("CreateWindowExW", h, parent, style);
    if (hidden) ShowCreated(h, asked);
    return h;
}

HWND WINAPI H_CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int cx,
                              int cy, HWND parent, HMENU menu, HINSTANCE inst, LPVOID param) {
    const DWORD asked = style;
    const bool hidden = HideAtCreate(ex, style, parent);
    const HWND h =
        o_CreateWindowExA(ex, cls, name, style, x, y, cx, cy, parent, menu, inst, param);
    if (hidden) ShowCreated(h, asked);
    return h;
}

// 子プロセスへの注入は、対象の確認と記録を一か所で行うため制御側に頼む。
bool RequestInject(DWORD pid) {
    const Name name = PipeName(g_shared->controllerPid);
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int i = 0; i < 5 && pipe == INVALID_HANDLE_VALUE; ++i) {
        pipe = CreateFileW(name.text, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_PIPE_BUSY) return false;
            WaitNamedPipeW(name.text, 2000);
        }
    }
    if (pipe == INVALID_HANDLE_VALUE) return false;
    ULONG server = 0;
    DWORD readMode = PIPE_READMODE_MESSAGE;
    InjectRequest request{kMagic, pid};
    InjectReply reply{};
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool ok = false;
    if (ov.hEvent && GetNamedPipeServerProcessId(pipe, &server) &&
        server == g_shared->controllerPid &&
        SetNamedPipeHandleState(pipe, &readMode, nullptr, nullptr)) {
        DWORD got = 0;
        BOOL done = TransactNamedPipe(pipe, &request, sizeof(request), &reply, sizeof(reply), &got, &ov);
        if (!done && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ov.hEvent, 25000) != WAIT_OBJECT_0) CancelIoEx(pipe, &ov);
            done = GetOverlappedResult(pipe, &ov, &got, TRUE);  // 取り消しの完了まで待つ
        }
        ok = done && got == sizeof(reply) && reply.ok == 1;
    }
    if (ov.hEvent) CloseHandle(ov.hEvent);
    CloseHandle(pipe);
    return ok;
}

// コンソールの窓は別のプロセスが作って手前に出すため、窓の関数の差し替えでは抑えられない。
// 隠して作らせ、その後でアクティブにせずに、作業中の窓の後ろへ出す。
BOOL WINAPI H_AllocConsole() {
    if (!Quiet() || GetConsoleCP()) return o_AllocConsole();
    struct Options {
        int mode;  // 1: 新しい窓
        BOOL useShowWindow;
        WORD showWindow;
    } options{1, TRUE, SW_HIDE};
    using Alloc = HRESULT(WINAPI*)(const Options*, int*);
    const auto alloc = reinterpret_cast<Alloc>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "AllocConsoleWithOptions")));
    if (!alloc) {
        Stop(g_shared, kUnsupported, kHookConsole);
        return o_AllocConsole();
    }
    int made = 0;
    const HRESULT hr = alloc(&options, &made);
    if (FAILED(hr)) {
        SetLastError(static_cast<DWORD>(HRESULT_CODE(hr)));
        return FALSE;
    }
    if (const HWND h = GetConsoleWindow()) {
        PlaceBehind(h);
        o_ShowWindow(h, SW_SHOWNA);
        KeepBehind(h);
    }
    return TRUE;
}

// 起動するのがコンソールのプログラムか。分からなければfalse。
bool IsConsoleProgram(const wchar_t* app, const wchar_t* cmd) {
    wchar_t path[MAX_PATH] = L"";
    if (app) {
        lstrcpynW(path, app, MAX_PATH);
    } else if (cmd) {
        wchar_t first[MAX_PATH] = L"";
        const bool quoted = *cmd == L'"';
        if (quoted) ++cmd;
        for (int i = 0; i < MAX_PATH - 1 && *cmd && *cmd != (quoted ? L'"' : L' '); ++i) first[i] = *cmd++;
        if (!SearchPathW(nullptr, first, L".exe", MAX_PATH, path, nullptr)) return false;
    }
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS nt{};
    DWORD got = 0;
    // SubsystemはPEとPE32+で同じ位置にある
    const bool ok = ReadFile(file, &dos, sizeof(dos), &got, nullptr) && dos.e_magic == IMAGE_DOS_SIGNATURE &&
                    SetFilePointer(file, dos.e_lfanew, nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
                    ReadFile(file, &nt, sizeof(nt), &got, nullptr) && nt.Signature == IMAGE_NT_SIGNATURE;
    CloseHandle(file);
    return ok && nt.OptionalHeader.Subsystem == IMAGE_SUBSYSTEM_WINDOWS_CUI;
}

// 新しいコンソールの窓を出す子なら、窓を隠す指定に変えた写しを使う。
template <class Info, class InfoEx>
Info* HideConsole(DWORD flags, Info* si, InfoEx& copy, bool console) {
    if (!si || !Active() || !console || (flags & (CREATE_NO_WINDOW | DETACHED_PROCESS))) return si;
    if (!(flags & CREATE_NEW_CONSOLE) && GetConsoleCP()) return si;  // 親のコンソールを使う
    if (si->cb != sizeof(Info) && si->cb != sizeof(InfoEx)) return si;
    CopyMemory(&copy, si, si->cb);
    copy.StartupInfo.dwFlags |= STARTF_USESHOWWINDOW;
    copy.StartupInfo.wShowWindow = SW_HIDE;
    return &copy.StartupInfo;
}

template <class Create>
BOOL CreateChild(DWORD flags, LPPROCESS_INFORMATION pi, Create create) {
    if (!pi || !Active()) return create(flags);
    Count(kHookCreateProcess);
    if (!create(flags | CREATE_SUSPENDED)) return FALSE;
    const DWORD error = GetLastError();
    // 適用できなければAIの操作を止める。対象アプリの動作は壊さないよう、子は通常どおり動かす。
    if (!RequestInject(pi->dwProcessId)) {
        Stop(g_shared, kInjectFailed, static_cast<LONG>(pi->dwProcessId));
    }
    if (!(flags & CREATE_SUSPENDED)) ResumeThread(pi->hThread);
    SetLastError(error);
    return TRUE;
}

BOOL WINAPI H_CreateProcessW(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa,
                             LPSECURITY_ATTRIBUTES ta, BOOL inherit, DWORD flags, LPVOID env,
                             LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi) {
    STARTUPINFOEXW copy{};
    si = HideConsole(flags, si, copy, Active() && IsConsoleProgram(app, cmd));
    return CreateChild(flags, pi, [&](DWORD f) {
        return o_CreateProcessW(app, cmd, pa, ta, inherit, f, env, dir, si, pi);
    });
}

// 本物は、本物のカーソルの下にある窓（人が使っているアプリも含む）に落としうるので、始めさせない。
HRESULT WINAPI H_DoDragDrop(LPDATAOBJECT data, LPDROPSOURCE source, DWORD allowed, LPDWORD effect) {
    if (!Active()) return o_DoDragDrop(data, source, allowed, effect);
    Stop(g_shared, kUnsupported, kHookDoDragDrop);
    if (effect) *effect = DROPEFFECT_NONE;
    return DRAGDROP_S_CANCEL;
}

// Chromiumは、制限つきのトークンで補助プロセスを作るときにこちらを使う。
BOOL WINAPI H_CreateProcessAsUserW(HANDLE token, LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES pa,
                                   LPSECURITY_ATTRIBUTES ta, BOOL inherit, DWORD flags, LPVOID env,
                                   LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi) {
    STARTUPINFOEXW copy{};
    si = HideConsole(flags, si, copy, Active() && IsConsoleProgram(app, cmd));
    return CreateChild(flags, pi, [&](DWORD f) {
        return o_CreateProcessAsUserW(token, app, cmd, pa, ta, inherit, f, env, dir, si, pi);
    });
}

BOOL WINAPI H_CreateProcessA(LPCSTR app, LPSTR cmd, LPSECURITY_ATTRIBUTES pa,
                             LPSECURITY_ATTRIBUTES ta, BOOL inherit, DWORD flags, LPVOID env,
                             LPCSTR dir, LPSTARTUPINFOA si, LPPROCESS_INFORMATION pi) {
    wchar_t wideApp[MAX_PATH] = L"", wideCmd[1024] = L"";
    if (app) MultiByteToWideChar(CP_ACP, 0, app, -1, wideApp, MAX_PATH);
    if (cmd) MultiByteToWideChar(CP_ACP, 0, std::string(cmd).substr(0, 1000).c_str(), -1, wideCmd, 1024);
    STARTUPINFOEXA copy{};
    si = HideConsole(flags, si, copy, Active() && IsConsoleProgram(app ? wideApp : nullptr, cmd ? wideCmd : nullptr));
    return CreateChild(flags, pi, [&](DWORD f) {
        return o_CreateProcessA(app, cmd, pa, ta, inherit, f, env, dir, si, pi);
    });
}

// 失敗したとき、何番目の関数かをエラーに含めるための通し番号
DWORD g_hookCount;

bool Hook(const wchar_t* module, const char* name, void* detour, void** original) {
    ++g_hookCount;
    return MH_CreateHookApi(module, name, detour, original) == MH_OK;
}

bool CreateHooks() {
#define H(module, prefix, name)                                      \
    Hook(module, prefix #name, reinterpret_cast<void*>(&H_##name), \
         reinterpret_cast<void**>(&o_##name))
    // user32の内部（MessageBoxなど）からの呼び出しも通るよう、win32u側を差し替える
    return H(L"win32u.dll", "NtUser", SetForegroundWindow) &&
           H(L"win32u.dll", "NtUser", SetActiveWindow) && H(L"win32u.dll", "NtUser", SetFocus) &&
           H(L"win32u.dll", "NtUser", ShowWindow) && H(L"win32u.dll", "NtUser", ShowWindowAsync) &&
           H(L"win32u.dll", "NtUser", SetWindowPos) &&
           H(L"win32u.dll", "NtUser", SetWindowPlacement) &&
           H(L"win32u.dll", "NtUser", DestroyWindow) &&
           // この3つはwin32uを通らず、user32が内部のメモリを直接読む
           H(L"user32.dll", "", GetForegroundWindow) && H(L"user32.dll", "", GetActiveWindow) &&
           H(L"user32.dll", "", GetFocus) && H(L"user32.dll", "", DefWindowProcW) &&
           H(L"user32.dll", "", DefWindowProcA) &&
           Hook(L"win32u.dll", "NtUserMessageCall", reinterpret_cast<void*>(&H_NtMessageCall),
                reinterpret_cast<void**>(&o_NtMessageCall)) &&
           H(L"win32u.dll", "NtUser", GetGUIThreadInfo) &&
           H(L"user32.dll", "", SwitchToThisWindow) && H(L"user32.dll", "", DeferWindowPos) &&
           H(L"user32.dll", "", EndDeferWindowPos) && H(L"win32u.dll", "NtUser", MoveWindow) &&
           H(L"user32.dll", "", CreateWindowExW) && H(L"user32.dll", "", CreateWindowExA) &&
           H(L"kernelbase.dll", "", AllocConsole) &&
           H(L"kernelbase.dll", "", CreateProcessW) && H(L"kernelbase.dll", "", CreateProcessA) &&
           H(L"kernelbase.dll", "", CreateProcessAsUserW) && H(L"ole32.dll", "", DoDragDrop) &&
#ifdef _WIN64
           H(L"user32.dll", "", GetWindowLongPtrW) && H(L"user32.dll", "", GetWindowLongPtrA) &&
           H(L"user32.dll", "", SetWindowLongPtrW) && H(L"user32.dll", "", SetWindowLongPtrA) &&
#endif
           H(L"user32.dll", "", GetWindowLongW) && H(L"user32.dll", "", GetWindowLongA) &&
           H(L"user32.dll", "", SetWindowLongW) && H(L"user32.dll", "", SetWindowLongA) &&
           H(L"user32.dll", "", GetWindowInfo);
#undef H
}

// 起動済みの対象では、スレッドが差し替え前のGetMessageの中で待っている。メッセージは送らず、
// 1ピクセルの再描画を頼んで戻らせると、次からは差し替えた側を通る。
void WakeWindows() {
    if (!Active()) return;  // 起動時から適用する場合は、まだ窓がない
    EnumWindows(
        [](HWND h, LPARAM) -> BOOL {
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid == GetCurrentProcessId() && IsWindowVisible(h)) {
                const RECT r = {0, 0, 1, 1};
                RedrawWindow(h, &r, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
            }
            return TRUE;
        },
        0);
}

}  // namespace hook

// 注入側が別スレッドで呼ぶ。引数は制御側のPID。0なら成功。
// 途中で失敗したらフックを1つも有効にしないので、対象の動作は変わらない。
extern "C" DWORD WINAPI SwanInit(LPVOID param) {
    using namespace swan;
    using namespace hook;
    // 前のセッションが終わっていれば、同じDLLのまま新しいセッションに切り替える
    static bool hooked = false;
    if (g_shared && (!hooked || Active())) return 1;
    const DWORD controllerPid = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(param));
    HANDLE map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE,
                                  SessionName(controllerPid).text);
    if (!map) return 2;
    auto* shared = static_cast<Shared*>(
        MapViewOfFile(map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Shared)));
    CloseHandle(map);
    if (!shared) return 3;
    if (shared->magic != kMagic || shared->version != kVersion ||
        shared->controllerPid != controllerPid) {
        UnmapViewOfFile(shared);
        return 4;
    }
    HANDLE controller = OpenProcess(SYNCHRONIZE, FALSE, controllerPid);
    HANDLE event = OpenInput(controllerPid);
    if (!controller || !event) {
        if (controller) CloseHandle(controller);
        if (event) CloseHandle(event);
        UnmapViewOfFile(shared);
        return 5;
    }
    // 実行中のDLLは外さない方針なので、対象の終了まで固定する
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            reinterpret_cast<LPCWSTR>(&SwanInit), &self)) {
        return 6;
    }
    // 他のスレッドが使っている可能性があるので、前のセッションの共有メモリとハンドルは解放しない。
    // g_sharedを最後に替えるまでは、前の（終わった）セッションとして素通しのまま動く。
    g_controller = controller;
    UseInput(event);
    MemoryBarrier();
    g_shared = shared;
    if (hooked) {
        WakeWindows();
        return 0;
    }
    if (!LoadLibraryW(L"ole32.dll")) return 10;  // 後から読み込まれても、差し替えが漏れないようにする
    if (MH_Initialize() != MH_OK) return 7;
    if (!CreateHooks() || !CreateInputHooks() || !CreateClipboardHooks() || !CreateDropHooks()) return 800 + g_hookCount;
    if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        MH_DisableHook(MH_ALL_HOOKS);
        return 9;
    }
    hooked = true;
    WakeWindows();
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    // CRTを静的にリンクしているため、DisableThreadLibraryCallsは使わない
    UNREFERENCED_PARAMETER(inst);
    UNREFERENCED_PARAMETER(reason);
    return TRUE;
}
