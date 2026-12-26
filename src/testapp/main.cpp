// Swanizerの検証用テストアプリ。
// 受け取ったメッセージ、RawInput、キー状態、カーソル、フォーカスを記録し、
// 前面化の要求、ダイアログ、メニュー、ドラッグ、子プロセスの起動を試せる。
#include "common/lang.h"
#include "common/log.h"

#include <commdlg.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace {

enum Action : UINT {
    kSetForeground = 100,
    kBringToTop,
    kSetWindowPosTop,
    kMinimizeRestore,
    kSetActive,
    kSetFocusEdit,
    kNewWindow,
    kMessageBox,
    kModalDialog,
    kFileDialog,
    kPopupMenu,
    kChildSame,
    kChildOther,
    kChildShell,
    kActionEnd,
    kButton = 200,
    kDelay,
    kEdit,
    kPopupItem,
    kSubItem,
};

struct ActionInfo {
    Action id;
    const wchar_t* name;  // --action で使う名前
    const wchar_t* label;
};

const ActionInfo kActions[] = {
    {kSetForeground, L"foreground", L"SetForegroundWindow"},
    {kBringToTop, L"bringtop", L"BringWindowToTop"},
    {kSetWindowPosTop, L"postop", L"SetWindowPos (HWND_TOP)"},
    {kMinimizeRestore, L"restore", swan::T(L"最小化して復元 (ShowWindow)", L"Minimize and restore (ShowWindow)")},
    {kSetActive, L"active", L"SetActiveWindow"},
    {kSetFocusEdit, L"focus", swan::T(L"SetFocus (入力欄)", L"SetFocus (text box)")},
    {kNewWindow, L"newwindow", swan::T(L"別ウィンドウ (WS_VISIBLE)", L"Another window (WS_VISIBLE)")},
    {kMessageBox, L"messagebox", L"MessageBox"},
    {kModalDialog, L"dialog", swan::T(L"モーダルダイアログ", L"Modal dialog")},
    {kFileDialog, L"filedialog", swan::T(L"ファイルを開くダイアログ", L"Open file dialog")},
    {kPopupMenu, L"popup", L"TrackPopupMenu"},
    {kChildSame, L"child", swan::T(L"子プロセス (同じbit数)", L"Child process (same bitness)")},
    {kChildOther, L"childother", swan::T(L"子プロセス (違うbit数)", L"Child process (other bitness)")},
    {kChildShell, L"childshell", swan::T(L"子プロセス (ShellExecute)", L"Child process (ShellExecute)")},
};

constexpr UINT_PTR kPollTimer = 1;
constexpr UINT_PTR kExitTimer = 2;
constexpr UINT_PTR kHolderTimer = 3;
constexpr UINT_PTR kCoverTimer = 4;
constexpr UINT_PTR kSpawnTimer = 5;
constexpr UINT_PTR kRawMenuTimer = 6;
constexpr UINT_PTR kEndMenuTimer = 7;
constexpr UINT_PTR kMaximizeTimer = 8;
constexpr UINT_PTR kConsoleTimer = 9;
constexpr UINT_PTR kLateTimer = 10;
constexpr UINT_PTR kOutsideTimer = 11;
constexpr UINT_PTR kReplaceTimer = 12;
constexpr UINT kDelayMs = 3000;
constexpr int kBits = sizeof(void*) * 8;

swan::Log g_log;
HINSTANCE g_inst;
HWND g_main, g_canvas, g_edit, g_list, g_delay;
HFONT g_font;
std::wstring g_spawn;
std::wstring g_console;
bool g_dragDetect = false;
bool g_dragDrop = false;

// OLEのドラッグを始めるための最小の送り手
struct DropSource : IDropSource {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        *out = id == IID_IUnknown || id == IID_IDropSource ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL esc, DWORD keys) override {
        return esc ? DRAGDROP_S_CANCEL : keys & MK_LBUTTON ? S_OK : DRAGDROP_S_DROP;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
};
std::wstring g_childArgs = L"--child";  // 自動確認では終了時間も子に引き継ぐ

// キャンバスの状態
RECT g_box = {40, 40, 120, 120};
bool g_dragging = false;
bool g_looking = false;  // 右ドラッグの視点操作
POINT g_grab{};
POINT g_lookAnchor{};
int g_wheel = 0, g_yaw = 0, g_pitch = 0;
LONG g_rawX = 0, g_rawY = 0;

void Record(const wchar_t* kind, const std::wstring& detail, bool show = true) {
    const std::wstring line = g_log.Write(kind, detail);
    if (!show || !g_list) return;
    if (ListBox_GetCount(g_list) >= 500) ListBox_DeleteString(g_list, 0);
    // 日付を除いて表示する
    const int index = ListBox_AddString(g_list, line.substr(11).c_str());
    ListBox_SetTopIndex(g_list, index);
}

const wchar_t* WindowName(HWND h) {
    if (!h) return L"none";
    if (h == g_main) return L"main";
    if (h == g_canvas) return L"canvas";
    if (h == g_edit) return L"edit";
    if (h == g_list) return L"list";
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    return pid == GetCurrentProcessId() ? L"own" : L"other";
}

std::wstring Win(HWND h) {
    return swan::Format(L"%s(%p)", WindowName(h), static_cast<void*>(h));
}

const wchar_t* MessageName(UINT m) {
    switch (m) {
#define M(x) case x: return L## #x;
        M(WM_ACTIVATE) M(WM_ACTIVATEAPP) M(WM_NCACTIVATE) M(WM_MOUSEACTIVATE)
        M(WM_SETFOCUS) M(WM_KILLFOCUS) M(WM_CAPTURECHANGED) M(WM_CANCELMODE)
        M(WM_ENTERMENULOOP) M(WM_EXITMENULOOP) M(WM_ENTERSIZEMOVE) M(WM_EXITSIZEMOVE)
        M(WM_ENTERIDLE) M(WM_INITMENUPOPUP) M(WM_UNINITMENUPOPUP) M(WM_MENUSELECT) M(WM_SHOWWINDOW) M(WM_CLOSE) M(WM_COMMAND)
        M(WM_KEYDOWN) M(WM_KEYUP) M(WM_CHAR) M(WM_SYSKEYDOWN) M(WM_SYSKEYUP) M(WM_SYSCHAR)
        M(WM_MOUSEMOVE) M(WM_LBUTTONDOWN) M(WM_LBUTTONUP) M(WM_LBUTTONDBLCLK)
        M(WM_RBUTTONDOWN) M(WM_RBUTTONUP) M(WM_RBUTTONDBLCLK)
        M(WM_MBUTTONDOWN) M(WM_MBUTTONUP) M(WM_MBUTTONDBLCLK)
        M(WM_XBUTTONDOWN) M(WM_XBUTTONUP) M(WM_MOUSEWHEEL) M(WM_MOUSEHWHEEL)
        M(WM_NCMOUSEMOVE) M(WM_NCLBUTTONDOWN) M(WM_NCLBUTTONUP) M(WM_NCRBUTTONDOWN)
        M(WM_MOUSELEAVE)
#undef M
    }
    return nullptr;
}

bool IsKey(UINT m) { return m >= WM_KEYFIRST && m <= WM_KEYLAST; }

// GetMessageで受け取った入力。取得した時点のキー状態とカーソルも残し、矛盾を調べられるようにする。
void RecordOutside(const MSG& m);

void RecordQueued(const MSG& m) {
    RecordOutside(m);
    const bool input = IsKey(m.message) || (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) ||
                       (m.message >= WM_NCMOUSEMOVE && m.message <= WM_NCXBUTTONDBLCLK);
    const wchar_t* name = MessageName(m.message);
    if (!input || !name) return;
    std::wstring s = swan::Format(L"%s to=%s w=%llX l=%llX pt=%ld,%ld", name, Win(m.hwnd).c_str(),
                                  static_cast<unsigned long long>(m.wParam),
                                  static_cast<unsigned long long>(m.lParam), m.pt.x, m.pt.y);
    int vk = 0;
    switch (m.message) {
        case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP:
            vk = static_cast<int>(m.wParam); break;
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: vk = VK_LBUTTON; break;
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: vk = VK_RBUTTON; break;
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: vk = VK_MBUTTON; break;
    }
    if (vk) {
        s += swan::Format(L" vk=%02X keystate=%d async=%d", vk, GetKeyState(vk) < 0,
                          GetAsyncKeyState(vk) < 0);
    }
    POINT p{};
    if (GetCursorPos(&p)) s += swan::Format(L" cursor=%ld,%ld", p.x, p.y);
    const bool move = m.message == WM_MOUSEMOVE || m.message == WM_NCMOUSEMOVE;
    Record(L"QUEUE", s, !move);
}

// ---- 人の操作が、入力とは別の形で届く経路（--outside） ----

struct DropTarget : IDropTarget {
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        *out = id == IID_IUnknown || id == IID_IDropTarget ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject*, DWORD, POINTL, DWORD* effect) override { return Note(L"enter", effect); }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override {
        *effect = DROPEFFECT_COPY;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        Record(L"DROP", L"leave");
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject*, DWORD, POINTL, DWORD* effect) override { return Note(L"drop", effect); }
    static HRESULT Note(const wchar_t* what, DWORD* effect) {
        Record(L"DROP", what);
        *effect = DROPEFFECT_COPY;
        return S_OK;
    }
} g_dropTarget;

constexpr UINT kProbe = WM_APP + 1;

// 届いたことを自分で起こして記録する。操作中は記録が増えず、操作の前後では増えるのが正しい。
void StartOutside() {
    HRESULT hr = OleInitialize(nullptr);
    if (SUCCEEDED(hr)) hr = RegisterDragDrop(g_canvas, &g_dropTarget);
    DragAcceptFiles(g_list, TRUE);
    const BOOL key = RegisterHotKey(g_main, 1, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_F9);
    Record(L"OUTSIDE", swan::Format(L"dragdrop=%08lX hotkey=%d", hr, key));
    SetTimer(g_main, kOutsideTimer, 200, nullptr);
}

void TryOutside() {
    static int round = 0;
    ++round;
    PostMessageW(g_main, WM_HOTKEY, 0, round);  // 番号0は自分で起こした分。人が押した分は1
    if (HGLOBAL files = GlobalAlloc(GHND, sizeof(DROPFILES) + 8 * sizeof(wchar_t))) {
        auto* d = static_cast<DROPFILES*>(GlobalLock(files));
        d->pFiles = sizeof(DROPFILES);
        d->fWide = TRUE;
        lstrcpyW(reinterpret_cast<wchar_t*>(d + 1), L"C:\\x");
        GlobalUnlock(files);
        if (!PostMessageW(g_list, WM_DROPFILES, reinterpret_cast<WPARAM>(files), 0)) GlobalFree(files);
    }
    // OLEが呼ぶ相手を、OLEと同じ記録から取り出して呼ぶ
    if (auto* target = static_cast<IDropTarget*>(GetPropW(g_canvas, L"OleDropTargetInterface"))) {
        DWORD entered = DROPEFFECT_COPY, over = DROPEFFECT_COPY;
        target->DragEnter(nullptr, MK_LBUTTON, {}, &entered);
        target->DragOver(MK_LBUTTON, {}, &over);
        target->DragLeave();
        Record(L"PROBE", swan::Format(L"round=%d enter=%lu over=%lu", round, entered, over), false);
    } else {
        Record(L"PROBE", L"no target", false);
    }
    PostMessageW(g_main, kProbe, 0, 0);
}

void RecordOutside(const MSG& m) {
    if (m.message == WM_HOTKEY) Record(L"HOTKEY", swan::Format(L"id=%d", static_cast<int>(m.wParam)));
    if (m.message == WM_DROPFILES) {
        Record(L"DROPFILES", L"");
        DragFinish(reinterpret_cast<HDROP>(m.wParam));
    }
    if (m.message == kProbe) {
        const DWORD pos = GetMessagePos();
        POINT p{};
        GetCursorPos(&p);
        Record(L"POS", swan::Format(L"pos=%d,%d pt=%ld,%ld cursor=%ld,%ld", GET_X_LPARAM(pos), GET_Y_LPARAM(pos),
                                    m.pt.x, m.pt.y, p.x, p.y), false);
    }
}

// ウィンドウプロシージャに直接届く、フォーカスやモーダル状態の通知。
void RecordSent(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_ACTIVATE: case WM_ACTIVATEAPP: case WM_NCACTIVATE: case WM_MOUSEACTIVATE:
        case WM_SETFOCUS: case WM_KILLFOCUS: case WM_CAPTURECHANGED: case WM_CANCELMODE:
        case WM_ENTERMENULOOP: case WM_EXITMENULOOP: case WM_ENTERSIZEMOVE: case WM_EXITSIZEMOVE:
        case WM_SHOWWINDOW: case WM_CLOSE: case WM_COMMAND:
        case WM_INITMENUPOPUP: case WM_UNINITMENUPOPUP: case WM_MENUSELECT:
            Record(L"SENT", swan::Format(L"%s to=%s w=%llX l=%llX", MessageName(m), Win(h).c_str(),
                                         static_cast<unsigned long long>(w),
                                         static_cast<unsigned long long>(l)));
            break;
    }
}

void RecordRawInput(HRAWINPUT handle) {
    RAWINPUT raw{};
    UINT size = sizeof(raw);
    const UINT got = GetRawInputData(handle, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER));
    if (got == static_cast<UINT>(-1)) {
        Record(L"ERROR", swan::Format(L"GetRawInputData: %lu", GetLastError()));
        return;
    }
    if (raw.header.dwType == RIM_TYPEMOUSE) {
        const RAWMOUSE& m = raw.data.mouse;
        g_rawX += m.lLastX;
        g_rawY += m.lLastY;
        Record(L"RAW", swan::Format(L"mouse flags=%X buttons=%X data=%d dx=%ld dy=%ld", m.usFlags,
                                    m.usButtonFlags, static_cast<SHORT>(m.usButtonData), m.lLastX,
                                    m.lLastY),
               m.usButtonFlags != 0);
    } else if (raw.header.dwType == RIM_TYPEKEYBOARD) {
        const RAWKEYBOARD& k = raw.data.keyboard;
        Record(L"RAW", swan::Format(L"keyboard vk=%02X scan=%02X flags=%X msg=%X", k.VKey,
                                    k.MakeCode, k.Flags, k.Message));
    }
}

// 状態を問い合わせるAPIの結果を定期的に見て、変わったときだけ記録する。
void PollState() {
    static HWND lastFg, lastActive, lastFocus, lastCapture;
    static bool first = true;
    static bool down[256];
    static RECT lastClip;

    const HWND fg = GetForegroundWindow();
    const HWND active = GetActiveWindow();
    const HWND focus = GetFocus();
    const HWND capture = GetCapture();
    if (first || fg != lastFg || active != lastActive || focus != lastFocus ||
        capture != lastCapture) {
        GUITHREADINFO gui{sizeof(gui)};
        const BOOL ok = GetGUIThreadInfo(GetCurrentThreadId(), &gui);
        Record(L"STATE", swan::Format(L"foreground=%s active=%s focus=%s capture=%s gui=%d,%s,%s,%s",
                                      Win(fg).c_str(), Win(active).c_str(), Win(focus).c_str(),
                                      Win(capture).c_str(), ok, WindowName(gui.hwndActive),
                                      WindowName(gui.hwndFocus), WindowName(gui.hwndCapture)));
        lastFg = fg; lastActive = active; lastFocus = focus; lastCapture = capture;
    }
    RECT clip{};
    if (GetClipCursor(&clip) && (first || !EqualRect(&clip, &lastClip))) {
        Record(L"STATE", swan::Format(L"clip=%ld,%ld,%ld,%ld", clip.left, clip.top, clip.right,
                                      clip.bottom));
        lastClip = clip;
    }
    first = false;

    // GetAsyncKeyStateは他のアプリへの入力も返す。人が別のアプリで打った内容を
    // 記録しないよう、自分が前面だと見えているときだけ調べる。
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) {
        std::fill(std::begin(down), std::end(down), false);
        return;
    }
    for (int vk = 1; vk < 255; ++vk) {
        const bool now = GetAsyncKeyState(vk) < 0;
        if (now == down[vk]) continue;
        down[vk] = now;
        Record(L"ASYNC", swan::Format(L"vk=%02X down=%d", vk, now));
    }
}

LRESULT CALLBACK SubWindowProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    RecordSent(h, m, w, l);
    return DefWindowProcW(h, m, w, l);
}

INT_PTR CALLBACK DialogProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    RecordSent(h, m, w, l);
    if (m == WM_INITDIALOG) {
        SetWindowTextW(h, swan::T(L"テスト用モーダルダイアログ", L"Test modal dialog"));
        RECT r;
        GetClientRect(h, &r);
        HWND edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 12, 12,
                                    r.right - 24, 28, h, nullptr, g_inst, nullptr);
        HWND ok = CreateWindowExW(0, L"BUTTON", L"OK",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 12, 52, 100,
                                  32, h, reinterpret_cast<HMENU>(static_cast<UINT_PTR>(IDOK)), g_inst,
                                  nullptr);
        SetWindowFont(edit, g_font, FALSE);
        SetWindowFont(ok, g_font, FALSE);
        SetFocus(edit);
        return FALSE;
    }
    if (m == WM_COMMAND && (LOWORD(w) == IDOK || LOWORD(w) == IDCANCEL)) {
        EndDialog(h, LOWORD(w));
        return TRUE;
    }
    return FALSE;
}

void LaunchChild(Action action) {
    std::wstring exe = swan::ExePath();
    if (action == kChildOther) {
        const std::wstring other = kBits == 64 ? L"testapp32.exe" : L"testapp64.exe";
        exe = swan::ParentDir(exe) + L"\\" + other;
    }
    if (action == kChildShell) {
        SHELLEXECUTEINFOW info{sizeof(info)};
        info.fMask = SEE_MASK_NOCLOSEPROCESS;
        info.lpFile = exe.c_str();
        info.lpParameters = g_childArgs.c_str();
        info.nShow = SW_SHOWNORMAL;
        const BOOL ok = ShellExecuteExW(&info);
        const DWORD error = ok ? 0 : GetLastError();
        Record(L"RESULT", swan::Format(L"ShellExecuteEx=%d error=%lu pid=%lu", ok, error,
                                       info.hProcess ? GetProcessId(info.hProcess) : 0));
        if (info.hProcess) CloseHandle(info.hProcess);
        return;
    }
    std::wstring cmd = L"\"" + exe + L"\" " + g_childArgs;
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                   nullptr, &si, &pi);
    const DWORD error = ok ? 0 : GetLastError();
    Record(L"RESULT", swan::Format(L"CreateProcess=%d error=%lu pid=%lu", ok, error, pi.dwProcessId));
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// 補助プロセスの扱いを確かめるために、指定されたコマンドを起動する。
void Spawn(std::wstring cmd) {
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                                   nullptr, &si, &pi);
    Record(L"RESULT", swan::Format(L"spawn=%d pid=%lu", ok, pi.dwProcessId));
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// 公開関数を通さずに本物のメニューを開き、フックの漏れをわざと作る。制御側が見つけて止めるはず。
void ShowRawMenu() {
    using Track = BOOL(WINAPI*)(HMENU, UINT, int, int, HWND, LPTPMPARAMS);
    const auto track = reinterpret_cast<Track>(
        GetProcAddress(GetModuleHandleW(L"win32u.dll"), "NtUserTrackPopupMenuEx"));
    if (!track) return;
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, swan::T(L"漏れの確認", L"Leak check"));
    RECT r;
    GetWindowRect(g_canvas, &r);
    Record(L"ACTION", L"rawmenu");
    SetTimer(g_main, kEndMenuTimer, 500, nullptr);  // 開いたままにしない
    track(menu, TPM_RETURNCMD, r.left + 20, r.top + 20, g_main, nullptr);
    Record(L"RESULT", L"rawmenu closed");
    DestroyMenu(menu);
}

std::wstring RectText(HWND h) {
    RECT r;
    GetWindowRect(h, &r);
    return swan::Format(L"%ld,%ld,%ld,%ld", r.left, r.top, r.right, r.bottom);
}

// 最大化し、元に戻し、もう一度最大化する。
// 最大化した窓を、アプリが作業領域に置き直そうとする。普段のWindowsはこれを無視する。Unityが起動時に行う。
void TryReplace() {
    if (!IsZoomed(g_main)) return;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST), &mi)) return;
    const RECT& r = mi.rcWork;
    const int cx = r.right - r.left, cy = r.bottom - r.top;
    constexpr UINT kFlags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    std::wstring s = L"before=" + RectText(g_main);
    SetWindowPos(g_main, nullptr, r.left, r.top, cx, cy, kFlags);
    s += L" set=" + RectText(g_main);
    MoveWindow(g_main, r.left, r.top, cx, cy, TRUE);
    s += L" move=" + RectText(g_main);
    if (HDWP d = BeginDeferWindowPos(1)) {
        d = DeferWindowPos(d, g_main, nullptr, r.left, r.top, cx, cy, kFlags);
        if (d) EndDeferWindowPos(d);
    }
    Record(L"PLACE", s + L" defer=" + RectText(g_main));
}

void TryMaximize() {
    Record(L"MAX", L"before=" + RectText(g_main));
    ShowWindow(g_main, SW_SHOWMAXIMIZED);
    Record(L"MAX", swan::Format(L"zoomed=%d rect=", IsZoomed(g_main)) + RectText(g_main));
    ShowWindow(g_main, SW_RESTORE);
    Record(L"MAX", swan::Format(L"restored zoomed=%d rect=", IsZoomed(g_main)) + RectText(g_main));
    ShowWindow(g_main, SW_SHOWMAXIMIZED);
}

// コンソールの窓を作る。allocは自分のコンソール、childはコンソールの子プロセス。
void MakeConsole(const std::wstring& how) {
    if (how == L"alloc") {
        const BOOL ok = AllocConsole();
        const HWND h = GetConsoleWindow();
        Record(L"CONSOLE", swan::Format(L"alloc=%d visible=%d", ok, h && IsWindowVisible(h)));
        return;
    }
    std::wstring cmd = L"\"" + swan::ParentDir(swan::ExePath()) + L"\\monitor.exe\" --seconds 1";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, nullptr, &si, &pi);
    Record(L"CONSOLE", swan::Format(L"child=%d", ok));
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// 別のスレッドで、RawInputをGetRawInputBufferでまとめて読む。登録先もこのスレッドの窓に移す。
DWORD WINAPI RawBufferThread(void*) {
    HWND h = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, g_inst, nullptr);
    RAWINPUTDEVICE list[] = {{1, 2, RIDEV_INPUTSINK, h}, {1, 6, RIDEV_INPUTSINK, h}};
    if (!h || !RegisterRawInputDevices(list, 2, sizeof(RAWINPUTDEVICE))) return 1;
    Record(L"RAWBUF", L"ready", false);
    alignas(8) static BYTE buffer[8192];
    long x = 0, y = 0;
    for (;; Sleep(20)) {
        UINT size = sizeof(buffer);
        const UINT n = GetRawInputBuffer(reinterpret_cast<PRAWINPUT>(buffer), &size, sizeof(RAWINPUTHEADER));
        if (n == static_cast<UINT>(-1)) {
            Record(L"RAWBUF", swan::Format(L"error=%lu", GetLastError()), false);
            return 1;
        }
        const BYTE* p = buffer;
        for (UINT i = 0; i < n; ++i) {
            DWORD type, bytes;
            CopyMemory(&type, p, 4);
            CopyMemory(&bytes, p + 4, 4);
            // 64bitのWindowsでは、32bitのアプリでもヘッダーは24バイトになる
            if (type == RIM_TYPEMOUSE) {
                RAWMOUSE m;
                CopyMemory(&m, p + 24, sizeof(m));
                x += m.lLastX;
                y += m.lLastY;
                Record(L"RAWBUF", swan::Format(L"mouse buttons=%X sum=%ld,%ld n=%u", m.usButtonFlags, x, y, n), false);
            } else {
                RAWKEYBOARD k;
                CopyMemory(&k, p + 24, sizeof(k));
                Record(L"RAWBUF", swan::Format(L"key vk=%02X flags=%X n=%u", k.VKey, k.Flags, n), false);
            }
            p += (bytes + 7) & ~7u;
        }
    }
}

// 別のスレッドが持つ窓。スレッドをまたぐ入力とフォーカスを確かめる。
LRESULT CALLBACK SecondProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    RecordSent(h, m, w, l);
    if (m == WM_COMMAND && HIWORD(w) == EN_CHANGE) {
        wchar_t text[512];
        GetWindowTextW(reinterpret_cast<HWND>(l), text, 512);
        Record(L"EDIT2", text);
    }
    return DefWindowProcW(h, m, w, l);
}

DWORD WINAPI SecondThread(void*) {
    RECT r;
    GetWindowRect(g_main, &r);
    HWND h = CreateWindowExW(0, L"SwanTestSecond", swan::T(L"別スレッドの窓", L"Window on another thread"), WS_OVERLAPPEDWINDOW, r.right - 100,
                             r.top + 300, 360, 160, nullptr, nullptr, g_inst, nullptr);
    HWND edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 10, 10,
                                300, 30, h, nullptr, g_inst, nullptr);
    if (!h || !edit) return 1;
    ShowWindow(h, SW_SHOWNOACTIVATE);
    GetWindowRect(edit, &r);
    Record(L"LAYOUT2", swan::Format(L"edit=%ld,%ld,%ld,%ld", r.left, r.top, r.right, r.bottom));
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        RecordQueued(msg);
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

void ShowPopup() {
    HMENU menu = CreatePopupMenu();
    HMENU sub = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kPopupItem, swan::T(L"項目", L"Item"));
    AppendMenuW(sub, MF_STRING, kSubItem, swan::T(L"サブメニューの項目", L"Submenu item"));
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(sub), swan::T(L"サブメニュー", L"Submenu"));
    RECT r;
    GetWindowRect(g_canvas, &r);
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD, r.left + 20, r.top + 20, 0, g_main, nullptr);
    Record(L"RESULT", swan::Format(L"TrackPopupMenu=%d", cmd));
    DestroyMenu(menu);
}

void Run(UINT id) {
    const auto* info = std::find_if(std::begin(kActions), std::end(kActions),
                                    [id](const ActionInfo& a) { return a.id == id; });
    if (info == std::end(kActions)) return;
    Record(L"ACTION", swan::Format(L"%s foreground_before=%s", info->name,
                                   Win(GetForegroundWindow()).c_str()));
    long long result = 0;
    switch (info->id) {
        case kSetForeground: result = SetForegroundWindow(g_main); break;
        case kBringToTop: result = BringWindowToTop(g_main); break;
        case kSetWindowPosTop:
            result = SetWindowPos(g_main, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            break;
        case kMinimizeRestore:
            ShowWindow(g_main, SW_MINIMIZE);
            result = ShowWindow(g_main, SW_RESTORE);
            break;
        case kSetActive: result = SetActiveWindow(g_main) != nullptr; break;
        case kSetFocusEdit: result = SetFocus(g_edit) != nullptr; break;
        case kNewWindow:
            result = CreateWindowExW(0, L"SwanTestSub", swan::T(L"テスト用の別ウィンドウ", L"Another test window"),
                                     WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                                     420, 260, nullptr, nullptr, g_inst, nullptr) != nullptr;
            break;
        case kMessageBox:
            result = MessageBoxW(g_main, swan::T(L"テスト用のメッセージです。", L"This is a test message."), L"testapp", MB_OKCANCEL);
            break;
        case kModalDialog: {
            // 末尾の3つのWORDは、メニュー、クラス、題名がないことを示す
            struct alignas(4) { DLGTEMPLATE t; WORD zero[3]; } d{};
            d.t.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER;
            d.t.cx = 180;
            d.t.cy = 60;
            result = DialogBoxIndirectParamW(g_inst, &d.t, g_main, DialogProc, 0);
            break;
        }
        case kFileDialog: {
            wchar_t file[1024] = L"";
            OPENFILENAMEW ofn{sizeof(ofn)};
            ofn.hwndOwner = g_main;
            ofn.lpstrFile = file;
            ofn.nMaxFile = 1024;
            ofn.Flags = OFN_EXPLORER | OFN_NOCHANGEDIR | OFN_DONTADDTORECENT;
            result = GetOpenFileNameW(&ofn);  // 選んだパスは使わず、記録もしない
            break;
        }
        case kPopupMenu: ShowPopup(); return;
        case kChildSame: case kChildOther: case kChildShell: LaunchChild(info->id); return;
        default: return;
    }
    Record(L"RESULT", swan::Format(L"%s=%lld foreground_after=%s", info->name, result,
                                   Win(GetForegroundWindow()).c_str()));
}

void Request(UINT id) {
    if (Button_GetCheck(g_delay) == BST_CHECKED) {
        Record(L"ACTION", swan::Format(swan::T(L"%u を%u ms後に実行", L"run %u after %u ms"), id, kDelayMs));
        SetTimer(g_main, id, kDelayMs, nullptr);
    } else {
        Run(id);
    }
}

void EndLook() {
    if (!g_looking) return;
    g_looking = false;
    ClipCursor(nullptr);
    ShowCursor(TRUE);
    Record(L"DRAG", swan::Format(L"look end yaw=%d pitch=%d", g_yaw, g_pitch));
}

LRESULT CALLBACK CanvasProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    RecordSent(h, m, w, l);
    POINT p = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    switch (m) {
        case WM_LBUTTONDOWN:
            SetFocus(h);
            if (g_dragDrop) {
                IDataObject* data = nullptr;
                HRESULT hr = SHCreateDataObject(nullptr, 0, nullptr, nullptr, IID_PPV_ARGS(&data));
                static DropSource source;
                DWORD effect = 0;
                if (SUCCEEDED(hr)) {
                    hr = DoDragDrop(data, &source, DROPEFFECT_COPY, &effect);
                    data->Release();
                }
                Record(L"DRAGDROP", swan::Format(L"hr=%08lX effect=%lu", hr, effect));
                return 0;
            }
            if (g_dragDetect) {
                POINT s = p;
                ClientToScreen(h, &s);
                const BOOL drag = DragDetect(h, s);
                Record(L"DRAGDETECT", swan::Format(L"left=%d capture=%d", drag, GetCapture() == h));
                return 0;
            }
            if (!g_looking && PtInRect(&g_box, p)) {
                g_dragging = true;
                g_grab = {p.x - g_box.left, p.y - g_box.top};
                SetCapture(h);
                Record(L"DRAG", swan::Format(L"box start %ld,%ld", p.x, p.y));
            }
            return 0;
        case WM_LBUTTONUP:
            if (g_dragging) {
                g_dragging = false;
                ReleaseCapture();
                Record(L"DRAG", swan::Format(L"box end left=%ld top=%ld", g_box.left, g_box.top));
            }
            return 0;
        case WM_RBUTTONDOWN: {
            if (g_dragging) return 0;
            if (g_dragDetect) {
                POINT s = p;
                ClientToScreen(h, &s);
                Record(L"DRAGDETECT", swan::Format(L"right=%d", DragDetect(h, s)));
                return 0;
            }
            // ゲームや3Dツールの視点操作と同じく、カーソルを隠して元の位置に戻し続ける
            SetFocus(h);
            SetCapture(h);
            g_looking = true;
            GetCursorPos(&g_lookAnchor);
            RECT r;
            GetWindowRect(h, &r);
            ClipCursor(&r);
            ShowCursor(FALSE);
            Record(L"DRAG", swan::Format(L"look start %ld,%ld", g_lookAnchor.x, g_lookAnchor.y));
            return 0;
        }
        case WM_RBUTTONUP:
            if (g_looking) {
                EndLook();
                ReleaseCapture();
            }
            return 0;
        case WM_MOUSEMOVE:
            if (g_dragging) {
                OffsetRect(&g_box, p.x - g_grab.x - g_box.left, p.y - g_grab.y - g_box.top);
                InvalidateRect(h, nullptr, FALSE);
            } else if (g_looking) {
                POINT now;
                GetCursorPos(&now);
                if (now.x != g_lookAnchor.x || now.y != g_lookAnchor.y) {
                    g_yaw += now.x - g_lookAnchor.x;
                    g_pitch += now.y - g_lookAnchor.y;
                    SetCursorPos(g_lookAnchor.x, g_lookAnchor.y);
                    InvalidateRect(h, nullptr, FALSE);
                }
            }
            return 0;
        case WM_MOUSEWHEEL:
            g_wheel += GET_WHEEL_DELTA_WPARAM(w);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_CAPTURECHANGED:
            // 外からキャプチャを奪われた場合も、カーソルの制限を残さない
            g_dragging = false;
            EndLook();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT r;
            GetClientRect(h, &r);
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, r.right, r.bottom);
            HGDIOBJ oldBmp = SelectObject(mem, bmp);
            HGDIOBJ oldFont = SelectObject(mem, g_font);
            FillRect(mem, &r, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
            HBRUSH brush = CreateSolidBrush(RGB(40, 120, 200));
            FillRect(mem, &g_box, brush);
            DeleteObject(brush);
            const std::wstring text = swan::Format(
                swan::T(L"左ドラッグ: 四角の移動 / 右ドラッグ: 視点操作 / ホイール\n"
                L"wheel=%d  yaw=%d  pitch=%d  raw=%ld,%ld", L"Left drag: move the square / Right drag: look around / Wheel\nwheel=%d  yaw=%d  pitch=%d  raw=%ld,%ld"),
                g_wheel, g_yaw, g_pitch, g_rawX, g_rawY);
            RECT t = {8, r.bottom - 48, r.right, r.bottom};
            DrawTextW(mem, text.c_str(), -1, &t, DT_LEFT | DT_NOPREFIX);
            BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
            SelectObject(mem, oldFont);
            SelectObject(mem, oldBmp);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(h, &ps);
            return 0;
        }
    }
    return DefWindowProcW(h, m, w, l);
}

void Layout(int width, int height) {
    const int half = width / 2;
    MoveWindow(GetDlgItem(g_main, kButton), 8, 8, 120, 30, TRUE);
    MoveWindow(g_delay, 140, 8, std::max(0, half - 148), 30, TRUE);
    MoveWindow(g_edit, 8, 46, half - 16, 80, TRUE);
    MoveWindow(g_canvas, 8, 134, half - 16, std::max(0, height - 142), TRUE);
    MoveWindow(g_list, half, 8, width - half - 8, std::max(0, height - 16), TRUE);
}

void CheckCovered();
void RecordLayout();

// 本体を無効にして別の窓を出し、窓を消した後で本体を有効に戻す。Unityの保存ダイアログで見つかった順序。
void LateOwner() {
    static HWND popup = nullptr;
    static int step = 0;
    if (++step == 1) {
        EnableWindow(g_main, FALSE);
        popup = CreateWindowExW(0, L"SwanTestSub", L"lateowner", WS_POPUP | WS_CAPTION | WS_VISIBLE, 200, 200, 300, 200,
                                g_main, nullptr, g_inst, nullptr);
        SetTimer(g_main, kLateTimer, 400, nullptr);
    } else if (step == 2) {
        DestroyWindow(popup);
        Record(L"LATE", L"closed");
        SetTimer(g_main, kLateTimer, 1500, nullptr);
    } else {
        KillTimer(g_main, kLateTimer);
        EnableWindow(g_main, TRUE);
        Record(L"LATE", L"enabled");
    }
}

HGLOBAL ClipText(const wchar_t* text) {
    const size_t size = (wcslen(text) + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, size);
    void* p = mem ? GlobalLock(mem) : nullptr;
    if (p) {
        CopyMemory(p, text, size);
        GlobalUnlock(mem);
    }
    return mem;
}

// クリップボードの確認。人のものを書き換えないよう、Swanizerの専用のものに替わっているときだけ試す。
void TryClipboard() {
    const bool mine = HIWORD(GetClipboardSequenceNumber()) == 0x5357;
    Record(L"CLIP", swan::Format(L"private=%d formats=%d", mine, mine ? CountClipboardFormats() : -1));
    if (mine && OpenClipboard(g_main)) {
        AddClipboardFormatListener(g_main);
        EmptyClipboard();
        SetClipboardData(CF_UNICODETEXT, nullptr);  // 求められてから用意する
        CloseClipboard();
        OpenClipboard(g_main);
        HANDLE data = GetClipboardData(CF_TEXT);
        const char* text = data ? static_cast<const char*>(GlobalLock(data)) : nullptr;
        Record(L"CLIP", swan::Format(L"lazy=%d", text && !strcmp(text, "lazy")));
        if (text) GlobalUnlock(data);
        EmptyClipboard();
        CloseClipboard();
    }
    Record(L"CLIP", L"done");
}

LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    RecordSent(h, m, w, l);
    switch (m) {
        case WM_INPUT:
            RecordRawInput(reinterpret_cast<HRAWINPUT>(l));
            break;  // 後始末のためDefWindowProcにも渡す
        case WM_CLIPBOARDUPDATE:
            Record(L"CLIP", L"update");
            return 0;
        case WM_RENDERFORMAT:
            SetClipboardData(static_cast<UINT>(w), ClipText(L"lazy"));
            return 0;
        case WM_SIZE:
            if (g_list && w != SIZE_MINIMIZED) Layout(LOWORD(l), HIWORD(l));
            return 0;
        case WM_TIMER:
            if (w == kPollTimer) {
                PollState();
            } else if (w == kOutsideTimer) {
                TryOutside();
            } else if (w == kSpawnTimer) {
                KillTimer(h, w);
                Spawn(g_spawn);
            } else if (w == kRawMenuTimer) {
                KillTimer(h, w);
                ShowRawMenu();
            } else if (w == kConsoleTimer) {
                KillTimer(h, w);
                MakeConsole(g_console);
            } else if (w == kLateTimer) {
                LateOwner();
            } else if (w == kReplaceTimer) {
                TryReplace();
            } else if (w == kMaximizeTimer) {
                KillTimer(h, w);
                TryMaximize();
            } else if (w == kEndMenuTimer) {
                KillTimer(h, w);
                EndMenu();
            } else if (w == kCoverTimer) {
                CheckCovered();
            } else if (w == kHolderTimer) {
                // 比較の条件をそろえる役。自分が前面の間、他のプロセスの前面化を許可し続ける。
                static bool taken = false;
                if (!taken) {
                    taken = true;
                    ShowWindow(h, SW_MINIMIZE);
                    ShowWindow(h, SW_RESTORE);
                }
                if (GetForegroundWindow() == h) {
                    static int last = -1;
                    const int ok = AllowSetForegroundWindow(ASFW_ANY);
                    if (ok != last) Record(L"HOLDER", swan::Format(L"allow=%d", ok));
                    last = ok;
                }
            } else if (w == kExitTimer) {
                // モーダルの待機中でも終われるよう、直接終了する
                Record(L"EXIT", L"--exit-after");
                ExitProcess(0);
            } else {
                KillTimer(h, w);
                Run(static_cast<UINT>(w));
            }
            return 0;
        case WM_ENTERIDLE:
            // メニューが表示された位置。標準のメニューでも、置き換えたメニューでも同じ通知で分かる
            if (w == MSGF_MENU && l) {
                const HWND popup = reinterpret_cast<HWND>(l);
                const auto shown = reinterpret_cast<HMENU>(SendMessageW(popup, 0x01E1, 0, 0));  // MN_GETHMENU
                RECT r{};
                wchar_t cls[32] = L"";
                GetWindowRect(popup, &r);
                GetClassNameW(popup, cls, 32);
                Record(L"MENU", swan::Format(L"hwnd=%p class=%s items=%d rect=%ld,%ld,%ld,%ld", l, cls,
                                             GetMenuItemCount(shown), r.left, r.top, r.right, r.bottom));
            }
            return 0;
        case WM_EXITSIZEMOVE:
            RecordLayout();
            return 0;
        case WM_COMMAND: {
            const UINT id = LOWORD(w);
            if (id >= kSetForeground && id < kActionEnd) Request(id);
            if (id == kEdit && HIWORD(w) == EN_CHANGE) {
                wchar_t text[512];
                GetWindowTextW(g_edit, text, 512);
                Record(L"EDIT", text);
            }
            if (id == kButton && HIWORD(w) == BN_CLICKED) Record(L"RESULT", L"button clicked");
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// 保持役の手前に、別のテストアプリの窓が重なったら記録する。
void CheckCovered() {
    static HWND last = nullptr;
    HWND found = nullptr;
    RECT mine, other, both;
    GetWindowRect(g_main, &mine);
    int guard = 0;
    for (HWND h = GetWindow(g_main, GW_HWNDPREV); h && guard < 5000; h = GetWindow(h, GW_HWNDPREV), ++guard) {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid == GetCurrentProcessId() || !IsWindowVisible(h) || IsIconic(h)) continue;
        if (!GetWindowRect(h, &other) || !IntersectRect(&both, &mine, &other)) continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!process) continue;
        wchar_t path[1024] = L"";
        DWORD size = 1024;
        const BOOL ok = QueryFullProcessImageNameW(process, 0, path, &size);
        CloseHandle(process);
        if (ok && wcsstr(path, L"\\testapp")) {
            found = h;
            break;
        }
    }
    if (found && found != last) {
        wchar_t cls[128] = L"";
        GetClassNameW(found, cls, 128);
        Record(L"COVERED", swan::Format(L"hwnd=%p class=%s", static_cast<void*>(found), cls));
    }
    if (!found && last) Record(L"UNCOVERED", L"");
    last = found;
}

// 自動テストが操作する位置を知るための、画面座標の一覧。
void RecordLayout() {
    std::wstring s;
    const struct { const wchar_t* name; HWND h; } items[] = {
        {L"main", g_main}, {L"button", GetDlgItem(g_main, kButton)}, {L"edit", g_edit}, {L"canvas", g_canvas}};
    for (const auto& item : items) {
        RECT r;
        GetWindowRect(item.h, &r);
        s += swan::Format(L"%s=%ld,%ld,%ld,%ld ", item.name, r.left, r.top, r.right, r.bottom);
    }
    RECT bar{};
    GetMenuItemRect(g_main, GetMenu(g_main), 0, &bar);
    s += swan::Format(L"bar=%ld,%ld,%ld,%ld ", bar.left, bar.top, bar.right, bar.bottom);
    Record(L"LAYOUT", s + swan::Format(L"box=%ld,%ld", g_box.left, g_box.top));
    Record(L"EXSTYLE", swan::Format(L"%lX", GetWindowLongW(g_main, GWL_EXSTYLE)));
    Record(L"STYLE", swan::Format(L"%lX", GetWindowLongW(g_main, GWL_STYLE)));
}

bool Register(const wchar_t* name, WNDPROC proc) {
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = proc;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(static_cast<INT_PTR>(COLOR_BTNFACE + 1));
    wc.lpszClassName = name;
    return RegisterClassExW(&wc) != 0;
}

HWND Child(const wchar_t* cls, const wchar_t* text, DWORD style, UINT id, DWORD ex = 0) {
    HWND h = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, g_main,
                             reinterpret_cast<HMENU>(static_cast<UINT_PTR>(id)), g_inst, nullptr);
    if (h) SetWindowFont(h, g_font, FALSE);
    return h;
}

int Fail(const wchar_t* what) {
    const DWORD error = GetLastError();
    Record(L"ERROR", swan::Format(L"%s: %lu", what, error));
    return 1;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    g_inst = inst;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // 自動確認用: --action 名前 --delay ms --exit-after ms --no-activate --log パス
    std::wstring logPath, action, bad;
    UINT delay = 1000, exitAfter = 0;
    bool noActivate = false, child = false, holder = false, idle = false, second = false, rawMenu = false, maximize = false, rawBuffer = false, spin = false, late = false, clip = false, outside = false, replace = false, hold = false;
    for (int i = 1; i < __argc; ++i) {
        const std::wstring a = __wargv[i];
        const bool more = i + 1 < __argc;
        if (a == L"--child") child = true;
        else if (a == L"--no-activate") noActivate = true;
        else if (a == L"--idle") idle = true;
        else if (a == L"--second-thread") second = true;
        else if (a == L"--rawmenu") rawMenu = true;
        else if (a == L"--maximize") maximize = true;
        else if (a == L"--replace") replace = true;
        else if (a == L"--capture") hold = true;  // 人がドラッグの途中のように、マウスを捕まえたままにする
        else if (a == L"--rawbuffer") rawBuffer = true;
        else if (a == L"--spin") spin = true;
        else if (a == L"--lateowner") late = true;
        else if (a == L"--clip") clip = true;
        else if (a == L"--outside") outside = true;
        else if (a == L"--dragdetect") g_dragDetect = true;
        else if (a == L"--dragdrop") g_dragDrop = SUCCEEDED(OleInitialize(nullptr));
        else if (a == L"--console" && more) g_console = __wargv[++i];
        else if (a == L"--spawn" && more) g_spawn = __wargv[++i];
        else if (a == L"--holder") holder = true;
        else if (a == L"--log" && more) logPath = __wargv[++i];
        else if (a == L"--action" && more) action = __wargv[++i];
        else if (a == L"--delay" && more) delay = wcstoul(__wargv[++i], nullptr, 10);
        else if (a == L"--exit-after" && more) exitAfter = wcstoul(__wargv[++i], nullptr, 10);
        else bad = a;
    }
    if ((swan::LogWanted() || !logPath.empty()) && !g_log.Open(kBits == 64 ? L"testapp64" : L"testapp32", logPath)) return 1;
    Record(L"START", swan::Format(L"pid=%lu tid=%lu bits=%d child=%d", GetCurrentProcessId(),
                                  GetCurrentThreadId(), kBits, child));
    if (exitAfter) g_childArgs += swan::Format(L" --exit-after %u", exitAfter);
    UINT actionId = 0;
    for (const ActionInfo& a : kActions) {
        if (action == a.name) actionId = a.id;
    }
    if (!bad.empty() || (!action.empty() && !actionId)) {
        Record(L"ERROR", swan::T(L"不明な引数: ", L"Unknown argument: ") + (bad.empty() ? action : bad));
        return 2;
    }

    NONCLIENTMETRICSW ncm{sizeof(ncm)};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);  // 取得だけ
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);

    if (!Register(L"SwanTestMain", MainProc) || !Register(L"SwanTestCanvas", CanvasProc) ||
        !Register(L"SwanTestSub", SubWindowProc) || !Register(L"SwanTestSecond", SecondProc)) {
        return Fail(L"RegisterClassEx");
    }
    HMENU bar = CreateMenu();
    HMENU menu = CreatePopupMenu();
    for (const ActionInfo& a : kActions) AppendMenuW(menu, MF_STRING, a.id, a.label);
    AppendMenuW(bar, MF_POPUP, reinterpret_cast<UINT_PTR>(menu), swan::T(L"動作(&A)", L"&Actions"));
    const std::wstring title = swan::Format(L"Swanizer testapp %dbit PID %lu%s", kBits,
                                            GetCurrentProcessId(), child ? swan::T(L"（子）", L" (child)") : L"");
    g_main = CreateWindowExW(0, L"SwanTestMain", title.c_str(), WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                             CW_USEDEFAULT, CW_USEDEFAULT, 1100, 640, nullptr, bar, inst, nullptr);
    if (!g_main) return Fail(L"CreateWindowEx");
    Child(L"BUTTON", swan::T(L"ボタン", L"Button"), BS_PUSHBUTTON | WS_TABSTOP, kButton);
    g_delay = Child(L"BUTTON", swan::T(L"動作を3秒後に実行する", L"Run actions after 3 seconds"), BS_AUTOCHECKBOX | WS_TABSTOP, kDelay);
    g_edit = Child(L"EDIT", L"", ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL, kEdit, WS_EX_CLIENTEDGE);
    g_canvas = Child(L"SwanTestCanvas", L"", 0, 0);
    g_list = Child(L"LISTBOX", L"", LBS_NOSEL | LBS_NOINTEGRALHEIGHT | WS_VSCROLL, 0, WS_EX_CLIENTEDGE);
    if (!g_delay || !g_edit || !g_canvas || !g_list) return Fail(L"CreateWindowEx child");
    RECT r;
    GetClientRect(g_main, &r);
    Layout(r.right, r.bottom);

    // INPUTSINKは付けない。前面のときだけ受け取り、他のアプリへの入力は読まない。
    const RAWINPUTDEVICE devices[] = {{1, 2, 0, g_main}, {1, 6, 0, g_main}};
    if (!RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE))) {
        return Fail(L"RegisterRawInputDevices");
    }
    UINT count = 0;
    GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST));
    Record(L"STATE", swan::Format(L"rawinput_devices=%u", count));
    Record(L"START", L"log=" + g_log.Path());

    ShowWindow(g_main, noActivate ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
    RecordLayout();
    if (clip) TryClipboard();
    if (outside) StartOutside();
    // --idleでは、アプリが入力もタイマーもなく待っている状態を作る
    if (!idle) SetTimer(g_main, kPollTimer, 50, nullptr);
    if (holder) {
        SetTimer(g_main, kHolderTimer, 50, nullptr);
        SetTimer(g_main, kCoverTimer, 10, nullptr);
    }
    if (!g_spawn.empty()) SetTimer(g_main, kSpawnTimer, std::max(delay, 1u), nullptr);
    if (!g_console.empty()) SetTimer(g_main, kConsoleTimer, std::max(delay, 1u), nullptr);
    if (maximize) SetTimer(g_main, kMaximizeTimer, std::max(delay, 1u), nullptr);
    if (replace) SetTimer(g_main, kReplaceTimer, 300, nullptr);
    if (late) SetTimer(g_main, kLateTimer, std::max(delay, 1u), nullptr);
    if (hold) SetCapture(g_canvas);
    if (rawMenu) SetTimer(g_main, kRawMenuTimer, std::max(delay, 1u), nullptr);
    if (rawBuffer) CloseHandle(CreateThread(nullptr, 0, RawBufferThread, nullptr, 0, nullptr));
    if (second) CloseHandle(CreateThread(nullptr, 0, SecondThread, nullptr, 0, nullptr));
    if (actionId) SetTimer(g_main, actionId, std::max(delay, 1u), nullptr);
    if (exitAfter) SetTimer(g_main, kExitTimer, exitAfter, nullptr);

    MSG msg;
    BOOL got = TRUE;
    // 休みなく描き直すアプリのように、待たずにPeekMessageを繰り返す
    while (spin) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return 0;
            RecordQueued(msg);
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(5);
    }
    while ((got = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        RecordQueued(msg);
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (got < 0) return Fail(L"GetMessage");
    Record(L"EXIT", L"");
    return g_log.Failed() ? 1 : 0;
}
