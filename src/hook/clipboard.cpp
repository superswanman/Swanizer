// AIの操作中だけ使う、対象の中のクリップボード。人のクリップボードを読まず、書き換えもしない。
// 空から始まり、終わったら捨てる。共有するのは同じプロセスの中だけ。
// 形式の自動変換は文字だけを行う（画像は、アプリが置いた形式でだけ読める）。
#include "hook/state.h"

#include <algorithm>
#include <vector>

namespace hook {
namespace {

using namespace swan;

#define ORIG(name) decltype(&::name) o_##name = nullptr
ORIG(OpenClipboard);
ORIG(CloseClipboard);
ORIG(EmptyClipboard);
ORIG(SetClipboardData);
ORIG(GetClipboardData);
ORIG(EnumClipboardFormats);
ORIG(CountClipboardFormats);
ORIG(IsClipboardFormatAvailable);
ORIG(GetClipboardOwner);
ORIG(GetOpenClipboardWindow);
ORIG(GetClipboardSequenceNumber);
ORIG(GetPriorityClipboardFormat);
ORIG(GetUpdatedClipboardFormats);
ORIG(AddClipboardFormatListener);
ORIG(RemoveClipboardFormatListener);
#undef ORIG

struct Item {
    UINT format;
    HANDLE data;  // 0なら、必要になったときに持ち主へ頼む（遅延レンダリング）
    bool converted;  // こちらで変換して足したもの
};

struct Board {
    SRWLOCK lock = SRWLOCK_INIT;
    const Shared* session = nullptr;
    std::vector<Item> items;
    HWND owner = nullptr;
    HWND opener = nullptr;
    DWORD openTid = 0;
    UINT rendering = 0;  // 持ち主に頼んでいる形式
    bool changed = false;
    DWORD sequence = 0;
    std::vector<HWND> listeners;
} g_board;

struct Lock {
    Lock() { AcquireSRWLockExclusive(&g_board.lock); }
    ~Lock() { ReleaseSRWLockExclusive(&g_board.lock); }
};

bool IsText(UINT f) { return f == CF_UNICODETEXT || f == CF_TEXT || f == CF_OEMTEXT; }

void Free(const Item& i) {
    if (!i.data) return;
    switch (i.format) {
        case CF_BITMAP: case CF_DSPBITMAP: case CF_PALETTE: DeleteObject(i.data); return;
        case CF_ENHMETAFILE: case CF_DSPENHMETAFILE: DeleteEnhMetaFile(static_cast<HENHMETAFILE>(i.data)); return;
        default: break;
    }
    // アプリが持ち主のままの種類は解放しない
    if (i.format == CF_OWNERDISPLAY || (i.format >= CF_PRIVATEFIRST && i.format <= CF_GDIOBJLAST)) return;
    GlobalFree(i.data);
}

void Clear() {
    for (const Item& i : g_board.items) Free(i);
    g_board.items.clear();
}

bool ThreadAlive(DWORD tid) {
    HANDLE thread = OpenThread(SYNCHRONIZE, FALSE, tid);
    const bool alive = thread && WaitForSingleObject(thread, 0) == WAIT_TIMEOUT;
    if (thread) CloseHandle(thread);
    return alive;
}

// 新しいセッションでは空から始める。ロックを取ってから呼ぶ。
void Refresh() {
    if (g_board.session == g_shared) return;
    Clear();
    g_board.session = g_shared;
    g_board.owner = g_board.opener = nullptr;
    g_board.openTid = g_board.rendering = 0;
    g_board.changed = false;
    ++g_board.sequence;
}

// 開いてから閉じるまでは、途中で停止しても専用の側で続ける。残りが人のクリップボードに書かれないように。
bool Mine() { return g_board.openTid == GetCurrentThreadId(); }
bool Use() { return Active() || Mine(); }

Item* Find(UINT f) {
    for (Item& i : g_board.items) {
        if (i.format == f) return &i;
    }
    return nullptr;
}

Item* FindText() {
    for (Item& i : g_board.items) {
        if (IsText(i.format) && !i.converted) return &i;
    }
    return nullptr;
}

bool Has(UINT f) { return Find(f) || (IsText(f) && FindText()); }

// 置かれた形式に、変換で読める形式を続けたもの
std::vector<UINT> Formats() {
    std::vector<UINT> list;
    for (const Item& i : g_board.items) {
        if (!i.converted) list.push_back(i.format);
    }
    if (FindText()) {
        for (const UINT f : {CF_UNICODETEXT, CF_TEXT, CF_OEMTEXT}) {
            if (std::find(list.begin(), list.end(), f) == list.end()) list.push_back(f);
        }
    }
    return list;
}

HANDLE ConvertText(HANDLE data, UINT from, UINT to) {
    const auto page = [](UINT f) { return f == CF_OEMTEXT ? CP_OEMCP : CP_ACP; };
    const SIZE_T bytes = GlobalSize(data);
    const void* p = GlobalLock(data);
    if (!p) return nullptr;
    std::vector<wchar_t> wide;
    if (from == CF_UNICODETEXT) {
        const auto* text = static_cast<const wchar_t*>(p);
        wide.assign(text, text + wcsnlen(text, bytes / sizeof(wchar_t)));
    } else {
        const auto* text = static_cast<const char*>(p);
        const int length = static_cast<int>(strnlen(text, bytes));
        wide.resize(static_cast<size_t>(MultiByteToWideChar(page(from), 0, text, length, nullptr, 0)));
        MultiByteToWideChar(page(from), 0, text, length, wide.data(), static_cast<int>(wide.size()));
    }
    GlobalUnlock(data);
    wide.push_back(0);
    const int count = static_cast<int>(wide.size());
    const int size = to == CF_UNICODETEXT
                         ? count * static_cast<int>(sizeof(wchar_t))
                         : WideCharToMultiByte(page(to), 0, wide.data(), count, nullptr, 0, nullptr, nullptr);
    HGLOBAL out = GlobalAlloc(GMEM_MOVEABLE, static_cast<SIZE_T>(size));
    void* q = out ? GlobalLock(out) : nullptr;
    if (!q) return nullptr;
    if (to == CF_UNICODETEXT) CopyMemory(q, wide.data(), static_cast<size_t>(size));
    else WideCharToMultiByte(page(to), 0, wide.data(), count, static_cast<char*>(q), size, nullptr, nullptr);
    GlobalUnlock(out);
    return out;
}

// 遅延レンダリングの形式を、持ち主に用意させる。
HANDLE Render(UINT f) {
    HWND owner;
    {
        Lock lock;
        const Item* i = Find(f);
        if (!i) return nullptr;
        if (i->data) return i->data;
        owner = g_board.owner;
        g_board.rendering = f;
    }
    if (owner && IsWindow(owner)) SendMessageW(owner, WM_RENDERFORMAT, f, 0);
    Lock lock;
    g_board.rendering = 0;
    const Item* i = Find(f);
    return i ? i->data : nullptr;
}

BOOL WINAPI H_OpenClipboard(HWND h) {
    if (!Use()) return o_OpenClipboard(h);
    const DWORD tid = GetCurrentThreadId();
    Lock lock;
    Refresh();
    if (g_board.openTid && g_board.openTid != tid && ThreadAlive(g_board.openTid)) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    g_board.openTid = tid;
    g_board.opener = h;
    return TRUE;
}

BOOL WINAPI H_CloseClipboard() {
    if (!Mine()) {
        if (!Active()) return o_CloseClipboard();
        SetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return FALSE;
    }
    std::vector<HWND> tell;
    {
        Lock lock;
        g_board.openTid = 0;
        g_board.opener = nullptr;
        if (g_board.changed) tell = g_board.listeners;
        g_board.changed = false;
    }
    for (const HWND h : tell) NotifyClipboard(h);
    return TRUE;
}

BOOL WINAPI H_EmptyClipboard() {
    if (!Mine()) {
        if (!Active()) return o_EmptyClipboard();
        SetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return FALSE;
    }
    HWND old;
    {
        Lock lock;
        old = g_board.owner;
    }
    if (old && IsWindow(old)) SendMessageW(old, WM_DESTROYCLIPBOARD, 0, 0);
    Lock lock;
    Clear();
    g_board.owner = g_board.opener;
    g_board.changed = true;
    ++g_board.sequence;
    return TRUE;
}

HANDLE WINAPI H_SetClipboardData(UINT f, HANDLE data) {
    {
        Lock lock;
        // 開いてもいないし、頼んでもいない。人が貼り付けるために、本物のクリップボードが、
        // 操作の前にコピーされた内容を求めている場合なので、本物に渡す。
        if (Mine() || (g_board.rendering && g_board.rendering == f)) {
            if (IsText(f)) {  // 変換して足した分は古くなる
                std::erase_if(g_board.items, [](const Item& i) {
                    if (i.converted) Free(i);
                    return i.converted;
                });
            }
            if (Item* i = Find(f)) {
                if (i->data != data) Free(*i);
                i->data = data;
            } else {
                g_board.items.push_back({f, data, false});
            }
            g_board.changed = true;
            if (!g_board.rendering) ++g_board.sequence;
            return data;
        }
    }
    return o_SetClipboardData(f, data);
}

HANDLE WINAPI H_GetClipboardData(UINT f) {
    if (!Mine()) {
        if (!Active()) return o_GetClipboardData(f);
        SetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return nullptr;
    }
    UINT from = 0;
    {
        Lock lock;
        if (Find(f)) from = f;
        else if (const Item* text = IsText(f) ? FindText() : nullptr) from = text->format;
    }
    HANDLE data = from ? Render(from) : nullptr;
    if (!data || from == f) return data;
    data = ConvertText(data, from, f);
    if (!data) return nullptr;
    Lock lock;
    g_board.items.push_back({f, data, true});
    return data;
}

UINT WINAPI H_EnumClipboardFormats(UINT f) {
    if (!Mine()) {
        if (!Active()) return o_EnumClipboardFormats(f);
        SetLastError(ERROR_CLIPBOARD_NOT_OPEN);
        return 0;
    }
    Lock lock;
    const std::vector<UINT> list = Formats();
    auto it = f ? std::find(list.begin(), list.end(), f) : list.begin();
    if (f && it != list.end()) ++it;
    SetLastError(ERROR_SUCCESS);
    return it == list.end() ? 0 : *it;
}

int WINAPI H_CountClipboardFormats() {
    if (!Use()) return o_CountClipboardFormats();
    Lock lock;
    Refresh();
    return static_cast<int>(Formats().size());
}

BOOL WINAPI H_IsClipboardFormatAvailable(UINT f) {
    if (!Use()) return o_IsClipboardFormatAvailable(f);
    Lock lock;
    Refresh();
    return Has(f);
}

HWND WINAPI H_GetClipboardOwner() {
    if (!Use()) return o_GetClipboardOwner();
    Lock lock;
    Refresh();
    return g_board.owner && IsWindow(g_board.owner) ? g_board.owner : nullptr;
}

HWND WINAPI H_GetOpenClipboardWindow() {
    if (!Use()) return o_GetOpenClipboardWindow();
    Lock lock;
    Refresh();
    return g_board.opener;
}

DWORD WINAPI H_GetClipboardSequenceNumber() {
    if (!Use()) return o_GetClipboardSequenceNumber();
    Lock lock;
    Refresh();
    return 0x53570000u + g_board.sequence;  // 本物の番号と重ならず、切り替わったことがアプリに分かるように
}

int WINAPI H_GetPriorityClipboardFormat(UINT* list, int count) {
    if (!Use()) return o_GetPriorityClipboardFormat(list, count);
    Lock lock;
    Refresh();
    if (g_board.items.empty()) return 0;
    for (int i = 0; i < count; ++i) {
        if (Has(list[i])) return static_cast<int>(list[i]);
    }
    return -1;
}

BOOL WINAPI H_GetUpdatedClipboardFormats(PUINT list, UINT count, PUINT out) {
    if (!Use()) return o_GetUpdatedClipboardFormats(list, count, out);
    Lock lock;
    Refresh();
    const std::vector<UINT> formats = Formats();
    if (out) *out = static_cast<UINT>(formats.size());
    if (!out || !list || count < formats.size()) {
        SetLastError(out && list ? ERROR_INSUFFICIENT_BUFFER : ERROR_NOACCESS);
        return FALSE;
    }
    std::copy(formats.begin(), formats.end(), list);
    return TRUE;
}

BOOL WINAPI H_AddClipboardFormatListener(HWND h) {
    const BOOL ok = o_AddClipboardFormatListener(h);
    if (ok) AddClipboardListener(h);
    return ok;
}

BOOL WINAPI H_RemoveClipboardFormatListener(HWND h) {
    {
        Lock lock;
        std::erase(g_board.listeners, h);
    }
    return o_RemoveClipboardFormatListener(h);
}

}  // namespace

void AddClipboardListener(HWND h) {
    Lock lock;
    std::erase_if(g_board.listeners, [](HWND w) { return !IsWindow(w); });
    if (std::find(g_board.listeners.begin(), g_board.listeners.end(), h) == g_board.listeners.end()) {
        g_board.listeners.push_back(h);
    }
}

// 本物のクリップボードに戻った。操作中に人がコピーした分は知らせていないので、ここで一度だけ知らせる。
void LeaveClipboard() {
    std::vector<HWND> tell;
    {
        Lock lock;
        tell = g_board.listeners;
    }
    for (const HWND h : tell) {
        if (OwnedBy(h, GetCurrentThreadId())) SendMessageW(h, WM_CLIPBOARDUPDATE, 0, 0);
    }
}

bool CreateClipboardHooks() {
#define U(name) Hook(L"user32.dll", #name, reinterpret_cast<void*>(&H_##name), reinterpret_cast<void**>(&o_##name))
#define N(name) Hook(L"win32u.dll", "NtUser" #name, reinterpret_cast<void*>(&H_##name), reinterpret_cast<void**>(&o_##name))
    return U(OpenClipboard) && U(SetClipboardData) && U(GetClipboardData) && U(EnumClipboardFormats) &&
           N(CloseClipboard) && N(EmptyClipboard) && N(CountClipboardFormats) && N(IsClipboardFormatAvailable) &&
           N(GetClipboardOwner) && N(GetOpenClipboardWindow) && N(GetClipboardSequenceNumber) &&
           N(GetPriorityClipboardFormat) && N(GetUpdatedClipboardFormats) && N(AddClipboardFormatListener) &&
           N(RemoveClipboardFormatListener);
#undef U
#undef N
}

}  // namespace hook
