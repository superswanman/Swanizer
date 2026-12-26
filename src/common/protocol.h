// 制御側とDLLが共有する定義。32bitと64bitで同じ配置になるよう、固定幅の型だけを使う。
#pragma once

#include "common/lang.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>

namespace swan {

constexpr uint32_t kMagic = 0x4E415753;  // "SWAN"
constexpr uint32_t kVersion = 6;
constexpr DWORD kHeartbeatTimeoutMs = 3000;
constexpr int kMaxProcesses = 64;
constexpr int kEventCapacity = 256;

enum Mode : LONG { kPassthrough = 0, kActive = 1, kStopped = 2, kEnded = 3 };  // kEndedは対象がすべて終了した状態

enum StopReason : LONG {
    kNone = 0,
    kUserStop,         // swanize stop、Ctrl+C
    kForegroundMoved,  // 本物の前面が対象に移った
    kUnsupported,      // 対応していない経路が使われた
    kInjectFailed,     // 対象や子プロセスに適用できなかった
    kControllerLost,   // 制御側が落ちた、または固まった
    kOwnerGone,        // 制御側を始めたプログラム（MCPサーバー）が終わった
};

enum HookId : int {
    kHookSetForegroundWindow = 0,
    kHookSwitchToThisWindow,
    kHookSetActiveWindow,
    kHookSetFocus,
    kHookShowWindow,
    kHookShowWindowAsync,
    kHookSetWindowPos,
    kHookDeferWindowPos,
    kHookSetWindowPlacement,
    kHookCreateWindow,
    kHookCreateProcess,
    // ここから下は、対応していない経路として止めるときの番号
    kHookMenu,
    kHookScrollBar,
    kHookMoveSize,
    kHookDragDetect,
    kHookSendInput,
    kHookRawInputBuffer,
    kHookCrossThread,
    kHookRealLoop,
    kHookConsole,
    kHookDoDragDrop,
    kHookDropTarget,
    kHookCount
};

inline const wchar_t* HookName(int id) {
    const wchar_t* const names[kHookCount] = {
    L"SetForegroundWindow", L"SwitchToThisWindow", L"SetActiveWindow", L"SetFocus",
    L"ShowWindow", L"ShowWindowAsync", L"SetWindowPos", L"DeferWindowPos",
    L"SetWindowPlacement", L"CreateWindowEx", L"CreateProcess",
    T(L"標準メニュー", L"standard menu"), T(L"スクロールバー", L"scroll bar"), T(L"移動とサイズ変更のコマンド", L"move or resize command"), L"DragDetect", L"SendInput",
    L"GetRawInputBuffer", T(L"別スレッドへの入力", L"input to another thread"),
    T(L"本物のメニューか窓の移動が始まった（フックの漏れ）", L"a real menu or window move started (missed by the hooks)"), L"AllocConsole",
    T(L"DoDragDrop（ファイルなどのドラッグ&ドロップ）", L"DoDragDrop (drag and drop of files etc.)"), T(L"ドロップの受け口の登録", L"drop target registration")};
    return names[id];
}

enum EventType : uint32_t {
    kEventMove = 1,
    kEventButtonDown,  // dataは仮想キーコード
    kEventButtonUp,
    kEventWheel,       // dataは回転量
    kEventKeyDown,
    kEventKeyUp,
    kEventChar,        // dataはUTF-16の1単位
};
constexpr uint32_t kKeyExtended = 1;

struct InputEvent {
    uint32_t type;
    int32_t x;  // その時点の仮想カーソル（画面座標）
    int32_t y;
    int32_t dx;  // RawInputの移動量
    int32_t dy;
    uint32_t data;
    uint32_t flags;
    uint32_t time;
};

struct Shared {
    uint32_t magic;
    uint32_t version;
    uint32_t controllerPid;
    volatile LONG mode;
    volatile LONG reason;
    volatile LONG detail;      // 理由の補足（フック番号やPID）
    volatile LONG heartbeat;   // AwakeMs
    volatile LONG foreground;  // 仮想の前面ウィンドウ
    volatile LONG pidCount;
    volatile LONG pids[kMaxProcesses];
    volatile LONG counts[kHookCount];  // 前面化につながる動作を抑えた回数

    // 仮想の入力。書き込むのはsendだけ、取り出すのは入力先のスレッドだけ。
    volatile LONG head;
    volatile LONG tail;
    volatile LONG settled;  // 対象が処理し終えた位置。次を取りに来た時点で進む
    volatile LONG cursor;  // 上位16bitがy、下位16bitがx
    volatile LONG clipOn;
    volatile LONG clip[4];
    volatile LONG capture;
    volatile LONG delivered;  // 渡したメッセージの数
    volatile LONG dropped;    // 行き先がなかった入力の数
    volatile LONG blocked;    // 捨てた本物の入力の数
    volatile InputEvent events[kEventCapacity];
    volatile uint8_t asyncKeys[256];     // GetAsyncKeyState。送った時点で変わる
    volatile uint8_t asyncPressed[256];  // 前回の確認より後に押されたか
    volatile uint8_t syncKeys[256];      // GetKeyState。受け取った時点で変わる
};
static_assert(sizeof(InputEvent) == 32);
static_assert(sizeof(Shared) ==
              4 * (9 + kMaxProcesses + kHookCount + 13) + 32 * kEventCapacity + 3 * 256);

// 起動してからのミリ秒。スリープしていた時間は数えないので、復帰した直後に制御側が落ちたと誤らない。
inline DWORD AwakeMs() {
    ULONGLONG t = 0;
    QueryUnbiasedInterruptTime(&t);
    return static_cast<DWORD>(t / 10000);
}
inline void Beat(Shared* s) { InterlockedExchange(&s->heartbeat, static_cast<LONG>(AwakeMs())); }
inline bool Beating(const Shared* s) {
    const LONG last = s->heartbeat;  // 先に読む。後から読むと、時計より新しい値になることがある
    return AwakeMs() - static_cast<DWORD>(last) < kHeartbeatTimeoutMs;
}

inline LONG PackPoint(POINT p) {
    return MAKELONG(static_cast<SHORT>(p.x), static_cast<SHORT>(p.y));
}
inline POINT UnpackPoint(LONG v) {
    return {static_cast<SHORT>(LOWORD(v)), static_cast<SHORT>(HIWORD(v))};
}

// 仮想カーソルが動ける範囲。ClipCursorの指定がなければ画面全体。
inline RECT CursorBounds(const Shared* s) {
    if (s->clipOn) return {s->clip[0], s->clip[1], s->clip[2], s->clip[3]};
    const int x = GetSystemMetrics(SM_XVIRTUALSCREEN), y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    return {x, y, x + GetSystemMetrics(SM_CXVIRTUALSCREEN), y + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
}
inline POINT ClampCursor(const Shared* s, POINT p) {
    const RECT r = CursorBounds(s);
    if (p.x >= r.right) p.x = r.right - 1;
    if (p.y >= r.bottom) p.y = r.bottom - 1;
    if (p.x < r.left) p.x = r.left;
    if (p.y < r.top) p.y = r.top;
    return p;
}

// 最初に起きた理由だけを残す。一度止まったら、同じセッションでは再開しない。
inline bool Stop(Shared* s, StopReason reason, LONG detail) {
    if (InterlockedCompareExchange(&s->mode, kStopped, kActive) != kActive) return false;
    InterlockedExchange(&s->detail, detail);
    InterlockedExchange(&s->reason, reason);
    return true;
}

inline bool Contains(const Shared* s, DWORD pid) {
    const LONG n = s->pidCount;
    for (LONG i = 0; i < n && i < kMaxProcesses; ++i) {
        if (static_cast<DWORD>(s->pids[i]) == pid) return true;
    }
    return false;
}

struct Name {
    wchar_t text[64];
};
inline Name SessionName(DWORD controllerPid) {
    Name n;
    swprintf_s(n.text, L"Local\\Swanizer.session.%lu", controllerPid);
    return n;
}
inline Name PipeName(DWORD controllerPid) {
    Name n;
    swprintf_s(n.text, L"\\\\.\\pipe\\Swanizer.%lu", controllerPid);
    return n;
}
inline Name InputEventName(DWORD controllerPid) {
    Name n;
    swprintf_s(n.text, L"Local\\Swanizer.input.%lu", controllerPid);
    return n;
}
// 対象の窓に付ける印。値は、Swanizerが変えた拡張スタイル（hook/main.cppのMarkFor）。
inline constexpr wchar_t kMarkProp[] = L"Swanizer.mark";
// 最大化ボタンの指定（WS_MAXIMIZEBOX）を、操作の間だけ外した窓に付ける印。
inline constexpr wchar_t kMaxProp[] = L"Swanizer.max";
// 対象が自分で最小化や復元をしている間の印。値が2なら、次の1回だけ（ShowWindowAsync）。
inline constexpr wchar_t kShowProp[] = L"Swanizer.show";
inline constexpr wchar_t kSendMutexName[] = L"Local\\Swanizer.send";
inline constexpr wchar_t kCurrentName[] = L"Local\\Swanizer.current";  // 中身はswanize/session.hのCurrent

// DLLから制御側への依頼: 停止状態で作った子プロセスにDLLを入れてもらう
struct InjectRequest {
    uint32_t magic;
    uint32_t pid;
};
struct InjectReply {
    uint32_t ok;
};

}  // namespace swan
