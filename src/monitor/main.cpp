// 前面ウィンドウの変化を時刻つきで記録する監視ツール。
// 他のプロセスには何も読み込ませない（WINEVENT_OUTOFCONTEXTと定期確認だけを使う）。
#include "common/lang.h"
#include "common/log.h"

#include <cstdlib>

namespace {

swan::Log g_log;
HWND g_last = nullptr;
bool g_titles = false;
HANDLE g_stop = nullptr;

BOOL WINAPI OnConsoleCtrl(DWORD) {
    SetEvent(g_stop);
    return TRUE;
}

std::wstring Describe(HWND hwnd) {
    if (!hwnd) return L"hwnd=0";
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    wchar_t cls[256] = L"";
    GetClassNameW(hwnd, cls, 256);
    std::wstring exe = L"?";
    if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[1024];
        DWORD size = 1024;
        if (QueryFullProcessImageNameW(process, 0, path, &size)) exe = path;
        CloseHandle(process);
    }
    std::wstring s = swan::Format(L"hwnd=%p pid=%lu tid=%lu class=%s exe=%s",
                                  static_cast<void*>(hwnd), pid, tid, cls, exe.c_str());
    if (g_titles) {
        wchar_t title[256] = L"";
        // 他プロセスのトップレベルウィンドウには、メッセージを送らず保持済みの題名を返す
        GetWindowTextW(hwnd, title, 256);
        s += std::wstring(L" title=") + title;
    }
    return s;
}

void Emit(const wchar_t* kind, const std::wstring& detail) {
    const std::string line = swan::ToUtf8(g_log.Write(kind, detail) + L"\n");
    fwrite(line.data(), 1, line.size(), stdout);
    fflush(stdout);
}

// 人がどこを触ったときに前面が動いたかを調べるための記録。前面の行と混ざらないよう、別の行にする。
void EmitCursor() {
    POINT p{};
    if (!GetCursorPos(&p)) return;
    const HWND over = WindowFromPoint(p);
    wchar_t cls[256] = L"";
    if (over) GetClassNameW(over, cls, 256);
    Emit(L"CURSOR", swan::Format(L"at=%ld,%ld over=%s down=%d", p.x, p.y, cls,
                                 GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0));
}

void CALLBACK OnForeground(HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD, DWORD time) {
    // 前面化がOSに拒まれた場合にも通知が届くことがある。通知だけでは前面が変わったと
    // 判断できないため、受け取った時点の実際の前面と、発生からの遅れも残す。
    const HWND actual = GetForegroundWindow();
    Emit(actual == hwnd ? L"EVENT" : L"EVENT_MISMATCH",
         Describe(hwnd) + swan::Format(L" actual=%p delay_ms=%lu", static_cast<void*>(actual),
                                       GetTickCount() - time));
    EmitCursor();
}

void Poll() {
    const HWND now = GetForegroundWindow();
    if (now == g_last) return;
    g_last = now;
    // 人の操作で移ったのかを見分けるため、最後の入力からの時間を残す（入力の内容は読まない）
    LASTINPUTINFO input{};
    input.cbSize = sizeof(input);
    GetLastInputInfo(&input);
    Emit(L"POLL", Describe(now) + swan::Format(L" idle_ms=%lu", GetTickCount() - input.dwTime));
    EmitCursor();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::wstring path;
    unsigned long seconds = 0;
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--titles") {
            g_titles = true;
        } else if (arg == L"--seconds" && i + 1 < argc) {
            seconds = wcstoul(argv[++i], nullptr, 10);
        } else if (arg == L"--log" && i + 1 < argc) {
            path = argv[++i];
        } else {
            puts(swan::ToUtf8(swan::T(L"使い方: monitor [--seconds 秒] [--titles] [--log パス]\n"
                L"  --titles  ウィンドウの題名も記録する（個人情報を含むことがある）\n"
                L"  Ctrl+Cで終了", L"Usage: monitor [--seconds n] [--titles] [--log path]\n  --titles  Also record window titles (may include personal information)\n  Press Ctrl+C to quit")).c_str());
            return 2;
        }
    }
    if (!g_log.Open(L"monitor", path)) {
        fprintf(stderr, "log open failed: %lu\n", GetLastError());
        return 1;
    }
    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stop) {
        fprintf(stderr, "CreateEvent failed: %lu\n", GetLastError());
        return 1;
    }
    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);

    const HWINEVENTHOOK hook =
        SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, OnForeground,
                        0, 0, WINEVENT_OUTOFCONTEXT);
    if (!hook) {
        fprintf(stderr, "SetWinEventHook failed\n");
        return 1;
    }

    Emit(L"START", swan::Format(L"pid=%lu seconds=%lu", GetCurrentProcessId(), seconds));
    const ULONGLONG begin = GetTickCount64();
    for (;;) {
        Poll();
        if (seconds && GetTickCount64() - begin >= seconds * 1000ULL) break;
        const DWORD wait = MsgWaitForMultipleObjects(1, &g_stop, FALSE, 10, QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0) break;
        if (wait == WAIT_FAILED) {
            Emit(L"ERROR", swan::Format(L"wait failed: %lu", GetLastError()));
            break;
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    }
    UnhookWinEvent(hook);
    Emit(L"STOP", L"");
    return g_log.Failed() ? 1 : 0;
}
