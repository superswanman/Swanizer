// 標準メニューの置き換え。本物はカーネル内で入力を待ち、常に最前面に表示されるため、
// 同じHMENUの内容を自前の窓に描き、仮想の入力で操作する。通知の順序は標準のメニューに合わせる。
// 標準との違い: メニューの外をクリックすると閉じるだけで、そのクリックは下の窓に届かない。
#include "hook/state.h"

#include <windowsx.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace hook {
namespace {

using namespace swan;

constexpr wchar_t kClass[] = L"SwanMenu";
constexpr UINT kGetMenuHandle = 0x01E1;  // MN_GETHMENU
constexpr int kBorder = 3;

struct Item {
    RECT rect{};
    UINT type = 0;
    UINT state = 0;
    UINT id = 0;
    HMENU sub = nullptr;
    HBITMAP bitmap = nullptr;
    ULONG_PTR data = 0;
    std::wstring text;
    SIZE bitmapSize{};
    bool separator() const { return (type & MFT_SEPARATOR) != 0; }
    bool enabled() const { return !separator() && !(state & MFS_DISABLED); }
    bool ownerDraw() const { return (type & MFT_OWNERDRAW) != 0; }
};

struct Popup {
    HWND window = nullptr;
    HMENU menu = nullptr;
    std::vector<Item> items;
    int selected = -1;
};

struct Session {
    HWND owner = nullptr;
    UINT flags = 0;
    HMENU bar = nullptr;  // メニューバーから始めた場合だけ
    int barSelected = -1;
    bool system = false;
    std::vector<std::unique_ptr<Popup>> popups;
    bool done = false;
    HMENU chosenMenu = nullptr;
    int chosen = -1;
    UINT chosenId = 0;
    HFONT font = nullptr;
    HFONT bold = nullptr;
    Session* outer = nullptr;
};

thread_local Session* t_menu = nullptr;

LRESULT Notify(Session& s, UINT m, WPARAM w, LPARAM l) {
    if ((s.flags & TPM_NONOTIFY) || !IsWindow(s.owner)) return 0;
    return SendMessageW(s.owner, m, w, l);
}

// ---- 内容と描画 ----

void ReadItems(Popup& p) {
    p.items.clear();
    const int n = GetMenuItemCount(p.menu);
    for (int i = 0; i < n; ++i) {
        Item item;
        MENUITEMINFOW info{sizeof(info)};
        info.fMask = MIIM_FTYPE | MIIM_STATE | MIIM_ID | MIIM_SUBMENU | MIIM_BITMAP | MIIM_DATA | MIIM_STRING;
        if (!GetMenuItemInfoW(p.menu, i, TRUE, &info)) continue;
        item.type = info.fType;
        item.state = info.fState;
        item.id = info.wID;
        item.sub = info.hSubMenu;
        item.bitmap = info.hbmpItem;
        item.data = info.dwItemData;
        if (info.cch) {
            item.text.resize(info.cch + 1);
            info.fMask = MIIM_STRING;
            info.dwTypeData = item.text.data();
            info.cch = static_cast<UINT>(item.text.size());
            GetMenuItemInfoW(p.menu, i, TRUE, &info);
            item.text.resize(info.cch);
        }
        p.items.push_back(std::move(item));
    }
}

SIZE Measure(Session& s, HDC dc, Item& item) {
    const int line = GetSystemMetrics(SM_CYMENU);
    if (item.separator()) return {0, line / 2};
    SIZE size{};
    if (item.ownerDraw() || item.bitmap == HBMMENU_CALLBACK) {
        MEASUREITEMSTRUCT m{};
        m.CtlType = ODT_MENU;
        m.itemID = item.id;
        m.itemData = item.data;
        m.itemHeight = static_cast<UINT>(line);
        Notify(s, WM_MEASUREITEM, 0, reinterpret_cast<LPARAM>(&m));
        size = {static_cast<LONG>(m.itemWidth), static_cast<LONG>(m.itemHeight)};
        if (item.ownerDraw()) return {size.cx + line, std::max<LONG>(size.cy, 1)};
        item.bitmapSize = size;
    } else if (item.bitmap && reinterpret_cast<ULONG_PTR>(item.bitmap) > 16) {
        BITMAP b{};
        if (GetObjectW(item.bitmap, sizeof(b), &b)) item.bitmapSize = {b.bmWidth, abs(b.bmHeight)};
    }
    RECT r{};
    SelectObject(dc, (item.state & MFS_DEFAULT) ? s.bold : s.font);
    DrawTextW(dc, item.text.c_str(), -1, &r, DT_CALCRECT | DT_SINGLELINE | DT_EXPANDTABS);
    // 左に印と画像、右に下位メニューの矢印の幅を取る。Tabの後ろのショートカットは右に寄せる。
    const LONG gap = item.text.find(L'\t') != std::wstring::npos ? line : 0;
    return {r.right + std::max<LONG>(line, item.bitmapSize.cx + 6) + line + gap,
            std::max<LONG>({line, r.bottom + 4, item.bitmapSize.cy + 4})};
}

// 項目を並べ、窓の大きさを返す。画面に入らない分は次の列に送る。
SIZE Arrange(Session& s, Popup& p, int maxHeight) {
    HDC dc = GetDC(p.window);
    const HGDIOBJ old = SelectObject(dc, s.font);
    int x = kBorder, y = kBorder, width = 0, bottom = kBorder;
    size_t first = 0;
    const auto finish = [&](size_t end) {
        for (size_t i = first; i < end; ++i) p.items[i].rect.right = x + width;
        x += width;
        first = end;
    };
    for (size_t i = 0; i < p.items.size(); ++i) {
        Item& item = p.items[i];
        const SIZE size = Measure(s, dc, item);
        if (i > first && ((item.type & (MFT_MENUBREAK | MFT_MENUBARBREAK)) ||
                          y + size.cy + kBorder > maxHeight)) {
            finish(i);
            y = kBorder;
            width = 0;
        }
        item.rect = {x, y, x, y + size.cy};
        y += size.cy;
        width = std::max<int>(width, size.cx);
        bottom = std::max(bottom, y);
    }
    finish(p.items.size());
    SelectObject(dc, old);
    ReleaseDC(p.window, dc);
    return {x + kBorder, bottom + kBorder};
}

void DrawItem(Session& s, const Popup& p, size_t index, HDC dc) {
    const Item& item = p.items[index];
    const bool selected = static_cast<int>(index) == p.selected;
    const bool enabled = item.enabled();
    RECT r = item.rect;
    FillRect(dc, &r, GetSysColorBrush(selected && !item.separator() ? COLOR_HIGHLIGHT : COLOR_MENU));
    if (item.separator()) {
        r.top = (r.top + r.bottom) / 2;
        r.bottom = r.top + 1;
        FillRect(dc, &r, GetSysColorBrush(COLOR_GRAYTEXT));
        return;
    }
    DRAWITEMSTRUCT d{};
    d.CtlType = ODT_MENU;
    d.itemID = item.id;
    d.itemAction = ODA_DRAWENTIRE;
    d.itemState = (selected ? ODS_SELECTED : 0) | (enabled ? 0 : ODS_GRAYED | ODS_DISABLED) |
                  ((item.state & MFS_CHECKED) ? ODS_CHECKED : 0) |
                  ((item.state & MFS_DEFAULT) ? ODS_DEFAULT : 0);
    d.hwndItem = reinterpret_cast<HWND>(p.menu);
    d.hDC = dc;
    d.rcItem = r;
    d.itemData = item.data;
    if (item.ownerDraw()) {
        Notify(s, WM_DRAWITEM, 0, reinterpret_cast<LPARAM>(&d));
        return;
    }
    const int line = GetSystemMetrics(SM_CYMENU);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, GetSysColor(!enabled ? COLOR_GRAYTEXT : selected ? COLOR_HIGHLIGHTTEXT : COLOR_MENUTEXT));
    SelectObject(dc, (item.state & MFS_DEFAULT) ? s.bold : s.font);
    RECT left = r;
    left.right = left.left + std::max<LONG>(line, item.bitmapSize.cx + 6);
    if (item.bitmapSize.cx) {
        const int bx = left.left + 3, by = (r.top + r.bottom - item.bitmapSize.cy) / 2;
        if (item.bitmap == HBMMENU_CALLBACK) {
            d.rcItem = {bx, by, bx + item.bitmapSize.cx, by + item.bitmapSize.cy};
            Notify(s, WM_DRAWITEM, 0, reinterpret_cast<LPARAM>(&d));
        } else {
            HDC memory = CreateCompatibleDC(dc);
            const HGDIOBJ old = SelectObject(memory, item.bitmap);
            BITMAP b{};
            GetObjectW(item.bitmap, sizeof(b), &b);
            if (b.bmBitsPixel == 32) {
                GdiAlphaBlend(dc, bx, by, item.bitmapSize.cx, item.bitmapSize.cy, memory, 0, 0,
                              item.bitmapSize.cx, item.bitmapSize.cy, {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA});
            } else {
                BitBlt(dc, bx, by, item.bitmapSize.cx, item.bitmapSize.cy, memory, 0, 0, SRCCOPY);
            }
            SelectObject(memory, old);
            DeleteDC(memory);
        }
    } else if (item.state & MFS_CHECKED) {
        DrawTextW(dc, (item.type & MFT_RADIOCHECK) ? L"●" : L"✓", 1, &left,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    RECT text = r;
    text.left = left.right;
    text.right -= line;
    const size_t tab = item.text.find(L'\t');
    DrawTextW(dc, item.text.c_str(), static_cast<int>(std::min(tab, item.text.size())), &text,
              DT_VCENTER | DT_SINGLELINE);
    if (tab != std::wstring::npos) {
        DrawTextW(dc, item.text.c_str() + tab + 1, -1, &text, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }
    if (item.sub) {
        RECT arrow = r;
        arrow.left = arrow.right - line;
        DrawTextW(dc, L"▸", 1, &arrow, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

void Draw(HWND h, HDC dc) {
    for (Session* s = t_menu; s; s = s->outer) {
        for (const auto& p : s->popups) {
            if (p->window != h) continue;
            RECT r;
            GetClientRect(h, &r);
            FillRect(dc, &r, GetSysColorBrush(COLOR_MENU));
            FrameRect(dc, &r, GetSysColorBrush(COLOR_GRAYTEXT));
            const HGDIOBJ old = SelectObject(dc, s->font);
            for (size_t i = 0; i < p->items.size(); ++i) DrawItem(*s, *p, i, dc);
            SelectObject(dc, old);
        }
    }
}

LRESULT CALLBACK MenuProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            Draw(h, BeginPaint(h, &ps));
            EndPaint(h, &ps);
            return 0;
        }
        case WM_PRINTCLIENT: Draw(h, reinterpret_cast<HDC>(w)); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case kGetMenuHandle: return static_cast<LRESULT>(GetWindowLongPtrW(h, GWLP_USERDATA));
    }
    return DefWindowProcW(h, m, w, l);
}

// ---- 開閉と選択 ----

HINSTANCE Module() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&MenuProc), &self);
    return self;
}

void CloseLast(Session& s) {
    const std::unique_ptr<Popup> p = std::move(s.popups.back());
    s.popups.pop_back();
    DestroyWindow(p->window);
    Notify(s, WM_UNINITMENUPOPUP, reinterpret_cast<WPARAM>(p->menu), s.system ? MAKELPARAM(0, MF_SYSMENU) : 0);
}

// avoidの外（下位メニューなら横、メニューバーなら下）に開く。入らなければ反対側に出す。
bool Open(Session& s, HMENU menu, int position, POINT at, const RECT* avoid, bool beside) {
    Notify(s, WM_INITMENUPOPUP, reinterpret_cast<WPARAM>(menu), MAKELPARAM(position, s.system));
    if (!IsMenu(menu) || !Active()) return false;
    auto p = std::make_unique<Popup>();
    p->menu = menu;
    ReadItems(*p);
    p->window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, L"", WS_POPUP, 0, 0, 1, 1,
                                s.owner, nullptr, Module(), nullptr);
    if (!p->window) return false;
    SetWindowLongPtrW(p->window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(menu));
    MONITORINFO monitor{sizeof(monitor)};
    GetMonitorInfoW(MonitorFromPoint(at, MONITOR_DEFAULTTONEAREST), &monitor);
    const RECT& work = monitor.rcWork;
    const SIZE size = Arrange(s, *p, work.bottom - work.top);
    if (!avoid) {
        if (s.flags & TPM_RIGHTALIGN) at.x -= size.cx;
        if (s.flags & TPM_CENTERALIGN) at.x -= size.cx / 2;
        if (s.flags & TPM_BOTTOMALIGN) at.y -= size.cy;
        if (s.flags & TPM_VCENTERALIGN) at.y -= size.cy / 2;
    }
    if (avoid && beside && at.x + size.cx > work.right) at.x = avoid->left - size.cx;
    if (avoid && !beside && at.y + size.cy > work.bottom && avoid->top - size.cy >= work.top) {
        at.y = avoid->top - size.cy;
    }
    at.x = std::max(work.left, std::min(at.x, work.right - size.cx));
    at.y = std::max(work.top, std::min(at.y, work.bottom - size.cy));
    const HWND window = p->window;
    s.popups.push_back(std::move(p));
    SetWindowPos(window, nullptr, at.x, at.y, size.cx, size.cy, SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(window, SW_SHOWNOACTIVATE);  // 差し替えた側を通り、作業中の窓の後ろに出る
    return true;
}

void SendSelect(Session& s, HMENU menu, int index, const Item& item, bool mouse) {
    UINT flags = (item.state & (MF_GRAYED | MF_DISABLED | MF_CHECKED)) | MF_HILITE;
    if (item.type & MFT_OWNERDRAW) flags |= MF_OWNERDRAW;
    if (item.sub) flags |= MF_POPUP;
    if (mouse) flags |= MF_MOUSESELECT;
    if (s.system) flags |= MF_SYSMENU;
    Notify(s, WM_MENUSELECT, MAKEWPARAM(item.sub ? index : static_cast<int>(item.id), flags),
           reinterpret_cast<LPARAM>(menu));
}

void OpenSub(Session& s, size_t level, bool selectFirst);

void Select(Session& s, size_t level, int index, bool mouse) {
    while (s.popups.size() > level + 1) CloseLast(s);
    Popup& p = *s.popups[level];
    if (p.selected != index) {
        p.selected = index;
        InvalidateRect(p.window, nullptr, FALSE);
        if (index >= 0) SendSelect(s, p.menu, index, p.items[static_cast<size_t>(index)], mouse);
    }
}

int Step(const Popup& p, int from, int step) {
    const int n = static_cast<int>(p.items.size());
    for (int k = 0, i = from; k < n; ++k) {
        i = (i + step + n) % n;
        if (!p.items[static_cast<size_t>(i)].separator()) return i;
    }
    return -1;
}

void OpenSub(Session& s, size_t level, bool selectFirst) {
    if (s.popups.size() == level + 1) {
        const Popup& p = *s.popups[level];
        if (p.selected < 0) return;
        const Item& item = p.items[static_cast<size_t>(p.selected)];
        if (!item.sub || !item.enabled()) return;
        RECT r = item.rect;
        MapWindowPoints(p.window, nullptr, reinterpret_cast<POINT*>(&r), 2);
        if (!Open(s, item.sub, p.selected, {r.right, r.top - kBorder}, &r, true)) return;
    }
    if (selectFirst && s.popups.size() > level + 1) {
        Select(s, level + 1, Step(*s.popups[level + 1], -1, 1), false);
    }
}

void Choose(Session& s, HMENU menu, int index, UINT id) {
    s.chosenMenu = menu;
    s.chosen = index;
    s.chosenId = id;
    s.done = true;
}

void SelectBar(Session& s, int index, bool open, bool selectFirst, bool mouse) {
    while (!s.popups.empty()) CloseLast(s);
    if (s.barSelected != index) {
        if (s.barSelected >= 0) HiliteMenuItem(s.owner, s.bar, s.barSelected, MF_BYPOSITION | MF_UNHILITE);
        s.barSelected = index;
        HiliteMenuItem(s.owner, s.bar, index, MF_BYPOSITION | MF_HILITE);
    }
    Popup bar;
    bar.menu = s.bar;
    ReadItems(bar);
    if (index >= static_cast<int>(bar.items.size())) return;
    const Item& item = bar.items[static_cast<size_t>(index)];
    SendSelect(s, s.bar, index, item, mouse);
    if (!open || !item.enabled()) return;
    if (!item.sub) {
        Choose(s, s.bar, index, item.id);
        return;
    }
    RECT r;
    if (!GetMenuItemRect(s.owner, s.bar, index, &r)) return;
    if (Open(s, item.sub, index, {r.left, r.bottom}, &r, false) && selectFirst) {
        Select(s, 0, Step(*s.popups[0], -1, 1), false);
    }
}

int BarHit(const Session& s, POINT p) {
    const int n = s.bar ? GetMenuItemCount(s.bar) : 0;
    for (int i = 0; i < n; ++i) {
        RECT r;
        if (GetMenuItemRect(s.owner, s.bar, i, &r) && PtInRect(&r, p)) return i;
    }
    return -1;
}

// 手前の窓から調べる。窓の中ならtrue。項目の上でなければindexは-1。
bool PopupHit(const Session& s, POINT p, size_t& level, int& index) {
    for (level = s.popups.size(); level-- > 0;) {
        const Popup& popup = *s.popups[level];
        RECT r;
        if (!GetWindowRect(popup.window, &r) || !PtInRect(&r, p)) continue;
        const POINT c = {p.x - r.left, p.y - r.top};
        index = -1;
        for (size_t i = 0; i < popup.items.size(); ++i) {
            if (PtInRect(&popup.items[i].rect, c) && !popup.items[i].separator()) index = static_cast<int>(i);
        }
        return true;
    }
    return false;
}

void Execute(Session& s, size_t level, bool keyboard) {
    const Popup& p = *s.popups[level];
    if (p.selected < 0) return;
    const Item& item = p.items[static_cast<size_t>(p.selected)];
    if (!item.enabled()) return;
    if (item.sub) OpenSub(s, level, keyboard);
    else Choose(s, p.menu, p.selected, item.id);
}

// ---- 入力 ----

void OnMouse(Session& s, const MSG& m) {
    size_t level = 0;
    int index = -1;
    const bool inside = PopupHit(s, m.pt, level, index);
    const int bar = inside ? -1 : BarHit(s, m.pt);
    switch (m.message) {
        case WM_MOUSEMOVE:
            if (inside) {
                const Popup& p = *s.popups[level];
                if (index >= 0 && index == p.selected && s.popups.size() > level + 1) {
                    Select(s, level + 1, -1, true);  // 開いている下位メニューの親に戻った
                } else {
                    Select(s, level, index, true);
                    OpenSub(s, level, false);
                }
            } else if (bar >= 0 && bar != s.barSelected) {
                SelectBar(s, bar, !s.popups.empty(), false, true);
            }
            return;
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK:
            if (inside) {
                Select(s, level, index, true);
                OpenSub(s, level, false);
            } else if (bar >= 0 && (bar != s.barSelected || s.popups.empty())) {
                SelectBar(s, bar, true, false, true);
            } else {
                s.done = true;
            }
            return;
        case WM_RBUTTONUP:
            if (!(s.flags & TPM_RIGHTBUTTON)) return;
            [[fallthrough]];
        case WM_LBUTTONUP:
            if (inside && index >= 0) {
                Select(s, level, index, true);
                Execute(s, level, false);
            }
            return;
    }
}

wchar_t Mnemonic(const std::wstring& text) {
    for (size_t i = 0; i + 1 < text.size(); ++i) {
        if (text[i] != L'&') continue;
        if (text[i + 1] != L'&') return text[i + 1];
        ++i;
    }
    return 0;
}

bool SameLetter(wchar_t a, wchar_t b) {
    return a && CompareStringOrdinal(&a, 1, &b, 1, TRUE) == CSTR_EQUAL;
}

void OnChar(Session& s, wchar_t c) {
    if (c < L' ') return;
    Popup bar;
    bar.menu = s.bar;
    if (s.popups.empty()) ReadItems(bar);
    const Popup& p = s.popups.empty() ? bar : *s.popups.back();
    int found = -1;
    for (int pass = 0; pass < 2 && found < 0; ++pass) {
        for (size_t i = 0; i < p.items.size() && found < 0; ++i) {
            const std::wstring& text = p.items[i].text;
            const wchar_t key = Mnemonic(text);
            // 下線の文字を優先し、下線のない項目は先頭の文字で選ぶ
            if (pass == 0 ? SameLetter(key, c) : !key && !text.empty() && SameLetter(text[0], c)) {
                found = static_cast<int>(i);
            }
        }
    }
    bool execute = true;
    if (found < 0) {
        const LRESULT r = Notify(s, WM_MENUCHAR, MAKEWPARAM(c, s.system ? MF_SYSMENU : MF_POPUP),
                                 reinterpret_cast<LPARAM>(p.menu));
        if (HIWORD(r) == MNC_CLOSE) s.done = true;
        if (HIWORD(r) != MNC_EXECUTE && HIWORD(r) != MNC_SELECT) return;
        execute = HIWORD(r) == MNC_EXECUTE;
        found = LOWORD(r);
        if (found >= static_cast<int>(p.items.size())) return;
    }
    if (s.popups.empty()) {
        SelectBar(s, found, execute, true, false);
        return;
    }
    const size_t level = s.popups.size() - 1;
    Select(s, level, found, false);
    if (execute) Execute(s, level, true);
}

void OnKey(Session& s, const MSG& m) {
    const int bars = s.bar ? GetMenuItemCount(s.bar) : 0;
    const auto moveBar = [&](int step) {
        if (bars) SelectBar(s, (std::max(s.barSelected, 0) + step + bars) % bars, !s.popups.empty(), true, false);
    };
    const int key = static_cast<int>(m.wParam);
    if (key == VK_MENU || key == VK_F10) {
        ClearAltTap();
        s.done = true;
        return;
    }
    if (s.popups.empty()) {
        switch (key) {
            case VK_LEFT: moveBar(-1); return;
            case VK_RIGHT: moveBar(1); return;
            case VK_UP: case VK_DOWN: case VK_RETURN: SelectBar(s, s.barSelected, true, true, false); return;
            case VK_ESCAPE: s.done = true; return;
        }
    } else {
        const size_t level = s.popups.size() - 1;
        const Popup& p = *s.popups[level];
        const int n = static_cast<int>(p.items.size());
        switch (key) {
            case VK_DOWN: Select(s, level, Step(p, p.selected, 1), false); return;
            case VK_UP: Select(s, level, Step(p, std::max(p.selected, 0), -1), false); return;
            case VK_HOME: Select(s, level, Step(p, -1, 1), false); return;
            case VK_END: Select(s, level, Step(p, n, -1), false); return;
            case VK_RETURN: Execute(s, level, true); return;
            case VK_RIGHT:
                if (p.selected >= 0 && p.items[static_cast<size_t>(p.selected)].sub) OpenSub(s, level, true);
                else moveBar(1);
                return;
            case VK_LEFT:
                if (level > 0) CloseLast(s);
                else moveBar(-1);
                return;
            case VK_ESCAPE:
                CloseLast(s);
                if (s.popups.empty() && !s.bar) s.done = true;
                return;
        }
    }
    TranslateMessage(&m);  // 文字は次のWM_CHARで処理する
}

void Loop(Session& s) {
    bool idle = false;
    while (!s.done) {
        // 停止されたら、何も選ばずに閉じる
        if (!Active() || !IsWindow(s.owner)) return;
        MSG m;
        if (!NextMessage(m)) {
            if (!idle) {
                idle = true;
                const HWND top = s.popups.empty() ? nullptr : s.popups.back()->window;
                Notify(s, WM_ENTERIDLE, MSGF_MENU, reinterpret_cast<LPARAM>(top));
                continue;
            }
            WaitInput();
            continue;
        }
        if (m.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(m.wParam));
            return;
        }
        if (CallMsgFilterW(&m, MSGF_MENU)) continue;
        if (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) {
            OnMouse(s, m);
        } else if (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) {
            OnKey(s, m);
        } else if (m.message == WM_CHAR || m.message == WM_SYSCHAR) {
            OnChar(s, static_cast<wchar_t>(m.wParam));
        } else if ((m.message < WM_KEYFIRST || m.message > WM_KEYLAST) &&
                   (m.message < WM_NCMOUSEMOVE || m.message > WM_NCXBUTTONDBLCLK)) {
            DispatchMessageW(&m);
            continue;
        }
        idle = false;
    }
}

// 登録はプロセスに1回だけ。Trackの中に置くと、呼び出し元の種類ごとに登録してしまう。
bool RegisterMenuClass() {
    static const ATOM atom = [] {
        WNDCLASSW c{};
        c.lpfnWndProc = MenuProc;
        c.hInstance = Module();
        c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        c.lpszClassName = kClass;
        return RegisterClassW(&c);
    }();
    return atom != 0;
}

template <class Start>
UINT Track(Session& s, Start start) {
    if (!RegisterMenuClass()) {
        Stop(g_shared, kUnsupported, kHookMenu);
        return 0;
    }
    NONCLIENTMETRICSW metrics{sizeof(metrics)};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);  // 取得だけ
    s.font = CreateFontIndirectW(&metrics.lfMenuFont);
    metrics.lfMenuFont.lfWeight = FW_BOLD;
    s.bold = CreateFontIndirectW(&metrics.lfMenuFont);
    s.outer = t_menu;
    t_menu = &s;

    const bool popup = !s.bar && !s.system;
    Notify(s, WM_ENTERMENULOOP, popup, 0);
    SetCapture(s.owner);  // メニューの外の入力も、このスレッドに届くようにする
    start();
    Loop(s);
    while (!s.popups.empty()) CloseLast(s);
    if (s.barSelected >= 0 && IsWindow(s.owner)) {
        HiliteMenuItem(s.owner, s.bar, s.barSelected, MF_BYPOSITION | MF_UNHILITE);
    }
    if (GetCapture() == s.owner) ReleaseCapture();
    Notify(s, WM_MENUSELECT, MAKEWPARAM(0, 0xFFFF), 0);
    Notify(s, WM_EXITMENULOOP, popup, 0);
    t_menu = s.outer;
    DeleteObject(s.font);
    DeleteObject(s.bold);

    if (s.chosen < 0 || (s.flags & (TPM_RETURNCMD | TPM_NONOTIFY)) || !IsWindow(s.owner)) return s.chosenId;
    MENUINFO info{sizeof(info)};
    info.fMask = MIM_STYLE;
    if (s.system) {
        PostMessageW(s.owner, WM_SYSCOMMAND, s.chosenId, GetMessagePos());
    } else if (GetMenuInfo(s.chosenMenu, &info) && (info.dwStyle & MNS_NOTIFYBYPOS)) {
        PostMessageW(s.owner, WM_MENUCOMMAND, static_cast<WPARAM>(s.chosen),
                     reinterpret_cast<LPARAM>(s.chosenMenu));
    } else {
        PostMessageW(s.owner, WM_COMMAND, s.chosenId, 0);
    }
    return s.chosenId;
}

}  // namespace

void EndVirtualMenu() {
    if (t_menu) t_menu->done = true;
}

BOOL PopupMenu(HMENU menu, UINT flags, POINT at, HWND owner, const RECT* avoid) {
    if (!IsMenu(menu)) {
        SetLastError(ERROR_INVALID_MENU_HANDLE);
        return FALSE;
    }
    if (!OwnedBy(owner, GetCurrentThreadId())) {
        SetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return FALSE;
    }
    if (t_menu && !(flags & TPM_RECURSE)) {
        SetLastError(ERROR_POPUP_ALREADY_ACTIVE);
        return FALSE;
    }
    Session s;
    s.owner = owner;
    s.flags = flags;
    const UINT id = Track(s, [&] {
        Notify(s, WM_INITMENU, reinterpret_cast<WPARAM>(menu), 0);
        RECT area{};
        if (avoid) {
            area = *avoid;
            if (!PtInRect(&area, at)) avoid = nullptr;
        }
        if (avoid) at = (flags & TPM_VERTICAL) ? POINT{at.x, area.bottom} : POINT{area.right, at.y};
        if (!Open(s, menu, 0, at, avoid ? &area : nullptr, !(flags & TPM_VERTICAL))) s.done = true;
    });
    return (flags & TPM_RETURNCMD) ? static_cast<BOOL>(id) : TRUE;
}

void SystemMenu(HWND h, const POINT* at) {
    const HMENU menu = GetSystemMenu(h, FALSE);
    if (!menu || t_menu) return;
    const bool zoomed = IsZoomed(h) != FALSE, iconic = IsIconic(h) != FALSE;
    const LONG style = GetWindowLongW(h, GWL_STYLE);
    const auto enable = [&](UINT id, bool on) { EnableMenuItem(menu, id, on ? MF_ENABLED : MF_GRAYED); };
    enable(SC_RESTORE, zoomed || iconic);
    enable(SC_MOVE, !zoomed);
    enable(SC_SIZE, !zoomed && !iconic && (style & WS_THICKFRAME));
    enable(SC_MINIMIZE, !iconic && (style & WS_MINIMIZEBOX));
    enable(SC_MAXIMIZE, !zoomed && (style & WS_MAXIMIZEBOX));
    Session s;
    s.owner = h;
    s.system = true;
    Track(s, [&] {
        Notify(s, WM_INITMENU, reinterpret_cast<WPARAM>(menu), 0);
        POINT p{};
        if (at) {
            p = *at;
        } else {
            ClientToScreen(h, &p);
            if (GetMenu(h)) p.y -= GetSystemMetrics(SM_CYMENU);
        }
        if (!Open(s, menu, 0, p, nullptr, false)) s.done = true;
    });
}

bool BarMenu(HWND h, const POINT* at, wchar_t letter) {
    const HMENU menu = (GetWindowLongW(h, GWL_STYLE) & WS_CHILD) ? nullptr : GetMenu(h);
    if (!menu || t_menu || GetMenuItemCount(menu) <= 0) return false;
    Session s;
    s.owner = h;
    s.bar = menu;
    Track(s, [&] {
        Notify(s, WM_INITMENU, reinterpret_cast<WPARAM>(menu), 0);
        if (at) {
            const int index = BarHit(s, *at);
            if (index >= 0) SelectBar(s, index, true, false, true);
            else s.done = true;
        } else if (letter) {
            OnChar(s, letter);
            if (s.barSelected < 0) s.done = true;
        } else {
            SelectBar(s, 0, false, false, false);
        }
    });
    return true;
}

}  // namespace hook
