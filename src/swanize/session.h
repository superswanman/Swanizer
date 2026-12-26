// 動作中のセッションへの接続。始めたときの合言葉を知っているものだけが、操作、撮影、返却をできる。
// 別のAIやセッションによる取り違えを防ぐためのもので、同じ利用者のプログラムが故意に読むことまでは防がない。
#pragma once

#include "common/protocol.h"

#include <string>

// 環境変数。run、attach、send、shot、releaseが使う。対象のアプリには渡さない。
inline constexpr wchar_t kKeyVariable[] = L"SWANIZE_KEY";
// 制御側は、このPIDのプロセスが終わったら操作をやめる。MCPサーバーが、自分が落ちた場合に備えて渡す。
inline constexpr wchar_t kOwnerVariable[] = L"SWANIZE_OWNER";

// 共有メモリ（kCurrentName）の中身。1つのPCで同時に動く制御側は1つだけ。
struct Current {
    DWORD pid;
    wchar_t key[33];
};

std::wstring NewKey();                      // 失敗したら空
bool ValidKey(const std::wstring& key);     // 英数字8〜32文字
std::wstring Variable(const wchar_t* name);  // 環境変数。なければ空

struct Session {
    swan::Shared* shared = nullptr;
    DWORD pid = 0;
    // 動き続けるプログラムは、使い終えたら閉じる。つかんだままだと、次のセッションの邪魔になる
    void Close() {
        if (shared) UnmapViewOfFile(shared);
        shared = nullptr;
    }
};
// keyがnullptrなら合言葉を確かめない。緊急停止だけに使う。失敗したらsharedがnullptrになり、errorに理由が入る。
Session OpenSession(const std::wstring* key, std::wstring& error);

// コマンドラインの1つの引数にする。
std::wstring Quote(const std::wstring& arg);
