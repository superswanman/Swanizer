// swanize shot: 動作中のセッションの対象の窓だけを、画像に保存する。
#pragma once

#include <string>
#include <vector>

// 引数は、保存先のPNGと、省略できる範囲（画面座標の x y 幅 高さ）。終了コードを返す。
// 先頭が--fitなら、AIが見る前に縮められない大きさまで、先に縮めておく。
int ShotCommand(std::vector<std::wstring> args, const std::wstring& key, std::wstring& error);
