#include "swanize/session.h"

#include "common/log.h"

#include <bcrypt.h>

#include <algorithm>

using namespace swan;

std::wstring NewKey() {
    BYTE bytes[8];
    if (BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
    std::wstring key;
    for (const BYTE b : bytes) key += Format(L"%02x", b);
    return key;
}

bool ValidKey(const std::wstring& key) {
    return key.size() >= 8 && key.size() <= 32 && std::all_of(key.begin(), key.end(), [](wchar_t c) {
               return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z');
           });
}

std::wstring Variable(const wchar_t* name) {
    wchar_t value[256];
    const DWORD n = GetEnvironmentVariableW(name, value, 256);
    return n && n < 256 ? std::wstring(value, n) : std::wstring();
}

Session OpenSession(const std::wstring* key, std::wstring& error) {
    HANDLE current = OpenFileMappingW(FILE_MAP_READ, FALSE, kCurrentName);
    if (!current) {
        error = T(L"動作中のswanizeはありません", L"swanize is not running");
        return {};
    }
    const auto* now = static_cast<const Current*>(MapViewOfFile(current, FILE_MAP_READ, 0, 0, sizeof(Current)));
    struct Closer {
        HANDLE handle;
        const Current* view;
        ~Closer() {
            if (view) UnmapViewOfFile(view);
            CloseHandle(handle);
        }
    } closer{current, now};
    if (!now || !now->pid) {
        error = now ? T(L"swanizeが準備中です", L"swanize is starting up") : Format(T(L"セッションに接続できません: %lu", L"Can't connect to the session: %lu"), GetLastError());
        return {};
    }
    if (key && key->empty()) {
        error = T(L"合言葉がありません。始めたときに表示されたKEYを、--keyで指定してください。"
                L"自分が始めたものでなければ、別のAIかセッションが使用中です", L"No key given. Pass the KEY shown at start with --key. If you didn't start it, it is in use by another AI or session");
        return {};
    }
    if (key && *key != now->key) {
        error = T(L"合言葉が違います。別のAIかセッションが使用中です", L"Wrong key. It is in use by another AI or session");
        return {};
    }
    HANDLE map = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, SessionName(now->pid).text);
    auto* shared = map ? static_cast<Shared*>(MapViewOfFile(map, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Shared)))
                       : nullptr;
    if (!shared) error = Format(T(L"セッションに接続できません: %lu", L"Can't connect to the session: %lu"), GetLastError());
    if (map) CloseHandle(map);  // 見えている範囲は、閉じても残る
    return {shared, now->pid};
}

std::wstring Quote(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : arg) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        out += c;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}
