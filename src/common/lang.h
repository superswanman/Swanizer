// 人とAIが読むメッセージの言葉。Windowsの表示言語が日本語なら日本語、それ以外なら英語にする。
#pragma once

#include <windows.h>

namespace swan {

inline bool Japanese() {
    static const bool japanese = [] {
        // SWANIZE_LANGにjaかenを入れると、表示言語に関係なく選べる
        wchar_t lang[8] = L"";
        const DWORD n = GetEnvironmentVariableW(L"SWANIZE_LANG", lang, 8);
        if (n && n < 8) return CompareStringOrdinal(lang, -1, L"ja", -1, TRUE) == CSTR_EQUAL;
        return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_JAPANESE;
    }();
    return japanese;
}

inline const wchar_t* T(const wchar_t* japanese, const wchar_t* english) { return Japanese() ? japanese : english; }

}  // namespace swan
