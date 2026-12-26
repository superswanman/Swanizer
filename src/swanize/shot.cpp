// 対象の窓だけを撮る。画面からは写さないので、ほかの窓に隠れていても撮れ、ほかのアプリは写らない。
// 前面、本物のカーソル、窓の順序には触れない。
#include "swanize/shot.h"

#include "common/log.h"
#include "common/protocol.h"
#include "swanize/session.h"

#include <objidl.h>
#include <shellscalingapi.h>
#include <dwmapi.h>

#include <algorithm>
#include <cmath>
#include <thread>

namespace Gdiplus {
using std::max;  // NOMINMAXのため、gdiplus.hが使うminとmaxを補う
using std::min;
}
#include <gdiplus.h>

namespace {

using namespace swan;

struct Window {
    HWND h;
    RECT whole;    // PrintWindowが描く範囲。見えない枠を含む
    RECT visible;  // 実際に見える範囲
};

struct Context {
    const Shared* shared;
    std::vector<Window> windows;  // 手前から
    std::wstring error;
};

std::wstring RectText(const RECT& r) {
    return Format(L"%ld %ld %ld %ld", r.left, r.top, r.right - r.left, r.bottom - r.top);
}

BOOL CALLBACK Collect(HWND h, LPARAM param) {
    auto& c = *reinterpret_cast<Context*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!Contains(c.shared, pid) || !IsWindowVisible(h) || IsIconic(h)) return TRUE;
    DWORD cloaked = 0;
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    Window w{h, {}, {}};
    // 人が仮想デスクトップを切り替えて見えなくなっただけなら、対象は描き続けているので撮る
    if ((cloaked & ~DWM_CLOAKED_SHELL) || !GetWindowRect(h, &w.whole) || IsRectEmpty(&w.whole)) return TRUE;
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &w.visible, sizeof(RECT))) ||
        !IntersectRect(&w.visible, &w.visible, &w.whole)) {
        w.visible = w.whole;
    }
    UINT dpi = 0, dpiY = 0;
    GetDpiForMonitor(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), MDT_EFFECTIVE_DPI, &dpi, &dpiY);
    if (dpi && GetDpiForWindow(h) != dpi) {
        // 描かれる大きさと画面での大きさが違い、画像の位置と操作の座標がずれる
        c.error = T(L"Windowsが拡大して表示している窓には対応していません", L"Windows that are scaled up by the OS are not supported");
        return FALSE;
    }
    if (IsHungAppWindow(h)) {
        c.error = T(L"対象が応答していません", L"The target is not responding");
        return FALSE;
    }
    c.windows.push_back(w);
    return TRUE;
}

struct Canvas {
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    DWORD* pixels = nullptr;
    int width, height;
    Canvas(int w, int h) : width(w), height(h) {
        BITMAPINFO info{};
        info.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        dc = CreateCompatibleDC(nullptr);
        bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, reinterpret_cast<void**>(&pixels), nullptr, 0);
        if (bitmap) SelectObject(dc, bitmap);
    }
    ~Canvas() {
        DeleteDC(dc);
        if (bitmap) DeleteObject(bitmap);
    }
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;
};

bool SavePng(Canvas& canvas, const std::wstring& path, std::wstring& error) {
    Gdiplus::GdiplusStartupInput input;
    ULONG_PTR token = 0;
    if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) {
        error = T(L"GDI+を使えません", L"Can't use GDI+");
        return false;
    }
    Gdiplus::Status status;
    {
        const CLSID png = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
        Gdiplus::Bitmap image(canvas.width, canvas.height, canvas.width * 4, PixelFormat32bppRGB,
                              reinterpret_cast<BYTE*>(canvas.pixels));
        status = image.Save(path.c_str(), &png, nullptr);
    }
    Gdiplus::GdiplusShutdown(token);
    if (status != Gdiplus::Ok) error = Format(T(L"画像を保存できません: GDI+ %d", L"Can't save the image: GDI+ %d"), static_cast<int>(status));
    return status == Gdiplus::Ok;
}

// AIに渡される前に縮められて、画像の中の位置がずれるのを防ぐため、先に縮めておく大きさ。
// 値と計算は、Claudeの資料「Image coordinates and resizing」の標準の制限（長辺1568、28x28の升目で1568個）。
SIZE FitSize(int width, int height) {
    const auto fits = [](int w, int h) {
        const int columns = (w + 27) / 28, rows = (h + 27) / 28;
        return columns * 28 <= 1568 && rows * 28 <= 1568 && columns * rows <= 1568;
    };
    if (fits(width, height)) return {width, height};
    const bool tall = height > width;
    const double aspect = tall ? double(height) / width : double(width) / height;
    const auto other = [&](int edge) { return std::max(static_cast<int>(std::nearbyint(edge / aspect)), 1); };
    int low = 1, high = tall ? height : width;
    while (low + 1 < high) {
        const int middle = (low + high) / 2;
        (fits(middle, other(middle)) ? low : high) = middle;
    }
    return tall ? SIZE{other(low), low} : SIZE{low, other(low)};
}

int Shoot(const Shared* shared, const std::wstring& path, const RECT* area, bool fit, std::wstring& error) {
    Context c{shared, {}, {}};
    EnumWindows(Collect, reinterpret_cast<LPARAM>(&c));
    if (!c.error.empty() || c.windows.empty()) {
        error = c.error.empty() ? T(L"撮影できる窓がありません（最小化中は撮れません）", L"There is no window to capture (minimized windows can't be captured)") : c.error;
        return 1;
    }
    RECT frame{};
    for (const Window& w : c.windows) UnionRect(&frame, &frame, &w.visible);
    if (area && !IntersectRect(&frame, &frame, area)) {
        error = T(L"指定した範囲に、対象の窓がありません", L"There is no target window in that region");
        return 1;
    }
    Canvas canvas(frame.right - frame.left, frame.bottom - frame.top);
    if (!canvas.bitmap) {
        error = T(L"画像を作れません", L"Can't create the image");
        return 1;
    }
    const RECT all = {0, 0, canvas.width, canvas.height};
    FillRect(canvas.dc, &all, static_cast<HBRUSH>(GetStockObject(GRAY_BRUSH)));  // 窓のない所

    std::vector<std::wstring> lines;
    for (auto it = c.windows.rbegin(); it != c.windows.rend(); ++it) {  // 奥から重ねる
        const RECT& v = it->visible;
        Canvas one(it->whole.right - it->whole.left, it->whole.bottom - it->whole.top);
        if (!one.bitmap || !PrintWindow(it->h, one.dc, PW_RENDERFULLCONTENT)) {
            error = Format(T(L"窓を撮れません: %lu", L"Can't capture the window: %lu"), GetLastError());
            return 1;
        }
        GdiFlush();
        const size_t count = static_cast<size_t>(one.width) * static_cast<size_t>(one.height);
        const bool blank = std::all_of(one.pixels, one.pixels + count, [](DWORD p) { return !(p & 0xFFFFFF); });
        BitBlt(canvas.dc, v.left - frame.left, v.top - frame.top, v.right - v.left, v.bottom - v.top, one.dc,
               v.left - it->whole.left, v.top - it->whole.top, SRCCOPY);
        wchar_t title[256] = L"", cls[64] = L"";
        GetWindowTextW(it->h, title, 256);
        GetClassNameW(it->h, cls, 64);
        for (wchar_t* t = title; *t; ++t) {
            if (*t < L' ') *t = L' ';  // 区切りと紛れないようにする
        }
        lines.push_back(Format(L"window\t%s\tclass=%s\ttitle=%s%s%s", RectText(v).c_str(), cls, title,
                               HandleToLong(it->h) == shared->foreground ? T(L"\t前面（対象から見て）", L"\tforeground (as the target sees it)") : L"",
                               blank ? T(L"\t注意: 真っ黒です。撮れていない可能性があります", L"\tNote: completely black. The capture may have failed") : L""));
    }
    GdiFlush();
    if (shared->mode != kActive) {
        error = T(L"撮影の間に、セッションが止まりました", L"The session stopped during the capture");
        return 1;
    }
    const SIZE size = fit ? FitSize(canvas.width, canvas.height) : SIZE{canvas.width, canvas.height};
    if (size.cx == canvas.width && size.cy == canvas.height) {
        if (!SavePng(canvas, path, error)) return 1;
    } else {
        Canvas shrunk(size.cx, size.cy);
        SetStretchBltMode(shrunk.dc, HALFTONE);
        SetBrushOrgEx(shrunk.dc, 0, 0, nullptr);
        if (!shrunk.bitmap || !StretchBlt(shrunk.dc, 0, 0, size.cx, size.cy, canvas.dc, 0, 0, canvas.width,
                                         canvas.height, SRCCOPY)) {
            error = T(L"画像を縮められません", L"Can't scale the image down");
            return 1;
        }
        GdiFlush();
        if (!SavePng(shrunk, path, error)) return 1;
    }
    // 画像の点(px, py)は、画面の(left + px, top + py)。sendにはこの座標を渡す。
    // --fitで縮めたときは、先にpxとpyをscreen / size倍する
    std::wstring text = Format(L"image\t%s\nleft_top\t%ld %ld\nsize\t%ld %ld\nscreen\t%d %d\n", path.c_str(), frame.left,
                               frame.top, size.cx, size.cy, canvas.width, canvas.height);
    const POINT cursor = UnpackPoint(shared->cursor);
    text += Format(L"cursor\t%ld %ld\n", cursor.x, cursor.y);
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) text += *it + L"\n";
    const std::string out = ToUtf8(text);
    fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}

}  // namespace

int ShotCommand(std::vector<std::wstring> args, const std::wstring& key, std::wstring& error) {
    const bool fit = !args.empty() && args[0] == L"--fit";
    if (fit) args.erase(args.begin());
    RECT area{};
    if (args.size() != 1 && args.size() != 5) {
        error = T(L"使い方: swanize shot --key <合言葉> [--fit] <保存先.png> [x y 幅 高さ]", L"Usage: swanize shot --key <key> [--fit] <output.png> [x y width height]");
        return 2;
    }
    if (args.size() == 5) {
        int n[4];
        for (int i = 0; i < 4; ++i) {
            wchar_t* end = nullptr;
            const std::wstring& s = args[static_cast<size_t>(i) + 1];
            n[i] = static_cast<int>(wcstol(s.c_str(), &end, 10));
            if (s.empty() || *end || n[i] < -32768 || n[i] > 32767 || (i >= 2 && n[i] <= 0)) {
                error = T(L"範囲を解釈できません: ", L"Can't understand the region: ") + s;
                return 2;
            }
        }
        area = {n[0], n[1], n[0] + n[2], n[1] + n[3]};
    }
    wchar_t path[32768];
    const DWORD length = GetFullPathNameW(args[0].c_str(), 32768, path, nullptr);
    if (!length || length >= 32768 || length < 5 || _wcsicmp(path + length - 4, L".png")) {
        error = T(L"保存先は.pngにしてください", L"The output file must be a .png");
        return 2;
    }
    const Shared* shared = OpenSession(&key, error).shared;
    if (!shared) return 1;
    if (shared->mode != kActive || !Beating(shared)) {
        error = shared->mode == kEnded ? T(L"対象が終了しました", L"The target exited") : T(L"セッションが止まっています", L"The session has stopped");
        return 1;
    }
    // PrintWindowは対象が描くのを待つ。途中で固まった対象に付き合わない
    std::thread([] {
        Sleep(10000);
        fputs(swan::ToUtf8(swan::T(L"swanize: 対象が描画に応じないので、撮影をやめました\n", L"swanize: Gave up on the capture, because the target isn't drawing\n")).c_str(), stderr);
        fflush(stderr);
        TerminateProcess(GetCurrentProcess(), 1);
    }).detach();
    return Shoot(shared, path, args.size() == 5 ? &area : nullptr, fit, error);
}
