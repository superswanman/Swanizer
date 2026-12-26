// 同じbit数のプロセスにDLLを入れる処理。swanize.exeとswaninject32.exeで共用する。
#pragma once

#include "common/lang.h"
#include "common/log.h"

#include <psapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <vector>

namespace swan {

inline std::wstring ProcessPath(HANDLE process) {
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &size)) size = 0;
    path.resize(size);
    return path;
}

inline bool SamePath(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
}

// 昇格の有無が分からない場合も、昇格しているものとして扱う。
inline bool IsElevated(HANDLE process) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return true;
    TOKEN_ELEVATION e{};
    DWORD size = 0;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &e, sizeof(e), &size);
    CloseHandle(token);
    return !ok || e.TokenIsElevated;
}

enum class Policy { kRefuse, kInject, kSkip };

inline std::wstring LowerName(const std::wstring& path) {
    std::wstring name = path.substr(path.find_last_of(L'\\') + 1);
    CharLowerBuffW(name.data(), static_cast<DWORD>(name.size()));
    return name;
}

// targets.txtに書かれていても注入しないもの。
inline bool NeverInject(const std::wstring& path) {
    wchar_t windows[MAX_PATH];
    const UINT n = GetSystemWindowsDirectoryW(windows, MAX_PATH);
    if (!n || n >= MAX_PATH) return true;
    if (path.size() > n && path[n] == L'\\' && SamePath(path.substr(0, n), windows)) return true;
    static constexpr const wchar_t* kNames[] = {
        L"explorer.exe", L"claude.exe", L"windowsterminal.exe", L"openconsole.exe", L"conhost.exe",
        L"cmd.exe", L"powershell.exe", L"pwsh.exe", L"bash.exe", L"node.exe", L"msmpeng.exe",
        L"swanize.exe", L"swaninject32.exe"};
    const std::wstring name = LowerName(path);
    return std::any_of(std::begin(kNames), std::end(kNames), [&](const wchar_t* k) { return name == k; });
}

// プロセスの起動時の引数。取れなければ空。
inline std::wstring CommandLineOf(HANDLE process) {
    using Query = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
    constexpr int kProcessCommandLineInformation = 60;
    const auto query = reinterpret_cast<Query>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess")));
    struct Text {
        USHORT length, capacity;
        wchar_t* data;
    };
    alignas(8) static thread_local BYTE buffer[70000];
    ULONG size = 0;
    if (!query || query(process, kProcessCommandLineInformation, buffer, sizeof(buffer), &size) < 0) return {};
    const auto* text = reinterpret_cast<const Text*>(buffer);
    return std::wstring(text->data, text->length / sizeof(wchar_t));
}

// 区切りの向きと大文字小文字の違いを無視して、含まれるかを調べる。
inline bool ContainsText(std::wstring text, std::wstring part) {
    for (std::wstring* s : {&text, &part}) {
        std::replace(s->begin(), s->end(), L'/', L'\\');
        CharLowerBuffW(s->data(), static_cast<DWORD>(s->size()));
    }
    return text.find(part) != std::wstring::npos;
}

struct TargetRule {
    bool inject;        // falseなら、注入せずに見張る補助プロセス
    std::wstring path;
    std::wstring part;  // 起動時の引数に必要な文字列。なければ空
};

// 人が「今回だけ」と答えた許可。書き方はtargets.txtと同じ。MCPサーバーから、起動するswanizeと
// swaninject32に環境変数で渡す。対象のアプリには渡さないよう、swanizeは読んだらg_grantsに移して消す。
inline constexpr wchar_t kAllowVariable[] = L"SWANIZE_ALLOW";
inline std::wstring g_grants;

inline std::wstring Granted() {
    std::wstring text(32768, L'\0');
    text.resize(GetEnvironmentVariableW(kAllowVariable, text.data(), static_cast<DWORD>(text.size())));
    return text.empty() ? g_grants : text;
}

inline std::wstring TargetsFile() { return ParentDir(ExePath()) + L"\\targets.txt"; }
constexpr DWORD kMaxTargetsFile = 65536;

inline void AddRules(const std::wstring& text, std::vector<TargetRule>& rules) {
    const std::wstring dir = ParentDir(ExePath());
    for (size_t from = 0; from < text.size();) {
        const size_t end = std::min(text.find(L'\n', from), text.size());
        std::wstring line = text.substr(from, end - from);
        from = end + 1;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.pop_back();
        const bool inject = line.rfind(L"inject ", 0) == 0, skip = line.rfind(L"skip ", 0) == 0;
        if (!inject && !skip) continue;
        std::wstring target = line.substr(inject ? 7 : 5), part;
        const size_t bar = target.find(L" | ");
        if (bar != std::wstring::npos) {
            part = target.substr(bar + 3);
            target.resize(bar);
        }
        if (target.find(L':') == std::wstring::npos) target = dir + L"\\" + target;
        rules.push_back({inject, target, part});
    }
}

// 注入してよいのは、自作のテストアプリと、人が許可したもの（targets.txtか、「今回だけ」の許可）だけ。
// 一覧を読めなければ、その分は許可がないものとして扱う。
inline std::vector<TargetRule> TargetRules() {
    const std::wstring dir = ParentDir(ExePath());
    std::vector<TargetRule> rules = {{true, dir + L"\\testapp64.exe", {}}, {true, dir + L"\\testapp32.exe", {}}};
    HANDLE file = CreateFileW(TargetsFile().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        std::string bytes(kMaxTargetsFile, '\0');
        DWORD size = 0;
        const BOOL ok = ReadFile(file, bytes.data(), kMaxTargetsFile, &size, nullptr);
        CloseHandle(file);
        if (ok && size && size < kMaxTargetsFile) {  // 途中までしか読めない一覧は使わない
            std::wstring text(size, L'\0');
            text.resize(static_cast<size_t>(MultiByteToWideChar(CP_UTF8, 0, bytes.data(), static_cast<int>(size), text.data(),
                                                                static_cast<int>(size))));
            AddRules(text, rules);
        }
    }
    AddRules(Granted(), rules);
    return rules;
}

// 引数の条件がある行は、commandLineがその文字列を含む場合だけ当てはまる。上から順に見る。
// 条件が合わずに断ったときは、足りなかった文字列をneedに返す。
inline Policy PolicyFor(const std::wstring& path, const std::wstring& commandLine, std::wstring* need = nullptr) {
    if (path.empty()) return Policy::kRefuse;
    for (const TargetRule& rule : TargetRules()) {
        if (!SamePath(path, rule.path)) continue;
        if (!rule.part.empty() && !ContainsText(commandLine, rule.part)) {
            if (need) *need = rule.part;
            continue;
        }
        if (!rule.inject) return Policy::kSkip;
        return NeverInject(path) ? Policy::kRefuse : Policy::kInject;
    }
    return Policy::kRefuse;
}

// 空文字列なら注入してよい。
inline std::wstring CheckTarget(HANDLE process, DWORD pid) {
    const std::wstring path = ProcessPath(process);
    if (path.empty()) return Format(T(L"実行ファイルを確認できません: %lu", L"Can't check the executable: %lu"), GetLastError());
    std::wstring need;
    if (PolicyFor(path, CommandLineOf(process), &need) != Policy::kInject) {
        return need.empty() ? T(L"許可した対象ではありません: ", L"Not an allowed target: ") + path
                            : T(L"起動時の引数に「", L"Not allowed, because its arguments don't contain \"") + need + T(L"」がないため、対象にしません: ", L"\": ") + path;
    }
    if (IsElevated(process)) return T(L"管理者権限のプロセスには注入しません", L"Processes running as administrator are not injected");
    DWORD own = 0, target = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &own) || !ProcessIdToSessionId(pid, &target) ||
        own != target) {
        return T(L"別のセッションのプロセスには注入しません", L"Processes in another session are not injected");
    }
    return {};
}

inline bool Is32Bit(HANDLE process, bool& result) {
    BOOL wow = FALSE;
    if (!IsWow64Process(process, &wow)) return false;
    result = wow != FALSE;
    return true;
}

// 別スレッドで関数を呼び、終了コードを得る。空文字列なら成功。
inline std::wstring CallRemote(HANDLE process, void* function, void* param, DWORD& code) {
    HANDLE thread = CreateRemoteThread(process, nullptr, 0,
                                       reinterpret_cast<LPTHREAD_START_ROUTINE>(function), param, 0,
                                       nullptr);
    if (!thread) return Format(L"CreateRemoteThread: %lu", GetLastError());
    const DWORD wait = WaitForSingleObject(thread, 10000);
    std::wstring error;
    if (wait != WAIT_OBJECT_0) {
        error = Format(T(L"応答がありません: wait=%lu", L"No response: wait=%lu"), wait);
    } else if (!GetExitCodeThread(thread, &code)) {
        error = Format(L"GetExitCodeThread: %lu", GetLastError());
    }
    CloseHandle(thread);
    return error;
}

// otherを渡すと、同じ名前で別の場所にあるDLLの場所を返す。
inline BYTE* FindModule(HANDLE process, const std::wstring& dll, std::wstring* other = nullptr) {
    std::vector<HMODULE> modules(1024);
    DWORD needed = 0;
    const DWORD bytes = static_cast<DWORD>(modules.size() * sizeof(HMODULE));
    if (!EnumProcessModulesEx(process, modules.data(), bytes, &needed, LIST_MODULES_DEFAULT)) {
        return nullptr;
    }
    modules.resize(std::min<size_t>(modules.size(), needed / sizeof(HMODULE)));
    for (HMODULE m : modules) {
        wchar_t path[2048];
        if (!GetModuleFileNameExW(process, m, path, 2048)) continue;
        if (SamePath(path, dll)) return reinterpret_cast<BYTE*>(m);
        if (other && LowerName(path) == LowerName(dll)) *other = path;
    }
    return nullptr;
}

// ビルドのたびに変わる値。対象に読み込み済みのDLLが、手元のファイルと同じ版かを見分ける。
struct ImageId {
    DWORD time = 0;
    DWORD size = 0;
    DWORD entry = 0;
    bool operator==(const ImageId&) const = default;
};
inline bool ReadImageId(HANDLE process, const BYTE* base, ImageId& id) {
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS nt{};
    if (!ReadProcessMemory(process, base, &dos, sizeof(dos), nullptr) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
        !ReadProcessMemory(process, base + dos.e_lfanew, &nt, sizeof(nt), nullptr) ||
        nt.Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }
    id = {nt.FileHeader.TimeDateStamp, nt.OptionalHeader.SizeOfImage, nt.OptionalHeader.AddressOfEntryPoint};
    return true;
}

// 空文字列なら成功。
inline std::wstring Inject(DWORD pid, DWORD controllerPid) {
    HANDLE process = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                                     PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE,
                                 FALSE, pid);
    if (!process) return Format(L"OpenProcess: %lu", GetLastError());
    struct Closer {
        HANDLE h;
        ~Closer() { CloseHandle(h); }
    } closer{process};

    std::wstring error = CheckTarget(process, pid);
    if (!error.empty()) return error;
    bool target32 = false, own32 = false;
    if (!Is32Bit(process, target32) || !Is32Bit(GetCurrentProcess(), own32) || target32 != own32) {
        return T(L"bit数が一致しません", L"32-bit/64-bit mismatch");
    }

    const std::wstring dll =
        ParentDir(ExePath()) + (own32 ? L"\\swanhook32.dll" : L"\\swanhook64.dll");
    // 関数の位置を調べるだけなので、DllMainは実行しない
    HMODULE local = LoadLibraryExW(dll.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!local) return Format(T(L"DLLを開けません: %lu", L"Can't open the DLL: %lu"), GetLastError());
    const auto* init = reinterpret_cast<const BYTE*>(GetProcAddress(local, "SwanInit"));
    const ptrdiff_t rva = init ? init - reinterpret_cast<const BYTE*>(local) : 0;
    ImageId expected, actual;
    const bool known = ReadImageId(GetCurrentProcess(), reinterpret_cast<const BYTE*>(local), expected);
    FreeLibrary(local);
    if (!known) return T(L"DLLの版を確認できません", L"Can't check the DLL version");
    if (!rva) return T(L"SwanInitが見つかりません", L"SwanInit not found");

    // 別の場所に置いた版のDLLが残っていると、フックが二重になる
    std::wstring other;
    if (!FindModule(process, dll, &other) && !other.empty()) {
        return T(L"対象に別の場所のDLLが残っています。対象を起動し直してください: ", L"The target still has a DLL from another location. Restart the target: ") + other;
    }

    const SIZE_T bytes = (dll.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) return Format(L"VirtualAllocEx: %lu", GetLastError());
    if (!WriteProcessMemory(process, remote, dll.c_str(), bytes, nullptr)) {
        error = Format(L"WriteProcessMemory: %lu", GetLastError());
        VirtualFreeEx(process, remote, 0, MEM_RELEASE);
        return error;
    }
    DWORD code = 0;
    error = CallRemote(process,
                       reinterpret_cast<void*>(
                           GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW")),
                       remote, code);
    // 応答がないときは、まだ読まれている可能性があるため解放しない
    if (!error.empty()) return L"LoadLibraryW: " + error;
    VirtualFreeEx(process, remote, 0, MEM_RELEASE);

    BYTE* base = FindModule(process, dll);
    if (!base) return T(L"DLLが読み込まれていません", L"The DLL is not loaded");
    // 違う版の位置を呼ぶと対象を落とすため、呼ぶ前に確かめる
    if (!ReadImageId(process, base, actual) || !(actual == expected)) {
        return T(L"対象に別の版のDLLが残っています。対象を起動し直してください", L"The target still has another version of the DLL. Restart the target");
    }
    error = CallRemote(process, base + rva,
                       reinterpret_cast<void*>(static_cast<ULONG_PTR>(controllerPid)), code);
    if (!error.empty()) return L"SwanInit: " + error;
    if (code) return Format(T(L"SwanInitが失敗しました: %lu", L"SwanInit failed: %lu"), code);
    return {};
}

}  // namespace swan
