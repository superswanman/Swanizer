// swanize send: 動作中のセッションへ、仮想のマウスとキーボードの入力を送る。
#pragma once

#include <string>
#include <vector>

// 終了コードを返す。errorには失敗の理由が入る。
int SendCommand(const std::vector<std::wstring>& args, const std::wstring& key, std::wstring& error);
