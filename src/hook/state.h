// フォーカスの仮想化（main.cpp）と入力の仮想化（input.cpp）が共有する宣言。
#pragma once

#include "common/protocol.h"

namespace hook {

extern swan::Shared* g_shared;

bool Active();
bool OwnedBy(HWND h, DWORD tid);
HWND ActiveOf(DWORD tid);
HWND FocusOf(DWORD tid);
HWND VirtualForeground();
void ActivateLocal(HWND h);
void RaiseAmongTargets(HWND h);  // 対象の窓の中でだけ、いちばん手前にする
// 途中からの引き渡し。どちらも、対象のスレッドが次のメッセージを取りに来たときに呼ぶ。
void RetryLocal();  // アクティブな窓が消えたときに移せる窓がなかったなら、選び直す
bool LocalStale();  // 仮想の前面が、別のスレッドとの間で移っていて、このスレッドに伝わっていないか
void JoinLocal();   // 移っていれば、アクティブになった、またはなくなった通知を届ける
void MarkWindows();    // このスレッドの見えている窓を、前面の候補から外す
void UnmarkWindows();  // 印を外し、元の拡張スタイルに戻す
void LeaveLocal();  // 仮想のアクティブとフォーカスを、本物の状態に合わせ直す
bool RealForegroundIsOurs();

bool Hook(const wchar_t* module, const char* name, void* detour, void** original);

// input.cpp
HANDLE OpenInput(DWORD controllerPid);
void UseInput(HANDLE event);
bool Joined();  // このスレッドがセッションに参加し、まだ片付けていない
bool CreateInputHooks();
HWND VirtualCapture();
// DefWindowProcのうち、カーネル内で本物の入力を使う処理を置き換える。処理したらtrue。
bool InputDefault(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT& result);
#ifdef SWAN_TRACE
void TraceLine(const char* text);
void TraceFrame(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT result);
#else
#define TraceFrame(...) ((void)0)
#endif
// メニューの待機ループ用。仮想の入力と本物の通知を、GetMessageと同じ順に1つ取り出す。
bool NextMessage(MSG& m);
void WaitInput();
void ClearAltTap();  // Altでメニューを閉じたとき、離した時点で再び開かないようにする

void NotifyClipboard(HWND h);  // 専用のクリップボードが変わったことを、仮想の入力と同じ道で知らせる

// clipboard.cpp
bool CreateClipboardHooks();
void AddClipboardListener(HWND h);
void LeaveClipboard();  // セッションの終わりに、窓のスレッドで呼ぶ

// drop.cpp
bool CreateDropHooks();
void GateDropTargets();

// menu.cpp。atはクリックした位置。キーボードから開くときはnullptr。
BOOL PopupMenu(HMENU menu, UINT flags, POINT at, HWND owner, const RECT* avoid);
void SystemMenu(HWND h, const POINT* at);
bool BarMenu(HWND h, const POINT* at, wchar_t letter);
void EndVirtualMenu();

}  // namespace hook
