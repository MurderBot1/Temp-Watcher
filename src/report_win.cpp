// Windows results window: native Win32 + GDI graph with a tab per sensor group.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "core.hpp"
#include "platform.hpp"

// ------------------------------------------------------------------ Win32 graph window
struct App {
    Recorder* rec = nullptr;
    std::wstring header;
    std::vector<int> tabs;       // groups that have data
    int cur = 0;                 // index into tabs
    std::vector<char> vis;       // per series
    POINT mouse{-1, -1};
    double scale = 1.0;
    HFONT fSmall = nullptr, fMed = nullptr, fBold = nullptr;
    // layout cache (set during paint, used for hit-testing)
    RECT plot{}, legend{};
    std::vector<RECT> tabRects;
    std::vector<int> legendSeries;
    int legendScroll = 0;
} g_app;

static int S(int x) { return (int)std::lround(x * g_app.scale); }

static COLORREF hsv(double h, double s, double v) {
    h = std::fmod(h, 360.0) / 60.0;
    int i = (int)h; double f = h - i, p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    double r, g, b;
    switch (i) { case 0: r = v; g = t; b = p; break; case 1: r = q; g = v; b = p; break;
                 case 2: r = p; g = v; b = t; break; case 3: r = p; g = q; b = v; break;
                 case 4: r = t; g = p; b = v; break; default: r = v; g = p; b = q; }
    return RGB((int)(r * 255), (int)(g * 255), (int)(b * 255));
}
static COLORREF seriesColor(size_t k) { return hsv(k * 137.508, 0.62, 0.97); }

static void text(HDC dc, HFONT f, COLORREF c, int x, int y, const std::wstring& s, UINT fmt = DT_LEFT) {
    SelectObject(dc, f); SetTextColor(dc, c);
    RECT r{x, y, x + S(2000), y + S(40)};
    if (fmt & DT_RIGHT) { r.right = x; r.left = x - S(2000); }
    if (fmt & DT_CENTER) { r.left = x - S(1000); r.right = x + S(1000); }
    DrawTextW(dc, s.c_str(), -1, &r, fmt | DT_NOPREFIX | DT_SINGLELINE | DT_NOCLIP);
}

static void paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC wdc = BeginPaint(hwnd, &ps);
    RECT rc; GetClientRect(hwnd, &rc);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);

    const COLORREF BG = RGB(24, 26, 31), PANEL = RGB(32, 35, 42), GRID = RGB(55, 60, 70), FG = RGB(230, 232, 236),
                   MUT = RGB(150, 157, 170), WARN = RGB(248, 113, 113);
    HBRUSH bg = CreateSolidBrush(BG); FillRect(dc, &rc, bg); DeleteObject(bg);
    SetBkMode(dc, TRANSPARENT);

    Recorder& rec = *g_app.rec;
    int gid = g_app.tabs[g_app.cur];

    // tabs
    g_app.tabRects.clear();
    int tx = S(10);
    for (size_t i = 0; i < g_app.tabs.size(); ++i) {
        std::wstring label = kGroups[g_app.tabs[i]].title;
        RECT r{tx, S(8), tx + S(150), S(38)};
        g_app.tabRects.push_back(r);
        HBRUSH b = CreateSolidBrush((int)i == g_app.cur ? RGB(70, 110, 200) : PANEL);
        FillRect(dc, &r, b); DeleteObject(b);
        SelectObject(dc, g_app.fMed); SetTextColor(dc, FG);
        DrawTextW(dc, label.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        tx += S(156);
    }
    text(dc, g_app.fSmall, MUT, S(14), S(46), g_app.header);

    // geometry
    g_app.plot = {S(70), S(78), std::max<int>(S(300), rc.right - S(440)), rc.bottom - S(44)};
    g_app.legend = {g_app.plot.right + S(20), S(78), rc.right - S(10), rc.bottom - S(10)};
    RECT P = g_app.plot;
    HBRUSH pb = CreateSolidBrush(PANEL); FillRect(dc, &P, pb); DeleteObject(pb);

    // series of this group
    std::vector<int> idx;
    for (size_t i = 0; i < rec.series.size(); ++i) if ((int)rec.series[i].group == gid) idx.push_back((int)i);
    g_app.legendSeries = idx;

    double lo = 1e300, hi = -1e300;
    for (int i : idx) if (g_app.vis[i]) for (double v : rec.series[i].v) if (std::isfinite(v)) { lo = std::min(lo, v); hi = std::max(hi, v); }
    if (lo > hi) { lo = 0; hi = 100; }
    if (gid == G_TEMP) hi = std::max(hi, kLimitC + 2);
    if (hi - lo < 4) { hi += 2; lo -= 2; }
    double step = niceStep(hi - lo, 7);
    double y0 = std::floor((lo - (hi - lo) * 0.05) / step) * step;
    if (gid != G_TEMP && lo >= 0 && y0 < 0) y0 = 0;
    double y1 = std::ceil((hi + (hi - lo) * 0.05) / step) * step;
    double x1 = std::max(rec.t.back(), 1.0);
    auto X = [&](double t) { return P.left + (int)((t / x1) * (P.right - P.left)); };
    auto Y = [&](double v) { return P.bottom - (int)((v - y0) / (y1 - y0) * (P.bottom - P.top)); };

    HPEN grid = CreatePen(PS_SOLID, 1, GRID);
    SelectObject(dc, grid);
    for (double v = y0; v <= y1 + 1e-9; v += step) {
        int y = Y(v);
        MoveToEx(dc, P.left, y, nullptr); LineTo(dc, P.right, y);
        wchar_t b[32]; swprintf(b, 32, step < 0.1 ? L"%.2f" : step < 1 ? L"%.1f" : L"%.0f", v);
        text(dc, g_app.fSmall, MUT, P.left - S(8), y - S(8), b, DT_RIGHT);
    }
    double xs = niceStep(x1, 10);
    for (double t = 0; t <= x1 + 1e-9; t += xs) {
        int x = X(t);
        MoveToEx(dc, x, P.top, nullptr); LineTo(dc, x, P.bottom);
        wchar_t b[32]; swprintf(b, 32, L"%.0fs", t);
        text(dc, g_app.fSmall, MUT, x, P.bottom + S(6), b, DT_CENTER);
    }
    DeleteObject(grid);
    text(dc, g_app.fSmall, MUT, P.left - S(60), P.top - S(20), std::wstring(kGroups[gid].title) + L" (" + (kGroups[gid].unit[0] == L' ' ? kGroups[gid].unit + 1 : kGroups[gid].unit) + L")");

    if (gid == G_TEMP) {
        HPEN lim = CreatePen(PS_DASH, 1, WARN);
        SelectObject(dc, lim);
        MoveToEx(dc, P.left, Y(kLimitC), nullptr); LineTo(dc, P.right, Y(kLimitC));
        DeleteObject(lim);
        text(dc, g_app.fSmall, WARN, P.left + S(6), Y(kLimitC) - S(18), L"90°C limit");
    }

    // hover target
    int hoverSeries = -1, hoverK = -1;
    bool inPlot = g_app.mouse.x >= P.left && g_app.mouse.x <= P.right && g_app.mouse.y >= P.top && g_app.mouse.y <= P.bottom;
    if (inPlot) {
        double tm = (double)(g_app.mouse.x - P.left) / (P.right - P.left) * x1;
        double bd = 1e300;
        for (size_t k = 0; k < rec.t.size(); ++k) if (std::fabs(rec.t[k] - tm) < bd) { bd = std::fabs(rec.t[k] - tm); hoverK = (int)k; }
        int bdist = S(24);
        for (int i : idx) {
            if (!g_app.vis[i] || !std::isfinite(rec.series[i].v[hoverK])) continue;
            int d = std::abs(Y(rec.series[i].v[hoverK]) - g_app.mouse.y);
            if (d < bdist) { bdist = d; hoverSeries = i; }
        }
    }

    // lines
    IntersectClipRect(dc, P.left, P.top - 2, P.right + 1, P.bottom + 2);
    for (int i : idx) {
        if (!g_app.vis[i]) continue;
        HPEN pen = CreatePen(PS_SOLID, i == hoverSeries ? S(4) : S(2), seriesColor(i));
        HGDIOBJ old = SelectObject(dc, pen);
        bool down = false;
        for (size_t k = 0; k < rec.t.size(); ++k) {
            double v = rec.series[i].v[k];
            if (!std::isfinite(v)) { down = false; continue; }
            if (down) LineTo(dc, X(rec.t[k]), Y(v)); else MoveToEx(dc, X(rec.t[k]), Y(v), nullptr);
            down = true;
            if (rec.t.size() == 1) LineTo(dc, X(rec.t[k]) + 1, Y(v));
        }
        SelectObject(dc, old); DeleteObject(pen);
    }
    SelectClipRgn(dc, nullptr);

    // legend (click to toggle)
    int ly = g_app.legend.top, rowH = S(19);
    static int lastGid = -1;
    if (gid != lastGid) { g_app.legendScroll = 0; lastGid = gid; }
    int visibleRows = std::max<int>(1, (g_app.legend.bottom - g_app.legend.top) / rowH);
    g_app.legendScroll = std::max(0, std::min(g_app.legendScroll, (int)idx.size() - visibleRows));
    for (size_t li = g_app.legendScroll; li < idx.size(); ++li) {
        int i = idx[li];
        if (ly + rowH > g_app.legend.bottom) break;
        bool on = g_app.vis[i];
        RECT sw{g_app.legend.left, ly + S(4), g_app.legend.left + S(12), ly + S(16)};
        HBRUSH b = CreateSolidBrush(on ? seriesColor(i) : GRID); FillRect(dc, &sw, b); DeleteObject(b);
        wchar_t pk[48]; swprintf(pk, 48, L"  %.1f%ls", rec.peak(rec.series[i]), kGroups[gid].unit);
        std::wstring label = rec.series[i].name + pk;
        COLORREF c = !on ? MUT : (gid == G_TEMP && rec.peak(rec.series[i]) > kLimitC) ? WARN : FG;
        SelectObject(dc, g_app.fSmall); SetTextColor(dc, c);
        RECT tr{g_app.legend.left + S(20), ly, g_app.legend.right, ly + rowH};
        DrawTextW(dc, label.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        // store rows implicitly via index order
        ly += rowH;
    }
    text(dc, g_app.fSmall, MUT, S(14), rc.bottom - S(24),
         L"Click a legend entry to hide/show it  |  Mouse wheel over the legend scrolls it  |  Left/Right arrows or click a tab to switch  |  Esc closes");

    // tooltip
    if (hoverSeries >= 0) {
        int x = X(rec.t[hoverK]);
        HPEN cp = CreatePen(PS_DOT, 1, MUT); HGDIOBJ old = SelectObject(dc, cp);
        MoveToEx(dc, x, P.top, nullptr); LineTo(dc, x, P.bottom);
        SelectObject(dc, old); DeleteObject(cp);
        wchar_t b[256];
        swprintf(b, 256, L"%ls\n%.1f%ls at %.1f s", rec.series[hoverSeries].name.c_str(), rec.series[hoverSeries].v[hoverK],
                 kGroups[gid].unit, rec.t[hoverK]);
        SelectObject(dc, g_app.fSmall);
        RECT tr{0, 0, S(400), S(100)};
        DrawTextW(dc, b, -1, &tr, DT_CALCRECT | DT_NOPREFIX);
        int w = tr.right + S(16), h = tr.bottom + S(12);
        int bx = std::min<int>(g_app.mouse.x + S(14), rc.right - w - S(4)), by = std::max<int>(g_app.mouse.y - h - S(8), S(4));
        RECT box{bx, by, bx + w, by + h};
        HBRUSH tb = CreateSolidBrush(RGB(14, 15, 18)); FillRect(dc, &box, tb); DeleteObject(tb);
        HBRUSH fb = CreateSolidBrush(seriesColor(hoverSeries)); FrameRect(dc, &box, fb); DeleteObject(fb);
        SetTextColor(dc, FG);
        RECT tr2{bx + S(8), by + S(6), bx + w, by + h};
        DrawTextW(dc, b, -1, &tr2, DT_LEFT | DT_NOPREFIX);
    }

    BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_PAINT: paint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_MOUSEMOVE:
        g_app.mouse = {(short)LOWORD(l), (short)HIWORD(l)};
        {   // ask for one WM_MOUSELEAVE once the cursor actually leaves (must be armed from a mouse move,
            // otherwise it fires immediately and floods the queue, starving WM_PAINT)
            TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, h, 0};
            TrackMouseEvent(&tme);
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_MOUSELEAVE: g_app.mouse = {-1, -1}; InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_LBUTTONDOWN: {
        POINT p{(short)LOWORD(l), (short)HIWORD(l)};
        for (size_t i = 0; i < g_app.tabRects.size(); ++i)
            if (PtInRect(&g_app.tabRects[i], p)) { g_app.cur = (int)i; InvalidateRect(h, nullptr, FALSE); return 0; }
        RECT lg = g_app.legend;
        if (PtInRect(&lg, p)) {
            size_t row = (size_t)((p.y - lg.top) / S(19)) + (size_t)g_app.legendScroll;
            if (row < g_app.legendSeries.size()) {
                int s = g_app.legendSeries[row];
                g_app.vis[s] = !g_app.vis[s];
                InvalidateRect(h, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {   // scroll the legend when the cursor is over it
        POINT p{(short)LOWORD(l), (short)HIWORD(l)};
        ScreenToClient(h, &p);
        RECT lg = g_app.legend;
        if (PtInRect(&lg, p)) {
            g_app.legendScroll -= (GET_WHEEL_DELTA_WPARAM(w) / WHEEL_DELTA) * 3;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) DestroyWindow(h);
        else if (w == VK_RIGHT) { g_app.cur = (g_app.cur + 1) % (int)g_app.tabs.size(); InvalidateRect(h, nullptr, FALSE); }
        else if (w == VK_LEFT) { g_app.cur = (g_app.cur + (int)g_app.tabs.size() - 1) % (int)g_app.tabs.size(); InvalidateRect(h, nullptr, FALSE); }
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void showWindow(Recorder& rec, const std::wstring& header) {
    SetProcessDPIAware();
    HDC sdc = GetDC(nullptr);
    g_app.scale = GetDeviceCaps(sdc, LOGPIXELSY) / 96.0;
    ReleaseDC(nullptr, sdc);

    g_app.rec = &rec;
    g_app.header = header;
    g_app.vis.assign(rec.series.size(), 1);
    for (int g = 0; g < G_COUNT; ++g)
        for (auto& s : rec.series) if ((int)s.group == g) { g_app.tabs.push_back(g); break; }
    if (g_app.tabs.empty()) { std::fprintf(stderr, "Nothing to graph.\n"); return; }

    auto mk = [](int px, int weight) {
        return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    };
    g_app.fSmall = mk(13, FW_NORMAL); g_app.fMed = mk(15, FW_SEMIBOLD); g_app.fBold = mk(18, FW_BOLD);

    WNDCLASSEXW wc{}; wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"ThermalGraphWnd";
    if (!RegisterClassExW(&wc)) std::fprintf(stderr, "RegisterClass failed, error %lu\n", GetLastError());
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CPU Thermal Test - results", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                CW_USEDEFAULT, CW_USEDEFAULT, S(1360), S(800), nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        std::fprintf(stderr, "CreateWindow failed, error %lu\n", GetLastError());
        MessageBoxA(nullptr, "Could not create the graph window.", "CPU Thermal Test", MB_ICONERROR);
        return;
    }
    // Force to the front: a console-launched process is often denied foreground activation.
    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    FlashWindow(hwnd, TRUE);
    SetForegroundWindow(hwnd);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}


void showReport(Recorder& rec, const std::wstring& header, const Options&) { showWindow(rec, header); }
