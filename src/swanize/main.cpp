// 制御側。テストアプリを起動するか、起動済みのものに途中からDLLを入れ、前面への漏れを見張る。
#include "common/protocol.h"
#include "inject/family.h"
#include "swanize/mcp.h"
#include "swanize/send.h"
#include "swanize/session.h"
#include "swanize/shot.h"

#include <shobjidl.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace {

using namespace swan;

Log g_log;
std::mutex g_logMutex;
Shared* g_shared = nullptr;
std::mutex g_processMutex;
std::vector<HANDLE> g_processes;  // 終了を待つ対象とその子孫
std::vector<HANDLE> g_helpers;  // 注入せずに見張る補助プロセス
std::atomic<bool> g_applying = false;  // 起動済みの対象に注入している途中
std::wstring g_newKey;  // このセッションのために作った合言葉。環境変数で渡されたときは空
HANDLE g_owner = nullptr;  // 終わったら操作をやめる相手（MCPサーバー）

void Say(const wchar_t* kind, const std::wstring& text) {
    std::lock_guard lock(g_logMutex);
    const std::string line = ToUtf8(g_log.Write(kind, text) + L"\n");
    fwrite(line.data(), 1, line.size(), stdout);
    fflush(stdout);
}

// 操作できるようになったことと、合言葉を知らせる。合言葉は、ほかの人が読むログには残さない。
void SayActive(const std::wstring& text) {
    if (!g_newKey.empty()) {
        std::lock_guard lock(g_logMutex);
        fputs(ToUtf8(TimeStamp() + L"\tKEY\t" + g_newKey + L"\n").c_str(), stdout);
    }
    Say(L"ACTIVE", text);
}

int Fail(const std::wstring& text) {
    fprintf(stderr, "swanize: %s\n", ToUtf8(text).c_str());
    return 1;
}

BOOL WINAPI OnConsoleCtrl(DWORD) {
    if (g_shared) Stop(g_shared, kUserStop, 0);
    return TRUE;
}

std::wstring Inject32(DWORD pid) {
    const std::wstring exe = ParentDir(ExePath()) + L"\\swaninject32.exe";
    std::wstring cmd = L"\"" + exe + Format(L"\" %lu %lu", pid, GetCurrentProcessId());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!g_grants.empty()) SetEnvironmentVariableW(kAllowVariable, g_grants.c_str());
    const BOOL started = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    const DWORD failure = GetLastError();
    SetEnvironmentVariableW(kAllowVariable, nullptr);
    if (!started) return Format(T(L"swaninject32.exeを起動できません: %lu", L"Can't start swaninject32.exe: %lu"), failure);
    CloseHandle(pi.hThread);
    DWORD code = 1;
    const DWORD wait = WaitForSingleObject(pi.hProcess, 22000);
    if (wait == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    if (wait != WAIT_OBJECT_0) return T(L"swaninject32.exeの応答がありません", L"No response from swaninject32.exe");
    return code == 0 ? std::wstring() : Format(T(L"swaninject32.exeの終了コード: %lu", L"swaninject32.exe exit code: %lu"), code);
}

// 対象を確認し、表示と記録をしてから注入する。空文字列なら成功。
std::wstring Apply(DWORD pid) {
    HANDLE process =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!process) return Format(L"OpenProcess: %lu", GetLastError());
    const std::wstring path = ProcessPath(process);
    const std::wstring name = path.substr(path.find_last_of(L'\\') + 1);
    std::wstring need;
    const Policy policy = PolicyFor(path, CommandLineOf(process), &need);
    // MCPサーバーが、次に始めるときに人へ確認するための記録
    if (policy == Policy::kRefuse && need.empty() && !path.empty()) Say(L"UNLISTED", path);
    if (policy == Policy::kSkip) {
        Say(L"SKIP", Format(L"name=%s pid=%lu path=%s", name.c_str(), pid, path.c_str()));
        std::lock_guard lock(g_processMutex);
        g_helpers.push_back(process);  // 閉じずに持ち、PIDが再利用されないようにする
        return {};
    }
    std::wstring error = CheckTarget(process, pid);
    bool is32 = false;
    if (error.empty() && !Is32Bit(process, is32)) error = T(L"bit数を確認できません", L"Can't tell whether it is 32-bit or 64-bit");
    if (error.empty() && g_shared->pidCount >= kMaxProcesses) error = T(L"プロセスが多すぎます", L"Too many processes");
    if (!error.empty()) {
        CloseHandle(process);
        return error;
    }
    Say(L"INJECT", Format(L"name=%s pid=%lu bits=%d path=%s", name.c_str(), pid, is32 ? 32 : 64,
                          path.c_str()));
    {
        std::lock_guard lock(g_processMutex);
        g_processes.push_back(process);
        g_shared->pids[g_shared->pidCount] = static_cast<LONG>(pid);
        InterlockedIncrement(&g_shared->pidCount);
    }
    error = is32 ? Inject32(pid) : Inject(pid, GetCurrentProcessId());
    Say(error.empty() ? L"INJECTED" : L"ERROR", Format(L"pid=%lu ", pid) + error);
    return error;
}

DWORD ParentOf(DWORD pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    DWORD parent = 0;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
        if (e.th32ProcessID == pid) {
            parent = e.th32ParentProcessID;
            break;
        }
    }
    CloseHandle(snap);
    return parent;
}

// 対象が作った子プロセスへの注入依頼を受ける。
void ServePipe(HANDLE pipe) {
    for (;;) {
        if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
            Say(L"ERROR", Format(L"ConnectNamedPipe: %lu", GetLastError()));
            Stop(g_shared, kInjectFailed, 0);
            return;
        }
        InjectRequest request{};
        InjectReply reply{};
        DWORD size = 0;
        ULONG client = 0;
        if (ReadFile(pipe, &request, sizeof(request), &size, nullptr) && size == sizeof(request) &&
            request.magic == kMagic && GetNamedPipeClientProcessId(pipe, &client)) {
            std::wstring error;
            if (g_shared->mode != kActive) error = T(L"停止中です", L"Stopped");
            else if (!Contains(g_shared, client)) error = T(L"対象外のプロセスからの依頼です", L"Request from a process that is not a target");
            else if (ParentOf(request.pid) != client) error = T(L"依頼元の子プロセスではありません", L"Not a child of the requesting process");
            else error = Apply(request.pid);
            if (!error.empty()) Say(L"REFUSED", Format(L"pid=%lu ", request.pid) + error);
            reply.ok = error.empty() ? 1 : 0;
            WriteFile(pipe, &reply, sizeof(reply), &size, nullptr);
            FlushFileBuffers(pipe);
        }
        DisconnectNamedPipe(pipe);
    }
}

bool AllExited() {
    std::lock_guard lock(g_processMutex);
    return std::all_of(g_processes.begin(), g_processes.end(),
                       [](HANDLE h) { return WaitForSingleObject(h, 0) == WAIT_OBJECT_0; });
}

bool IsHelper(DWORD pid) {
    std::lock_guard lock(g_processMutex);
    return std::any_of(g_helpers.begin(), g_helpers.end(), [&](HANDLE h) { return GetProcessId(h) == pid; });
}

const wchar_t* ReasonText(LONG reason) {
    switch (reason) {
        case kUserStop: return T(L"停止の指示", L"stop requested");
        case kForegroundMoved: return T(L"本物の前面が対象に移った（人がタスクバーなどで切り替えた、またはフックの漏れ）", L"the target became the real foreground window (the user switched to it, or the hooks missed something)");
        case kUnsupported: return T(L"対応していない経路が使われた", L"the target used something that is not supported");
        case kInjectFailed: return T(L"対象や子プロセスに適用できなかった", L"couldn't apply to the target or its child process");
        case kControllerLost: return T(L"制御側の応答がなくなった", L"the controller stopped responding");
        case kOwnerGone: return T(L"呼び出し元のプログラムが終わった", L"the calling program exited");
    }
    return T(L"不明", L"unknown");
}

// 緊急停止。途中の操作があっても、すぐに止める。人がいつでも使えるよう、合言葉は求めない。
int StopCommand() {
    std::wstring error;
    Shared* shared = OpenSession(nullptr, error).shared;
    if (!shared) return Fail(error);
    // 制御側が固まっていても効くよう、共有メモリを直接書き換える
    puts(ToUtf8(Stop(shared, kUserStop, 0) ? T(L"停止しました（フックは素通しです）", L"Stopped (the app is back to normal)")
                                           : T(L"すでに停止しているか、まだ始まっていません", L"Already stopped, or not started yet"))
             .c_str());
    return 0;
}

// 仮想のキー、ボタン、キャプチャが残っていないときだけ、人に返す。残っていれば何も変えない。
int ReleaseCommand(const std::wstring& key) {
    std::wstring error;
    Shared* shared = OpenSession(&key, error).shared;
    if (!shared) return Fail(error);
    HANDLE mutex = CreateMutexW(nullptr, FALSE, kSendMutexName);
    const DWORD got = mutex ? WaitForSingleObject(mutex, 5000) : WAIT_FAILED;
    if (got != WAIT_OBJECT_0 && got != WAIT_ABANDONED) return Fail(T(L"sendが動作中です。すぐ止めるにはswanize stop", L"A send is in progress. To stop right away, run swanize stop"));
    const ULONGLONG begin = GetTickCount64();
    std::wstring busy;
    bool released = false;
    do {
        busy.clear();
        for (int vk = 1; vk < 255 && busy.empty(); ++vk) {
            if (shared->asyncKeys[vk] || (shared->syncKeys[vk] & 0x80)) {
                busy = Format(T(L"仮想のキーかボタンが押されたままです: vk=%02X", L"A virtual key or button is still held down: vk=%02X"), vk);
            }
        }
        const HWND capture = static_cast<HWND>(LongToHandle(shared->capture));
        if (busy.empty() && shared->head != shared->tail) busy = T(L"対象が処理していない入力があります", L"The target hasn't processed all input yet");
        if (busy.empty() && capture && IsWindow(capture)) busy = T(L"対象がマウスを捕まえたままです（ドラッグやメニューの途中）", L"The target is still capturing the mouse (in the middle of a drag or a menu)");
        if (busy.empty()) {
            released = Stop(shared, kUserStop, 0);
            break;
        }
        Sleep(20);
    } while (shared->mode == kActive && GetTickCount64() - begin < 2000);
    ReleaseMutex(mutex);
    if (!busy.empty() && shared->mode == kActive) return Fail(T(L"返せません。", L"Can't hand it back. ") + busy + T(L"。すぐ止めるにはswanize stop", L". To stop right away, run swanize stop"));
    puts(ToUtf8(released ? T(L"対象を返しました（フックは素通しです）", L"Handed the target back (it is back to normal)") : T(L"すでに停止しています", L"Already stopped")).c_str());
    return 0;
}

// いま引き継いでよいか。空文字列ならよい。人の入力の内容は記録しない。
std::wstring Busy(const std::vector<DWORD>& pids) {
    const auto ours = [&](DWORD pid) { return std::find(pids.begin(), pids.end(), pid) != pids.end(); };
    DWORD pid = 0;
    const HWND fg = GetForegroundWindow();
    if (fg) GetWindowThreadProcessId(fg, &pid);
    if (pid && ours(pid)) return T(L"対象が前面にあります。別のウィンドウに切り替えてください", L"The target is in the foreground. Switch to another window");
    for (int vk = 1; vk < 255; ++vk) {
        // 日本語キーボードの半角/全角や英数などは、押したままに見えることがあるため除く
        if (vk >= VK_OEM_ATTN && vk <= VK_OEM_BACKTAB) continue;
        if (GetAsyncKeyState(vk) < 0) return T(L"キーかマウスのボタンが押されています", L"A key or mouse button is pressed");
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return T(L"スレッドを確認できません", L"Can't check the threads");
    std::wstring busy;
    THREADENTRY32 t{};
    t.dwSize = sizeof(t);
    for (BOOL ok = Thread32First(snap, &t); ok && busy.empty(); ok = Thread32Next(snap, &t)) {
        if (!ours(t.th32OwnerProcessID)) continue;
        GUITHREADINFO info{};
        info.cbSize = sizeof(info);
        if (!GetGUIThreadInfo(t.th32ThreadID, &info)) continue;  // ウィンドウを使わないスレッド
        if (info.hwndCapture) busy = T(L"対象がマウスを捕まえています（ドラッグの途中など）", L"The target is capturing the mouse (for example, in the middle of a drag)");
        if (info.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) {
            busy = T(L"対象でメニューかウィンドウの移動が続いています", L"A menu is open or a window is being moved in the target");
        }
    }
    CloseHandle(snap);
    return busy;
}

// 対象のうち、いちばん手前の操作できる窓。ここを仮想の前面にして始める。
HWND FrontWindow(const std::vector<DWORD>& pids) {
    struct Context {
        const std::vector<DWORD>& pids;
        HWND found;
    } context{pids, nullptr};
    EnumWindows(
        [](HWND h, LPARAM param) -> BOOL {
            auto& c = *reinterpret_cast<Context*>(param);
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (std::find(c.pids.begin(), c.pids.end(), pid) == c.pids.end() || !IsWindowVisible(h) ||
                !IsWindowEnabled(h) || IsIconic(h) || 
                // 前のセッションの印が外れる前なら、前面にできない窓とは見なさない
                ((GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_NOACTIVATE) && !GetPropW(h, kMarkProp))) {
                return TRUE;
            }
            c.found = h;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&context));
    return context.found;
}

// 共有メモリ、イベント、パイプを作る。0なら成功。
int Prepare(HANDLE& pipe) {
    // 対象のアプリに引き継がれないよう、読んだら消す
    std::wstring key = Variable(kKeyVariable);
    const std::wstring owner = Variable(kOwnerVariable);
    g_grants = Granted();
    SetEnvironmentVariableW(kAllowVariable, nullptr);
    SetEnvironmentVariableW(kKeyVariable, nullptr);
    SetEnvironmentVariableW(kOwnerVariable, nullptr);
    if (key.empty()) key = g_newKey = NewKey();
    if (!ValidKey(key)) return Fail(T(L"合言葉は、英数字8〜32文字にしてください", L"The key must be 8 to 32 letters or digits"));
    if (!owner.empty() && !(g_owner = OpenProcess(SYNCHRONIZE, FALSE, wcstoul(owner.c_str(), nullptr, 10)))) {
        return Fail(Format(T(L"呼び出し元を確認できません: %lu", L"Can't check the calling program: %lu"), GetLastError()));
    }
    if (LogWanted() && !g_log.Open(L"swanize", L"")) return Fail(Format(T(L"ログを作れません: %lu", L"Can't create the log: %lu"), GetLastError()));

    HANDLE current =
        CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Current), kCurrentName);
    if (!current || GetLastError() == ERROR_ALREADY_EXISTS) {
        return Fail(T(L"別のswanizeが動作中です。別のAIかセッションが使用しています", L"Another swanize is running. It is in use by another AI or session"));
    }
    const DWORD self = GetCurrentProcessId();
    HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Shared),
                                    SessionName(self).text);
    if (!map || GetLastError() == ERROR_ALREADY_EXISTS) return Fail(T(L"共有メモリを作れません", L"Can't create the shared memory"));
    auto* now = static_cast<Current*>(MapViewOfFile(current, FILE_MAP_WRITE, 0, 0, sizeof(Current)));
    auto* shared = static_cast<Shared*>(
        MapViewOfFile(map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Shared)));
    if (!now || !shared) return Fail(Format(L"MapViewOfFile: %lu", GetLastError()));
    shared->magic = kMagic;
    shared->version = kVersion;
    shared->controllerPid = self;
    Beat(shared);
    g_shared = shared;
    wcscpy_s(now->key, key.c_str());
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&now->pid), static_cast<LONG>(self));  // 合言葉を書いてから公開する
    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);

    if (!CreateEventW(nullptr, TRUE, FALSE, InputEventName(self).text)) {
        return Fail(Format(L"CreateEvent: %lu", GetLastError()));
    }
    // 仮想カーソルは画面の中央から始める。人のカーソルの位置とは関係しない。
    shared->cursor = PackPoint({GetSystemMetrics(SM_CXSCREEN) / 2, GetSystemMetrics(SM_CYSCREEN) / 2});
    pipe = CreateNamedPipeW(
        PipeName(self).text, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 64, 64,
        0, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return Fail(Format(L"CreateNamedPipe: %lu", GetLastError()));
    return 0;
}

// 対象のプロセスで窓を持つスレッド。
std::vector<DWORD> WindowThreads() {
    std::vector<DWORD> tids;
    EnumWindows(
        [](HWND h, LPARAM param) -> BOOL {
            auto& list = *reinterpret_cast<std::vector<DWORD>*>(param);
            DWORD pid = 0;
            const DWORD tid = GetWindowThreadProcessId(h, &pid);
            if (tid && Contains(g_shared, pid) && std::find(list.begin(), list.end(), tid) == list.end()) {
                list.push_back(tid);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&tids));
    return tids;
}

// 操作中の対象の窓を、タスクバーから外す。途中から適用した窓は、すでにボタンが出ているため。
// 印（kMarkProp）のある窓は、Windowsが新しくボタンを作ることもない。終わったら戻す。
// 制御側が落ちて戻せなかった場合も、人がその窓を前面にすればWindowsが作り直す見込み（未確認）。
// 呼び出し先はWindowsのシェルなので、見張りを遅らせないよう別のスレッドで行う。
std::atomic<bool> g_restoreTaskbar = false;
void KeepOffTaskbar() {
    ITaskbarList* list = nullptr;
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) ||
        FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&list)))) {
        return;
    }
    if (FAILED(list->HrInit())) return;
    std::vector<HWND> hidden;
    while (!g_restoreTaskbar) {
        std::vector<HWND> marked;
        EnumWindows(
            [](HWND h, LPARAM out) -> BOOL {
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                if (Contains(g_shared, pid) && IsWindowVisible(h) && GetPropW(h, kMarkProp)) {
                    reinterpret_cast<std::vector<HWND>*>(out)->push_back(h);
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&marked));
        for (const HWND h : marked) {
            if (std::find(hidden.begin(), hidden.end(), h) != hidden.end()) continue;
            list->DeleteTab(h);
            hidden.push_back(h);
        }
        Sleep(50);
    }
    for (const HWND h : hidden) {
        for (int i = 0; i < 50 && GetPropW(h, kMarkProp); ++i) Sleep(20);  // 印は窓のスレッドが外す
        const LONG ex = GetWindowLongW(h, GWL_EXSTYLE);
        const bool button = (ex & WS_EX_APPWINDOW) || (!(ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) && !GetWindow(h, GW_OWNER));
        if (IsWindowVisible(h) && button) list->AddTab(h);
    }
    list->Release();
    CoUninitialize();
}

[[noreturn]] void Watch() {
    std::thread taskbar(KeepOffTaskbar);
    Shared* shared = g_shared;
    std::vector<DWORD> tids;
    int round = 0;
    while (g_applying || (shared->mode == kActive && !AllExited())) {
        Beat(shared);
        if (g_owner && WaitForSingleObject(g_owner, 0) == WAIT_OBJECT_0) Stop(shared, kOwnerGone, 0);
        DWORD pid = 0;
        const HWND fg = GetForegroundWindow();
        if (fg) GetWindowThreadProcessId(fg, &pid);
        if (pid && (Contains(shared, pid) || IsHelper(pid))) Stop(shared, kForegroundMoved, static_cast<LONG>(pid));
        // 置き換えたはずの、カーネル内の待機ループが始まっていないか。漏れを見つけたら続けない。
        // 仮想の前面でない窓でも始まりうるので、対象のすべてのスレッドを見る。
        if (round++ % 5 == 0) tids = WindowThreads();
        for (const DWORD tid : tids) {
            GUITHREADINFO info{};
            info.cbSize = sizeof(info);
            if (GetGUIThreadInfo(tid, &info) &&
                (info.flags & (GUI_INMENUMODE | GUI_INMOVESIZE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE))) {
                Stop(shared, kUnsupported, kHookRealLoop);
            }
        }
        Sleep(10);
    }
    InterlockedCompareExchange(&shared->mode, kEnded, kActive);
    g_restoreTaskbar = true;
    WaitForSingleObject(taskbar.native_handle(), 3000);
    std::wstring counts;
    for (int i = 0; i < kHookCount; ++i) {
        if (shared->counts[i]) counts += Format(L" %s=%ld", HookName(i), shared->counts[i]);
    }
    Say(L"INPUT", Format(L"delivered=%ld dropped=%ld blocked_real=%ld left=%ld", shared->delivered,
                         shared->dropped, shared->blocked, shared->tail - shared->head));
    Say(L"COUNTS", counts);
    int code = 0;
    if (shared->mode == kStopped) {
        const LONG reason = shared->reason, detail = shared->detail;
        std::wstring text = Format(L"%s detail=%ld", ReasonText(reason), detail);
        if (reason == kUnsupported && detail >= 0 && detail < kHookCount) {
            text += std::wstring(L" ") + HookName(detail);
        }
        Say(L"STOPPED", text);
        code = reason == kUserStop ? 0 : 3;
    } else {
        Say(L"DONE", T(L"対象がすべて終了しました", L"All target processes exited"));
    }
    fflush(stdout);
    ExitProcess(code);  // パイプの待機スレッドごと終える
}

int RunCommand(const std::wstring& exe, const std::wstring& args) {
    if (IsElevated(GetCurrentProcess())) return Fail(T(L"管理者権限では動かしません", L"Won't run as administrator"));
    std::wstring cmd = L"\"" + exe + L"\"" + args;
    if (PolicyFor(exe, cmd) != Policy::kInject) return Fail(T(L"許可した対象ではありません: ", L"Not an allowed target: ") + exe);
    HANDLE pipe = nullptr;
    if (const int code = Prepare(pipe)) return code;
    Shared* shared = g_shared;

    // 表示される前にフックを入れるため、停止状態で作る
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr,
                        nullptr, &si, &pi)) {
        return Fail(Format(T(L"対象を起動できません: %lu", L"Can't start the target: %lu"), GetLastError()));
    }
    const std::wstring error = Apply(pi.dwProcessId);
    if (!error.empty()) {
        // まだ1命令も動いていない、自分で作ったプロセスなので終わらせる
        TerminateProcess(pi.hProcess, 1);
        return Fail(T(L"注入に失敗しました: ", L"Injection failed: ") + error);
    }
    std::thread(ServePipe, pipe).detach();
    Beat(shared);
    InterlockedExchange(&shared->mode, kActive);
    SayActive(Format(L"pid=%lu", pi.dwProcessId));
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Watch();
}

// 起動済みの対象に途中から適用する。条件が整うまで待ち、整わなければ何もせずに終わる。
int AttachCommand(DWORD root, DWORD waitMs) {
    if (IsElevated(GetCurrentProcess())) return Fail(T(L"管理者権限では動かしません", L"Won't run as administrator"));
    std::vector<DWORD> pids;
    const auto check = [&]() -> std::wstring {
        if (!Family(root, pids)) return T(L"プロセスの一覧を確認できません", L"Can't list the processes");
        for (DWORD pid : pids) {
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!process) return Format(T(L"pid=%lu を確認できません: %lu", L"Can't check pid=%lu: %lu"), pid, GetLastError());
            const bool helper = pid != root && PolicyFor(ProcessPath(process), CommandLineOf(process)) == Policy::kSkip;
            const std::wstring error = helper ? std::wstring() : CheckTarget(process, pid);
            CloseHandle(process);
            if (!error.empty()) return Format(L"pid=%lu ", pid) + error;
        }
        return {};
    };
    std::wstring error = check();
    if (!error.empty()) return Fail(error);
    HANDLE pipe = nullptr;
    if (const int code = Prepare(pipe)) return code;

    // 押されていない状態が少し続いてから始める
    const ULONGLONG begin = GetTickCount64();
    ULONGLONG quiet = 0;
    std::wstring shown;
    for (;;) {
        if (g_owner && WaitForSingleObject(g_owner, 0) == WAIT_OBJECT_0) return Fail(T(L"呼び出し元のプログラムが終わったので、始めません", L"Not starting, because the calling program exited"));
        const std::wstring busy = Busy(pids);
        const ULONGLONG now = GetTickCount64();
        if (busy.empty()) {
            if (!quiet) quiet = now;
            if (now - quiet >= 100) break;
        } else {
            quiet = 0;
            if (busy != shown) Say(L"WAIT", busy);
            shown = busy;
            if (now - begin >= waitMs) return Fail(T(L"引き継げません。", L"Can't take over. ") + busy);
        }
        Sleep(10);
    }
    if (error = check(); !error.empty()) return Fail(error);  // 待つ間に子プロセスが増えることがある
    const HWND front = FrontWindow(pids);
    if (!front) return Fail(T(L"操作できるウィンドウがありません（最小化中など）", L"There is no window to control (it may be minimized)"));
    g_shared->foreground = static_cast<LONG>(HandleToLong(front));

    // 差し替えた関数を最初の呼び出しから仮想の側で動かすため、先に有効にする。
    // 注入の間も、見張りとハートビートはWatchが続ける。
    Beat(g_shared);
    InterlockedExchange(&g_shared->mode, kActive);
    g_applying = true;
    std::thread([pids, pipe] {
        for (DWORD pid : pids) {
            const std::wstring failed = g_shared->mode == kActive ? Apply(pid) : T(L"注入の途中で停止しました", L"Stopped during injection");
            if (failed.empty()) continue;
            // 起動済みの対象は終わらせない。入れ終えた分は素通しに戻る。
            Say(L"ERROR", Format(L"pid=%lu ", pid) + failed);
            Stop(g_shared, kInjectFailed, static_cast<LONG>(pid));
            g_applying = false;
            return;
        }
        SayActive(Format(L"pid=%lu processes=%zu", pids[0], pids.size()));
        g_applying = false;
        ServePipe(pipe);
    }).detach();
    Watch();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    // 座標はすべて物理ピクセルで扱う
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const std::wstring command = argc > 1 ? argv[1] : L"";
    // 合言葉。--keyがなければ環境変数から
    std::wstring key;
    if (command == L"send" || command == L"shot" || command == L"release") {
        key = Variable(kKeyVariable);
        if (argc >= 4 && !wcscmp(argv[2], L"--key")) {
            key = argv[3];
            argv += 2;
            argc -= 2;
        }
    }
    if (command == L"mcp" && argc == 2) return McpCommand();
    if (command == L"stop" && argc == 2) return StopCommand();
    if (command == L"check" && (argc == 3 || argc == 4)) {  // 注入はせず、対象になるかだけを答える
        const Policy policy = PolicyFor(argv[2], argc == 4 ? argv[3] : L"");
        puts(policy == Policy::kInject ? "inject" : policy == Policy::kSkip ? "skip" : "refuse");
        return policy == Policy::kInject ? 0 : 1;
    }
    if (command == L"release" && argc == 2) return ReleaseCommand(key);
    if (command == L"attach" && (argc == 3 || (argc == 5 && !wcscmp(argv[3], L"--wait")))) {
        const DWORD pid = wcstoul(argv[2], nullptr, 10);
        if (!pid) return Fail(T(L"PIDを指定してください", L"Specify a PID"));
        return AttachCommand(pid, argc == 5 ? wcstoul(argv[4], nullptr, 10) : 15000);
    }
    if (command == L"send" && argc >= 3) {
        std::wstring error;
        const int code = SendCommand({argv + 2, argv + argc}, key, error);
        if (code) Fail(error);
        return code;
    }
    if (command == L"shot" && argc >= 3) {
        std::wstring error;
        const int code = ShotCommand({argv + 2, argv + argc}, key, error);
        if (code) Fail(error);
        return code;
    }
    if (command == L"run" && argc >= 3) {
        wchar_t full[32768];
        const DWORD n = GetFullPathNameW(argv[2], 32768, full, nullptr);
        if (!n || n >= 32768) return Fail(T(L"パスを解決できません", L"Can't resolve the path"));
        std::wstring args;
        for (int i = 3; i < argc; ++i) args += L" " + Quote(argv[i]);
        return RunCommand(full, args);
    }
    return Fail(T(L"使い方: swanize run <testapp> [引数...] | swanize attach <PID> [--wait ms] |\n"
                L"        swanize check <パス> | swanize stop | swanize release --key <合言葉> |\n"
                L"        swanize send --key <合言葉> <操作...> | swanize shot --key <合言葉> [--fit] <保存先.png> [x y 幅 高さ] |\n"
                L"        swanize mcp（AIのアプリが起動する、標準入出力のMCPサーバー）\n"
                L"操作: move x y / moverel dx dy / click x y / rclick x y / dblclick x y / down left / "
                L"up left / wheel n / key ctrl+a / keydown shift / keyup shift / text 文字 / wait ms", L"Usage: swanize run <app> [args...] | swanize attach <PID> [--wait ms] |\n       swanize check <path> | swanize stop | swanize release --key <key> |\n       swanize send --key <key> <actions...> | swanize shot --key <key> [--fit] <output.png> [x y width height] |\n       swanize mcp (stdio MCP server, started by the AI app)\nActions: move x y / moverel dx dy / click x y / rclick x y / dblclick x y / down left / up left / wheel n / key ctrl+a / keydown shift / keyup shift / text string / wait ms"));
}
