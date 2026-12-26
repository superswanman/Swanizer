// テストアプリと監視ツールで共用する、時刻つきのTSVログ。
// 時刻はどのプロセスでも同じ基準なので、ログ同士を突き合わせられる。
#pragma once

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <string>

namespace swan {

inline std::string ToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                      nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                        out.data(), n, nullptr, nullptr);
    return out;
}

inline std::wstring ExePath() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

inline std::wstring ParentDir(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : path.substr(0, pos);
}

// ローカル時刻。マイクロ秒まで。
inline std::wstring TimeStamp() {
    FILETIME utc, local;
    GetSystemTimePreciseAsFileTime(&utc);
    FileTimeToLocalFileTime(&utc, &local);
    SYSTEMTIME st;
    FileTimeToSystemTime(&local, &st);
    const ULONGLONG t = (static_cast<ULONGLONG>(local.dwHighDateTime) << 32) | local.dwLowDateTime;
    wchar_t buf[64];
    swprintf_s(buf, L"%04u-%02u-%02u %02u:%02u:%02u.%06u", st.wYear, st.wMonth, st.wDay,
               st.wHour, st.wMinute, st.wSecond, static_cast<unsigned>((t / 10) % 1000000));
    return buf;
}

inline std::wstring Format(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, args);
    va_end(args);
    return buf;
}

// ログのファイルは、環境変数SWANIZE_LOGが1のときだけ残す。
inline bool LogWanted() {
    wchar_t value[4] = L"";
    return GetEnvironmentVariableW(L"SWANIZE_LOG", value, 4) == 1 && value[0] == L'1';
}

class Log {
public:
    Log() = default;
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;
    ~Log() {
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }

    // pathが空なら <exeの2つ上>/logs/<name>-<日時>-<PID>.tsv に書く。
    bool Open(const wchar_t* name, std::wstring path) {
        if (path.empty()) {
            const std::wstring dir = ParentDir(ParentDir(ParentDir(ExePath()))) + L"\\logs";
            CreateDirectoryW(dir.c_str(), nullptr);
            SYSTEMTIME st;
            GetLocalTime(&st);
            path = dir + Format(L"\\%s-%04u%02u%02u-%02u%02u%02u-%lu.tsv", name, st.wYear,
                                st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                                GetCurrentProcessId());
        }
        file_ = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
        path_ = path;
        return file_ != INVALID_HANDLE_VALUE;
    }

    // 1行ずつ書き出す。異常終了しても直前までの記録が残る。Openしていなければ、行を作って返すだけ。
    std::wstring Write(const wchar_t* kind, std::wstring detail) {
        for (wchar_t& c : detail) {
            if (c == L'\t' || c == L'\r' || c == L'\n') c = L' ';
        }
        const std::wstring line = TimeStamp() + L'\t' + kind + L'\t' + detail;
        if (path_.empty()) return line;
        const std::string bytes = ToUtf8(line + L"\r\n");
        DWORD written = 0;
        if (!WriteFile(file_, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr)) {
            failed_ = true;
        }
        return line;
    }

    const std::wstring& Path() const { return path_; }
    bool Failed() const { return failed_; }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    std::wstring path_;
    bool failed_ = false;
};

}  // namespace swan
