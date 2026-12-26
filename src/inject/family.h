// プロセスの親子関係。PIDの再利用で無関係のプロセスを含めないよう、作られた順も確かめる。
#pragma once

#include "inject/inject.h"

namespace swan {

inline ULONGLONG CreatedAt(DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    FILETIME created{}, unused{};
    const BOOL ok = process && GetProcessTimes(process, &created, &unused, &unused, &unused);
    if (process) CloseHandle(process);
    return ok ? (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime : 0;
}

inline bool AllProcesses(std::vector<PROCESSENTRY32W>& all) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) all.push_back(e);
    CloseHandle(snap);
    return true;
}

// 対象とその子孫。
inline bool Family(DWORD root, std::vector<DWORD>& pids) {
    std::vector<PROCESSENTRY32W> all;
    if (!AllProcesses(all)) return false;
    pids = {root};
    for (size_t i = 0; i < pids.size(); ++i) {
        const ULONGLONG parent = CreatedAt(pids[i]);
        for (const PROCESSENTRY32W& p : all) {
            if (p.th32ParentProcessID != pids[i] || p.th32ProcessID == pids[i]) continue;
            const ULONGLONG child = CreatedAt(p.th32ProcessID);
            // 作られた時刻を読めないものは、除かずに残す。後の確認で注入を断ることになる。
            if (child && parent && child < parent) continue;
            pids.push_back(p.th32ProcessID);
        }
    }
    return true;
}

// 自分を起動したプログラム（AIのアプリや、その端末）のパス。
inline std::vector<std::wstring> Ancestors() {
    std::vector<std::wstring> paths;
    std::vector<PROCESSENTRY32W> all;
    AllProcesses(all);
    DWORD pid = GetCurrentProcessId();
    for (int depth = 0; depth < 32; ++depth) {
        const auto it = std::find_if(all.begin(), all.end(), [&](const PROCESSENTRY32W& p) { return p.th32ProcessID == pid; });
        if (it == all.end() || !it->th32ParentProcessID) break;
        const DWORD parent = it->th32ParentProcessID;
        const ULONGLONG born = CreatedAt(parent), own = CreatedAt(pid);
        if (!born || (own && born > own)) break;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parent);
        if (!process) break;
        paths.push_back(ProcessPath(process));
        CloseHandle(process);
        pid = parent;
    }
    return paths;
}

}  // namespace swan
