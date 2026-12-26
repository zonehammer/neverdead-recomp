// The launcher's window, painted like the F1 menu in the game (ink.h): the section's
// name on a torn band of yellow paint, the sections down the left, their options
// beside them with a brush stroke under the chosen one. Positions are the F1
// menu's, at 1920 x 1080; K() scales them to the window.
//
// Every option is one child control of the class below, so Tab, the arrow keys and
// the mouse work as in any window. A row answers the messages of the control it
// stands for: CB_* (a list), BM_*CHECK (on / off) and TBM_* (a slider).
#pragma once

#include "ink.h"
#include "theme.h"

#include <map>
#include <memory>
#include <windowsx.h>

namespace nd::ui
{
    enum class Kind { Tab, List, Check, Slider, Button, Foot, Play, Help, Note };

    constexpr wchar_t kClass[] = L"NeverDeadRow";
    constexpr COLORREF kYellow = RGB(255, 208, 12), kInk = RGB(10, 8, 10), kWhite = RGB(244, 242, 236), kGrey = RGB(168, 158, 136);

    inline float s_k = 0.5625f;   // pixels per unit of the 1920 x 1080 layout
    inline int K(float v) { return int(std::lround(v * s_k)); }

    // ---- A picture to paint on (top-down 32-bit DIB with its own DC) ----
    struct Canvas
    {
        int w, h;
        HDC dc;
        HBITMAP bmp;
        HGDIOBJ old;
        uint8_t* bits = nullptr;
        Canvas(int w_, int h_) : w(std::max(1, w_)), h(std::max(1, h_))
        {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            dc = CreateCompatibleDC(nullptr);
            void* p = nullptr;
            bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
            bits = static_cast<uint8_t*>(p);
            old = SelectObject(dc, bmp);
            SetBkMode(dc, TRANSPARENT);
        }
        Canvas(const Canvas&) = delete;
        Canvas& operator=(const Canvas&) = delete;
        ~Canvas()
        {
            SelectObject(dc, old);
            DeleteObject(bmp);
            DeleteDC(dc);
        }
        void Blend(int x, int y, COLORREF c, float a)
        {
            if (x < 0 || y < 0 || x >= w || y >= h || a <= 0 || !bits)
                return;
            a = std::min(a, 1.0f);
            uint8_t* p = bits + (size_t(y) * w + x) * 4;
            p[0] = uint8_t(p[0] + (GetBValue(c) - p[0]) * a);
            p[1] = uint8_t(p[1] + (GetGValue(c) - p[1]) * a);
            p[2] = uint8_t(p[2] + (GetRValue(c) - p[2]) * a);
        }
        void Paint(const ink::Mask& m, int x, int y, COLORREF c, float strength = 1, int columns = 1 << 30)
        {
            GdiFlush();
            for (int j = 0; j < m.h; j++)
                for (int i = 0; i < std::min(m.w, columns); i++)
                    Blend(x + i, y + j, c, m.a[size_t(j) * m.w + i] * strength);
        }
        void Paint(const ink::Image& m, int x, int y, float strength = 1)
        {
            GdiFlush();
            for (int j = 0; j < m.h; j++)
                for (int i = 0; i < m.w; i++)
                {
                    const uint8_t* p = &m.rgba[(size_t(j) * m.w + i) * 4];
                    if (p[3])
                        Blend(x + i, y + j, RGB(p[0], p[1], p[2]), p[3] / 255.0f * strength);
                }
        }
        // An arrow head, as in the game's value boxes.
        void Arrow(float cx, float cy, float s, int dir, COLORREF c)
        {
            GdiFlush();
            for (int y = int(cy - s) - 1; y <= int(cy + s) + 1; y++)
                for (int x = int(cx - s) - 1; x <= int(cx + s) + 1; x++)
                {
                    const float v = std::abs(y + 0.5f - cy) / (s * 0.8f), u = (x + 0.5f - cx) * dir / s;   // u: -0.6 the tail .. 0.6 the tip
                    const float front = 0.6f - 1.0f * v, back = -0.15f - 0.55f * v;
                    Blend(x, y, c, ink::Clamp01((front - u) * s * 0.7f + 0.5f) * ink::Clamp01((u - back) * s * 0.7f + 0.5f) * ink::Clamp01((1 - v) * s + 0.5f));
                }
        }
    };

    constexpr wchar_t kFace[] = L"Verdana";
    inline HFONT Font(float size, int weight = FW_BOLD)
    {
        static std::map<std::pair<int, int>, HFONT> cache;
        HFONT& f = cache[{ K(size), weight }];
        if (!f)
            f = CreateFontW(-K(size), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, 0, ANTIALIASED_QUALITY, 0, kFace);
        return f;
    }
    inline int Width(HDC dc, HFONT font, const std::wstring& text)
    {
        HGDIOBJ old = SelectObject(dc, font);
        SIZE s{};
        GetTextExtentPoint32W(dc, text.c_str(), int(text.size()), &s);
        SelectObject(dc, old);
        return s.cx;
    }
    // Lettering, made once for each text and size: drawn four times the size and shrunk,
    // which stays even at small sizes. worn: printed on rough paper.
    struct Letter { ink::Mask ink; int width = 0, pad = 0; };
    inline const Letter& Letters(const std::wstring& text, int px, bool worn)
    {
        static std::map<std::tuple<std::wstring, int, bool>, Letter> cache;
        auto [it, fresh] = cache.try_emplace({ text, px, worn });
        Letter& t = it->second;
        if (!fresh || text.empty())
            return t;
        static const wchar_t* const kFaces[] = { kFace, L"Arial", nullptr };
        constexpr int kMore = 4;
        t.pad = px / 4;
        const int h = px * 2, w = px * int(text.size() + 2);
        ink::Mask big(w * kMore, h * kMore);
        const RECT box = theme::detail::TextMask(big.a, big.w, big.h, text.c_str(), kFaces, px * kMore, FW_BOLD, 0, t.pad * kMore, int(px * kMore * 0.36f), false);
        t.width = int(box.right - box.left + kMore - 1) / kMore;
        t.ink = ink::Mask(std::min(w, t.width + t.pad * 2), h);
        for (int y = 0; y < t.ink.h; y++)
            for (int x = 0; x < t.ink.w; x++)
            {
                float sum = 0;
                for (int j = 0; j < kMore; j++)
                    for (int i = 0; i < kMore; i++)
                        sum += big.Get(x * kMore + i, y * kMore + j);
                t.ink.At(x, y) = sum / (kMore * kMore);
            }
        if (worn)
            ink::Wear(t.ink, float(px), 5 + uint32_t(text.size()));
        return t;
    }
    // y is its middle; smaller if it is wider than `room`.
    inline void Write(Canvas& c, float size, int x, int y, int room, COLORREF col, const std::wstring& text, UINT align, bool worn = false)
    {
        int px = std::max(8, K(size));
        while (px > 8 && Width(c.dc, Font(px / s_k), text) > room)
            px--;
        const Letter& t = Letters(text, px, worn);
        const int left = (align == TA_CENTER ? x - t.width / 2 : align == TA_RIGHT ? x - t.width : x) - t.pad, top = y - t.ink.h / 2;
        GdiFlush();
        for (int j = 0; j < t.ink.h; j++)
            for (int i = 0; i < t.ink.w; i++)
                c.Blend(left + i, top + j, col, t.ink.a[size_t(j) * t.ink.w + i]);
    }

    // Paint of one shape, size and colour, made once.
    enum class Shape { Stroke, Box, Strip };
    inline const ink::Image& Paint(Shape shape, int w, int h, ink::Colour c, float grime = 0.25f, uint32_t seed = 3)
    {
        static std::map<std::tuple<int, int, int, int, uint32_t>, ink::Image> cache;
        ink::Image& m = cache[{ int(shape), w, h, c.r << 16 | c.g << 8 | c.b, seed }];
        if (!m.w)
            m = ink::Tint(shape == Shape::Stroke ? ink::Stroke(w, h, seed) : shape == Shape::Box ? ink::Box(w, h, seed) : ink::Strip(w, h, seed), c, grime, seed, s_k);
        return m;
    }

    // ---- The wall behind it all ----
    inline std::unique_ptr<Canvas> s_base, s_wall;   // without and with the open section's name

    // art: a picture for the right-hand side (kArtW x kArtH units), or null for ink alone.
    constexpr float kArtX = 1288, kArtW = 632, kArtH = 656;
    inline void PaintWall(HBITMAP art)
    {
        s_base = std::make_unique<Canvas>(K(1920), K(1080));
        Canvas& c = *s_base;
        if (!c.bits)
            return;
        c.Paint(ink::Wall(c.w, c.h), 0, 0);
        c.Paint(ink::Tint(ink::Band(c.w, s_k), ink::kYellow, 0.12f, 4, s_k), 0, 0);
        auto splat = [&](float radius, uint32_t seed, float x, float y, float way, ink::Colour col) {
            const ink::Image m = ink::Tint(ink::Splat(K(radius), seed, way), col);
            c.Paint(m, K(x) - m.w / 2, K(y) - m.h / 2);
        };
        DIBSECTION d{};
        if (art && GetObjectW(art, sizeof(d), &d) && d.dsBm.bmBits && d.dsBm.bmBitsPixel == 32)
        {
            const uint8_t* from = static_cast<const uint8_t*>(d.dsBm.bmBits);
            const int w = d.dsBm.bmWidth, h = d.dsBm.bmHeight, x0 = K(kArtX);
            // A picture with its own transparency is painted straight onto the wall.
            bool cutOut = false;
            for (int y = 0; y < h && !cutOut; y++)
                for (int x = 0; x < w && !cutOut; x++)
                    cutOut = from[size_t(y) * d.dsBm.bmWidthBytes + size_t(x) * 4 + 3] < 255;
            splat(88, 5, 1300, 560, 2.5f, ink::kPurple);
            for (int y = 0; cutOut && y < h; y++)
                for (int x = 0; x < w; x++)
                {
                    const uint8_t* p = from + size_t(y) * d.dsBm.bmWidthBytes + size_t(x) * 4;
                    const int a = p[3];
                    if (!a)
                        continue;
                    // The picture is premultiplied; Blend wants the plain colour.
                    auto plain = [a](int v) { return std::min(255, (v * 255 + a / 2) / a); };
                    c.Blend(x0 + x, y, RGB(plain(p[2]), plain(p[1]), plain(p[0])), a / 255.0f);
                }
            // Any other is torn out and stuck on: its shadow, the white of the paper, then the picture.
            for (int y = 0; !cutOut && y < h + K(24); y++)
                for (int x = -K(24); x < w; x++)
                {
                    const float ux = x / s_k, uy = y / s_k;
                    const float left = ux - 26 - (ink::Fbm(uy / 90, 1, 31, 4) - 0.5f) * 74 - (ink::Fbm(uy / 8, 2, 32, 2) - 0.5f) * 8 - uy * 0.035f;
                    const float foot = kArtH - 8 - uy + (ink::Fbm(ux / 60, 3, 33, 4) - 0.5f) * 16 + (ink::Fbm(ux / 8, 4, 34, 2) - 0.5f) * 8;
                    const float in = std::min(left, foot), rim = 2 + (left < foot ? 8 : 2) * ink::Noise((ux + uy) / 17, (ux - uy) / 40, 35);
                    c.Blend(x0 + x, y, 0, 0.75f * ink::Clamp01(1 + in / 22));
                    c.Blend(x0 + x, y, RGB(226, 216, 192), ink::Clamp01(in * s_k));
                    if (in > rim && x >= 0 && y < h)
                    {
                        const uint8_t* p = from + size_t(y) * d.dsBm.bmWidthBytes + size_t(x) * 4;
                        c.Blend(x0 + x, y, RGB(p[2], p[1], p[0]), ink::Clamp01((in - rim) * s_k));
                    }
                }
            if (!cutOut)
                splat(26, 8, 1868, 668, 0.4f, ink::kPurple);
        }
        else
        {
            splat(150, 5, 1560, 400, -0.6f, ink::kPurple);
            splat(70, 8, 1700, 280, -0.6f, ink::kYellow);
        }
        // Black paint for the help to stand on, and the strip for what the section holds.
        c.Paint(Paint(Shape::Box, K(586), K(160), ink::kBlack, 0, 12), K(1292), K(674), 0.78f);
        c.Paint(Paint(Shape::Strip, K(1080), K(38), ink::kChalk, 0.30f, 6), 0, K(204));
    }
    // The open section's name on the band.
    inline void PaintTitle(const std::wstring& name, const std::wstring& holds)
    {
        if (!s_base)
            return;
        s_wall = std::make_unique<Canvas>(s_base->w, s_base->h);
        BitBlt(s_wall->dc, 0, 0, s_wall->w, s_wall->h, s_base->dc, 0, 0, SRCCOPY);
        std::wstring upper = name;
        for (auto& ch : upper)
            ch = wchar_t(towupper(ch));
        Write(*s_wall, 22, K(112), K(40), K(800), kInk, L"NEVERDEAD RECOMPILED", TA_LEFT, true);
        Write(*s_wall, 62, K(108), K(99), K(820), kInk, upper, TA_LEFT, true);
        Write(*s_wall, 22, K(112), K(221), K(720), kInk, holds, TA_LEFT);
    }

    // ---- Rows ----
    struct RowData
    {
        Kind kind = Kind::Button;
        std::wstring button, help, suffix;
        std::vector<std::wstring> items;
        int value = 0, lo = 0, hi = 100;
        bool on = false;   // a tab: its section is the open one
        bool dragging = false;
    };
    inline RowData* Data(HWND h) { return reinterpret_cast<RowData*>(GetWindowLongPtrW(h, GWLP_USERDATA)); }

    inline HWND s_lit = nullptr, s_help = nullptr;   // the chosen row; where its help goes
    inline std::wstring s_sectionHelp;

    inline void Light(HWND row)
    {
        if (row == s_lit)
            return;
        HWND before = s_lit;
        s_lit = row;
        for (HWND h : { before, row })
            if (h && IsWindow(h))
                InvalidateRect(h, nullptr, FALSE);
        RowData* d = row ? Data(row) : nullptr;
        if (s_help)
            SetWindowTextW(s_help, d && !d->help.empty() ? d->help.c_str() : s_sectionHelp.c_str());
    }

    inline std::wstring TextOf(HWND h)
    {
        std::wstring s(size_t(GetWindowTextLengthW(h)) + 1, L'\0');
        s.resize(size_t(GetWindowTextW(h, s.data(), int(s.size()))));
        return s;
    }

    // The options start here, kRowH apart; where a row's value is, and the bar of a slider in it.
    constexpr float kRowX = 344, kRowY = 258, kRowW = 924, kRowH = 61, kValueX = 508, kValueW = 356, kArrow = 36, kGap = 4, kBoxH = 35;
    constexpr float kBarX = kValueX + kArrow + kGap, kBarW = kValueW - 2 * (kArrow + kGap);

    inline void PaintRow(HWND hwnd, Canvas& c)
    {
        RowData& d = *Data(hwnd);
        RECT r;
        GetWindowRect(hwnd, &r);
        MapWindowPoints(nullptr, GetParent(hwnd), reinterpret_cast<POINT*>(&r), 2);
        if (s_wall)
            BitBlt(c.dc, 0, 0, c.w, c.h, s_wall->dc, r.left, r.top, SRCCOPY);
        const bool enabled = IsWindowEnabled(hwnd), lit = hwnd == s_lit && enabled;
        const int mid = c.h / 2;
        const std::wstring text = TextOf(hwnd);

        if (d.kind == Kind::Help || d.kind == Kind::Note)
        {
            const bool help = d.kind == Kind::Help;
            RECT box{ 0, 0, c.w, c.h };
            float size = help ? 25.0f : 20.0f;
            const int weight = help ? FW_BOLD : FW_NORMAL;
            const UINT flags = DT_NOPREFIX | (help ? DT_WORDBREAK : DT_SINGLELINE | DT_PATH_ELLIPSIS | DT_VCENTER);
            HGDIOBJ old = SelectObject(c.dc, Font(size, weight));
            for (RECT need = box; help && size > 14 && DrawTextW(c.dc, text.c_str(), -1, &need, flags | DT_CALCRECT) > c.h; need = box)
                SelectObject(c.dc, Font(size -= 1, weight));
            SetTextColor(c.dc, help ? kYellow : kGrey);
            DrawTextW(c.dc, text.c_str(), -1, &box, flags);
            SelectObject(c.dc, old);
            return;
        }
        if (d.kind == Kind::Tab)
        {
            if (lit || d.on)
                c.Paint(Paint(Shape::Stroke, c.w, c.h - 2, lit ? ink::kYellow : ink::kPurple, 0.2f, 21), 0, 1);
            Write(c, 29, K(72), mid, c.w - K(84), lit ? kInk : kWhite, text, TA_LEFT);
            return;
        }
        if (d.kind == Kind::Foot)
        {
            c.Paint(Paint(Shape::Box, c.w, c.h, lit ? ink::kYellow : ink::kChalk, 0.3f, 7), 0, 0);
            Write(c, 23, c.w / 2, mid, c.w - K(30), kInk, text, TA_CENTER);
            return;
        }
        if (d.kind == Kind::Play)
        {
            const int w = c.w - K(12), h = c.h - K(16);
            c.Paint(Paint(Shape::Stroke, w, h, enabled ? ink::kPurple : ink::Colour{ 48, 42, 30 }, 0.1f, 45), K(12), K(16));
            c.Paint(Paint(Shape::Stroke, w, h, !enabled ? ink::Colour{ 92, 82, 56 } : lit ? ink::Colour{ 255, 236, 96 } : ink::kYellow, 0.14f, 44), 0, 0);
            Write(c, 84, w / 2 - K(6), h / 2, w, kInk, L"PLAY", TA_CENTER, true);
            return;
        }

        // An option.
        const int valueX = K(kValueX), valueW = K(kValueW), boxH = K(kBoxH), top = mid - boxH / 2, arrow = K(kArrow), gap = K(kGap);
        if (lit)
            c.Paint(Paint(Shape::Stroke, c.w, c.h - 2, ink::kYellow, 0.16f), 0, 1);
        Write(c, lit ? 29.0f : 27.0f, K(76), mid, valueX - K(90), !enabled ? theme::kDisabled : lit ? kInk : kWhite, text, TA_LEFT);
        const ink::Colour paper = lit ? ink::kBlack : enabled ? ink::kChalk : ink::Colour{ 110, 104, 90 };
        const COLORREF ink = lit ? kWhite : kInk;
        if (d.kind == Kind::Button)
        {
            const int w = std::max(K(170), Width(c.dc, Font(22), d.button) + K(48));
            c.Paint(Paint(Shape::Box, w, boxH, paper), valueX, top);
            Write(c, 22, valueX + w / 2, mid, w, ink, d.button, TA_CENTER);
            return;
        }
        const bool check = d.kind == Kind::Check;
        const int inner = check ? K(110) : valueW - 2 * (arrow + gap), right = valueX + arrow + gap + inner + gap;
        c.Paint(Paint(Shape::Box, arrow, boxH, paper), valueX, top);
        c.Paint(Paint(Shape::Box, arrow, boxH, paper, 0.25f, 4), right, top);
        c.Arrow(valueX + arrow * 0.5f, float(mid), 13 * s_k, -1, lit ? kYellow : kInk);
        c.Arrow(right + arrow * 0.5f, float(mid), 13 * s_k, 1, lit ? kYellow : kInk);
        const int left = valueX + arrow + gap;
        if (d.kind == Kind::Slider)
        {
            const int part = int(std::lround(inner * float(d.value - d.lo) / float(std::max(1, d.hi - d.lo))));
            c.Paint(Paint(Shape::Box, inner, boxH, lit ? ink::kBlack : ink::Colour{ 40, 37, 30 }, 0, 5), left, top);
            if (part > K(6))
                c.Paint(Paint(Shape::Box, part, boxH, ink::kChalk, 0.25f, 5), left, top);
            // Black with an edge of paint, so it reads on both halves.
            const std::wstring value = std::to_wstring(d.value) + d.suffix;
            const int rim = std::max(1, K(2.4f));
            for (int y = -rim; y <= rim; y++)
                for (int x = -rim; x <= rim; x++)
                    if ((x || y) && x * x + y * y <= rim * rim + 1)
                        Write(c, 21, left + inner / 2 + x, mid + y, inner, RGB(232, 232, 228), value, TA_CENTER);
            Write(c, 21, left + inner / 2, mid, inner, kInk, value, TA_CENTER);
            return;
        }
        c.Paint(Paint(Shape::Box, inner, boxH, paper, 0.25f, 6), left, top);
        const std::wstring value = check ? (d.value ? L"On" : L"Off") : d.value >= 0 && size_t(d.value) < d.items.size() ? d.items[size_t(d.value)] : L"";
        Write(c, 22, left + inner / 2, mid, inner - K(14), ink, value, TA_CENTER);
    }

    // ---- The list that opens from a row (an owner-drawn menu) ----
    struct MenuItem { int id; std::wstring text; bool current; };   // id 0: a line
    inline std::vector<MenuItem> s_menuItems;
    inline int PickFrom(HWND owner, const std::vector<MenuItem>& items, POINT at, UINT align)
    {
        s_menuItems = items;
        HMENU menu = CreatePopupMenu();
        MENUINFO mi{ sizeof(mi) };
        mi.fMask = MIM_BACKGROUND;
        mi.hbrBack = theme::Brush(RGB(16, 13, 6));
        SetMenuInfo(menu, &mi);
        for (size_t i = 0; i < s_menuItems.size(); i++)
            AppendMenuW(menu, MF_OWNERDRAW | (s_menuItems[i].id ? 0 : MF_DISABLED), UINT_PTR(s_menuItems[i].id), LPCWSTR(i));
        const int pick = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_TOPALIGN | align, at.x, at.y, 0, owner, nullptr);
        DestroyMenu(menu);
        return pick;
    }
    inline POINT BelowValue(HWND row)
    {
        RECT r;
        GetWindowRect(row, &r);
        return { r.left + K(kValueX) + K(kValueW) / 2, r.bottom - K(8) };
    }
    // For the window's WM_MEASUREITEM / WM_DRAWITEM.
    inline bool MenuMessage(UINT msg, LPARAM lp)
    {
        if (msg == WM_MEASUREITEM)
        {
            auto& m = *reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
            if (m.CtlType != ODT_MENU || m.itemData >= s_menuItems.size())
                return false;
            HDC dc = GetDC(nullptr);
            m.itemWidth = UINT(std::max(Width(dc, Font(24), s_menuItems[m.itemData].text) + K(80), K(300)));
            m.itemHeight = UINT(s_menuItems[m.itemData].id ? K(48) : K(14));
            ReleaseDC(nullptr, dc);
            return true;
        }
        if (msg == WM_DRAWITEM)
        {
            auto& d = *reinterpret_cast<DRAWITEMSTRUCT*>(lp);
            if (d.CtlType != ODT_MENU || d.itemData >= s_menuItems.size())
                return false;
            const MenuItem& item = s_menuItems[d.itemData];
            const int w = d.rcItem.right - d.rcItem.left, h = d.rcItem.bottom - d.rcItem.top;
            Canvas c(w, h);
            RECT all{ 0, 0, w, h };
            FillRect(c.dc, &all, theme::Brush(RGB(16, 13, 6)));
            const bool hot = item.id && (d.itemState & ODS_SELECTED);
            if (!item.id)
                for (int x = K(16); x < w - K(16); x++)
                    c.Blend(x, h / 2, kGrey, 0.6f);
            else
            {
                if (hot)
                    c.Paint(Paint(Shape::Stroke, w, h - 2, ink::kYellow, 0.16f, 9), 0, 1);
                Write(c, 24, K(40), h / 2, w - K(56), hot ? kInk : item.current ? kYellow : kWhite, item.text, TA_LEFT);
            }
            BitBlt(d.hDC, d.rcItem.left, d.rcItem.top, w, h, c.dc, 0, 0, SRCCOPY);
            return true;
        }
        return false;
    }

    inline HWND OpenTab(HWND window)
    {
        for (HWND c = GetWindow(window, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT))
            if (RowData* d = Data(c); d && d->kind == Kind::Tab && d->on)
                return c;
        return nullptr;
    }
    inline void Clicked(HWND h) { SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(h), BN_CLICKED), LPARAM(h)); }

    inline void Change(HWND h, int by)
    {
        RowData& d = *Data(h);
        if (d.kind == Kind::Check)
            d.value = !d.value;
        else if (d.kind == Kind::List && !d.items.empty())
            d.value = (d.value + by + int(d.items.size())) % int(d.items.size());
        else if (d.kind == Kind::Slider)
            d.value = std::clamp(d.value + by * std::max(1, (d.hi - d.lo) / 100), d.lo, d.hi);
        InvalidateRect(h, nullptr, FALSE);
    }
    inline void Press(HWND h)
    {
        RowData& d = *Data(h);
        if (d.kind == Kind::Check)
            Change(h, 1);
        else if (d.kind == Kind::List)
        {
            std::vector<MenuItem> items;
            for (size_t i = 0; i < d.items.size(); i++)
                items.push_back({ int(i) + 1, d.items[i], int(i) == d.value });
            if (int pick = PickFrom(GetParent(h), items, BelowValue(h), TPM_CENTERALIGN))
                d.value = pick - 1;
            InvalidateRect(h, nullptr, FALSE);
        }
        else if (d.kind != Kind::Slider)
            Clicked(h);
    }

    inline LRESULT CALLBACK RowProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
    {
        RowData* d = Data(h);
        if (!d)
            return DefWindowProcW(h, msg, wp, lp);
        const bool still = d->kind == Kind::Help || d->kind == Kind::Note;
        auto drag = [&](int x) {
            const float w = float(K(kBarW)), t = std::clamp((x - K(kBarX)) / w, 0.0f, 1.0f);
            d->value = d->lo + int(std::lround(t * float(d->hi - d->lo)));
            InvalidateRect(h, nullptr, FALSE);
        };
        switch (msg)
        {
        case WM_NCDESTROY:
            if (s_lit == h) s_lit = nullptr;
            if (s_help == h) s_help = nullptr;
            SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            delete d;
            break;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            RECT r;
            GetClientRect(h, &r);
            Canvas c(r.right, r.bottom);
            PaintRow(h, c);
            BitBlt(dc, 0, 0, r.right, r.bottom, c.dc, 0, 0, SRCCOPY);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_SETTEXT:
        case WM_ENABLE:
            InvalidateRect(h, nullptr, FALSE);
            break;
        case WM_NCHITTEST: return still ? HTTRANSPARENT : HTCLIENT;
        case WM_GETDLGCODE:
        {
            LRESULT code = DLGC_WANTARROWS;
            if (lp && reinterpret_cast<MSG*>(lp)->message == WM_KEYDOWN && (wp == VK_RETURN || (wp == VK_ESCAPE && d->kind != Kind::Tab)))
                code |= DLGC_WANTMESSAGE;
            return code;
        }
        case WM_SETFOCUS:
            Light(h);
            return 0;
        case WM_MOUSEMOVE:
        {
            // Only when the mouse really moved: a list closing over a row must not choose it.
            static POINT last{ -1, -1 };
            POINT now;
            GetCursorPos(&now);
            if (now.x != last.x || now.y != last.y)
                Light(h);
            last = now;
            if (d->dragging)
                drag(GET_X_LPARAM(lp));
            return 0;
        }
        case WM_LBUTTONDBLCLK:
        case WM_LBUTTONDOWN:
        {
            SetFocus(h);
            const int x = GET_X_LPARAM(lp), left = K(kValueX), w = K(kValueW);
            if (d->kind == Kind::Slider)
            {
                if (x >= K(kBarX) - K(kGap) && x <= K(kBarX) + K(kBarW) + K(kGap))
                {
                    d->dragging = true;
                    SetCapture(h);
                    drag(x);
                }
                else if (x >= left - K(8) && x <= left + w + K(8))
                    Change(h, x < K(kBarX) ? -1 : 1);
            }
            else if (d->kind == Kind::List && x < left + K(42) && x > left - K(8))
                Change(h, -1);
            else if (d->kind == Kind::List && x > left + w - K(42) && x < left + w + K(8))
                Change(h, 1);
            else
                Press(h);
            return 0;
        }
        case WM_LBUTTONUP:
            if (d->dragging)
                ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            d->dragging = false;
            return 0;
        case WM_KEYDOWN:
            switch (wp)
            {
            case VK_LEFT:
            case VK_RIGHT:
                if (d->kind == Kind::Tab && wp == VK_RIGHT)
                {
                    HWND next = h;
                    do
                        next = GetNextDlgTabItem(GetParent(h), next, FALSE);
                    while (next && next != h && Data(next) && Data(next)->kind == Kind::Tab);
                    SetFocus(next);
                }
                else if (wp == VK_LEFT && (d->kind == Kind::Button || d->kind == Kind::Foot))
                    SetFocus(OpenTab(GetParent(h)));
                else if (d->kind == Kind::Foot || d->kind == Kind::Play)
                    SetFocus(GetNextDlgTabItem(GetParent(h), h, wp == VK_LEFT));
                else if (d->kind != Kind::Button && d->kind != Kind::Tab)
                    Change(h, wp == VK_LEFT ? -1 : 1);
                return 0;
            case VK_UP:
            case VK_DOWN:
            {
                HWND next = h;   // within the sections, or within the options
                do
                    next = GetNextDlgTabItem(GetParent(h), next, wp == VK_UP);
                while (next && next != h && Data(next) && (Data(next)->kind == Kind::Tab) != (d->kind == Kind::Tab));
                if (next)
                    SetFocus(next);
                if (next && d->kind == Kind::Tab)
                    Clicked(next);
                return 0;
            }
            case VK_ESCAPE:   // from an option back to its section
                if (d->kind != Kind::Tab)
                {
                    SetFocus(OpenTab(GetParent(h)));
                    return 0;
                }
                break;
            case VK_RETURN:
            case VK_SPACE: Press(h); return 0;
            }
            break;
        // What the rows stand for.
        case CB_ADDSTRING:
            d->items.push_back(reinterpret_cast<const wchar_t*>(lp));
            return LRESULT(d->items.size()) - 1;
        case CB_GETCURSEL:
        case BM_GETCHECK:
        case TBM_GETPOS: return d->value;
        case CB_SETCURSEL:
        case BM_SETCHECK:
            d->value = int(wp);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case TBM_SETRANGE:
            d->lo = short(LOWORD(lp)), d->hi = short(HIWORD(lp));
            return 0;
        case TBM_SETPOS:
            d->value = std::clamp(int(lp), d->lo, d->hi);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    inline void Register(HINSTANCE instance)
    {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = RowProc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
    }

    // x, y, w, h: units of the 1920 x 1080 layout.
    inline HWND Make(HWND parent, Kind kind, int id, const wchar_t* text, float x, float y, float w, float h, const wchar_t* help = L"")
    {
        const bool still = kind == Kind::Help || kind == Kind::Note;
        HWND c = CreateWindowExW(0, kClass, text, WS_CHILD | WS_VISIBLE | (still ? 0 : WS_TABSTOP), K(x), K(y), K(x + w) - K(x), K(y + h) - K(y), parent,
                                 reinterpret_cast<HMENU>(intptr_t(id)), GetModuleHandleW(nullptr), nullptr);
        auto* d = new RowData;
        d->kind = kind;
        d->help = help;
        SetWindowLongPtrW(c, GWLP_USERDATA, LONG_PTR(d));
        if (kind == Kind::Help)
            s_help = c;
        return c;
    }
}
