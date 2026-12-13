// Launcher and Setup look, kept from the Splatterhouse recomp until NeverDead gets its own: cracked black stone and blood
// red, after the Splatterhouse icon (dripping red letters on cracked stone) and the game's
// gore. Names below still say "lava" for the accent colour (kept from Fracture).
//
// Plain Win32: dark title bar (DWM), colours for statics / combo lists through
// WM_CTLCOLOR*, buttons, checkboxes and sliders drawn here through
// NM_CUSTOMDRAW, combo boxes in Windows' own dark style, and a banner drawn
// in code (stone, glowing cracks, the title) - nothing from the game.
#pragma once

#include <windows.h>
#include <commctrl.h>
#include <wincodec.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <initializer_list>
#include <string>
#include <vector>

namespace nd::theme
{
    constexpr COLORREF kBg = RGB(13, 11, 11);          // black stone
    constexpr COLORREF kPanel = RGB(27, 22, 22);       // a section's stone
    constexpr COLORREF kEdge = RGB(74, 38, 38);        // borders, slider track (dried blood)
    constexpr COLORREF kHover = RGB(46, 30, 30);
    constexpr COLORREF kText = RGB(236, 228, 224);
    constexpr COLORREF kDim = RGB(150, 134, 132);
    constexpr COLORREF kDisabled = RGB(92, 80, 80);
    constexpr COLORREF kLava = RGB(204, 18, 18);       // blood red (the accent)
    constexpr COLORREF kLavaHot = RGB(240, 58, 48);    // fresh blood, highlights
    constexpr COLORREF kLavaDeep = RGB(96, 4, 4);      // clotted
    constexpr COLORREF kOnLava = RGB(252, 240, 236);   // text on a red button

    inline HBRUSH Brush(COLORREF c)
    {
        static std::vector<std::pair<COLORREF, HBRUSH>> cache;
        for (auto& [colour, brush] : cache)
            if (colour == c)
                return brush;
        HBRUSH b = CreateSolidBrush(c);
        cache.emplace_back(c, b);
        return b;
    }
    inline HBRUSH BgBrush() { return Brush(kBg); }

    inline COLORREF Mix(COLORREF a, COLORREF b, double t)
    {
        t = std::clamp(t, 0.0, 1.0);
        return RGB(int(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t),
                   int(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t),
                   int(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t));
    }

    // ---- Sections: stone panels with an orange heading, painted by the window ----
    struct Section
    {
        HWND parent;
        RECT rect;   // client pixels
        std::wstring title;
    };
    inline std::vector<Section>& Sections()
    {
        static std::vector<Section> s;
        return s;
    }

    inline void AddSection(HWND parent, const RECT& r, const wchar_t* title)
    {
        Sections().push_back({ parent, r, title ? title : L"" });
    }

    // The colour behind a control: a section's stone if it sits in one.
    inline COLORREF BackOf(HWND control)
    {
        HWND parent = GetParent(control);
        RECT r;
        GetWindowRect(control, &r);
        MapWindowPoints(nullptr, parent, reinterpret_cast<POINT*>(&r), 2);
        POINT mid{ (r.left + r.right) / 2, (r.top + r.bottom) / 2 };
        for (const Section& s : Sections())
            if (s.parent == parent && PtInRect(&s.rect, mid))
                return kPanel;
        return kBg;
    }

    // Marks a static as secondary text (status lines).
    inline void SetDim(HWND control) { SetPropW(control, L"frDim", HANDLE(1)); }
    // Marks a static as a title (orange).
    inline void SetAccent(HWND control) { SetPropW(control, L"frAccent", HANDLE(1)); }
    // Marks a push button as the main action (Play, Install): filled with lava.
    inline void SetPrimary(HWND control) { SetPropW(control, L"frPrimary", HANDLE(1)); }

    inline void PaintSections(HWND hwnd, HDC dc, HFONT font, double scale)
    {
        auto S = [&](int v) { return int(v * scale + 0.5); };
        LOGFONTW lf{};
        GetObjectW(font, sizeof(lf), &lf);
        lf.lfWeight = FW_BOLD;
        lf.lfHeight = lf.lfHeight < 0 ? lf.lfHeight : -S(12);
        HFONT bold = CreateFontIndirectW(&lf);
        HGDIOBJ oldFont = SelectObject(dc, bold);
        SetBkMode(dc, TRANSPARENT);
        for (const Section& s : Sections())
        {
            if (s.parent != hwnd)
                continue;
            RECT r = s.rect;
            FillRect(dc, &r, Brush(kPanel));
            // Border, and a lava line along the top that fades out to the right.
            HPEN edge = CreatePen(PS_SOLID, 1, kEdge);
            HGDIOBJ oldPen = SelectObject(dc, edge);
            HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
            Rectangle(dc, r.left, r.top, r.right, r.bottom);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            DeleteObject(edge);
            int width = r.right - r.left;
            for (int x = 0; x < width; x++)
            {
                double t = double(x) / std::max(1, width - 1);
                SetPixelV(dc, r.left + x, r.top, Mix(kLava, kEdge, t * 1.4));
                SetPixelV(dc, r.left + x, r.top + 1, Mix(Mix(kLava, kPanel, 0.55), kPanel, t * 1.4));
            }
            // Heading: small capitals in orange.
            std::wstring upper = s.title;
            for (auto& c : upper)
                c = wchar_t(towupper(c));
            SetTextColor(dc, kLava);
            RECT t{ r.left + S(10), r.top + S(5), r.right - S(8), r.top + S(22) };
            DrawTextW(dc, upper.c_str(), -1, &t, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(dc, oldFont);
        DeleteObject(bold);
    }

    // ---- Window chrome ----
    inline void DarkTitleBar(HWND hwnd)
    {
        using SetAttr = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
        static SetAttr set = [] {
            HMODULE m = LoadLibraryW(L"dwmapi.dll");
            return m ? reinterpret_cast<SetAttr>(reinterpret_cast<void*>(GetProcAddress(m, "DwmSetWindowAttribute")))
                     : nullptr;
        }();
        if (!set)
            return;
        BOOL dark = TRUE;
        set(hwnd, 20, &dark, sizeof(dark));   // DWMWA_USE_IMMERSIVE_DARK_MODE (Windows 10 20H1+)
        set(hwnd, 19, &dark, sizeof(dark));   // the same before 20H1
        COLORREF caption = kBg, border = kLava, text = kText;
        set(hwnd, 35, &caption, sizeof(caption));   // Windows 11: caption colour
        set(hwnd, 34, &border, sizeof(border));     // border colour
        set(hwnd, 36, &text, sizeof(text));         // caption text
    }

    inline void SetTheme(HWND control, const wchar_t* app, const wchar_t* ids)
    {
        using Fn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
        static Fn fn = [] {
            HMODULE m = LoadLibraryW(L"uxtheme.dll");
            return m ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, "SetWindowTheme"))) : nullptr;
        }();
        if (fn)
            fn(control, app, ids);
    }

    // Call on each new control.
    inline void Style(HWND control)
    {
        wchar_t cls[64] = {};
        GetClassNameW(control, cls, 64);
        if (!_wcsicmp(cls, L"ComboBox"))
            SetTheme(control, L"DarkMode_CFD", nullptr);
        else if (!_wcsicmp(cls, WC_LISTVIEWW))
        {
            SetTheme(control, L"DarkMode_Explorer", nullptr);
            ListView_SetBkColor(control, kPanel);
            ListView_SetTextBkColor(control, kPanel);
            ListView_SetTextColor(control, kText);
            if (HWND header = ListView_GetHeader(control))
                SetTheme(header, L"DarkMode_ItemsView", nullptr);
        }
        else if (!_wcsicmp(cls, PROGRESS_CLASSW))
        {
            SetTheme(control, L"", L"");   // the classic bar takes our colours
            SendMessageW(control, PBM_SETBARCOLOR, 0, LPARAM(kLava));
            SendMessageW(control, PBM_SETBKCOLOR, 0, LPARAM(kPanel));
        }
        else if (!_wcsicmp(cls, L"Edit") || !_wcsicmp(cls, L"ScrollBar"))
            SetTheme(control, L"DarkMode_Explorer", nullptr);
    }

    // WM_CTLCOLOR*: light text on the stone behind the control.
    inline bool CtlColor(UINT msg, WPARAM wp, LPARAM lp, LRESULT& out)
    {
        if (msg != WM_CTLCOLORSTATIC && msg != WM_CTLCOLORBTN && msg != WM_CTLCOLOREDIT && msg != WM_CTLCOLORLISTBOX)
            return false;
        HDC dc = HDC(wp);
        HWND control = HWND(lp);
        COLORREF back = msg == WM_CTLCOLORLISTBOX || msg == WM_CTLCOLOREDIT ? kPanel : BackOf(control);
        COLORREF text = !IsWindowEnabled(control)      ? kDisabled
                        : GetPropW(control, L"frAccent") ? kLava
                        : GetPropW(control, L"frDim")    ? kDim
                                                         : kText;
        SetTextColor(dc, text);
        SetBkColor(dc, back);
        SetBkMode(dc, OPAQUE);
        out = LRESULT(Brush(back));
        return true;
    }

    inline void FillGradient(HDC dc, const RECT& r, COLORREF top, COLORREF bottom)
    {
        int h = std::max<int>(1, r.bottom - r.top);
        for (int y = 0; y < h; y++)
        {
            RECT line{ r.left, r.top + y, r.right, r.top + y + 1 };
            FillRect(dc, &line, Brush(Mix(top, bottom, double(y) / std::max(1, h - 1))));
        }
    }

    inline void Frame(HDC dc, const RECT& r, COLORREF c)
    {
        HBRUSH b = Brush(c);
        FrameRect(dc, &r, b);
    }

    inline HFONT BoldOf(HFONT font)
    {
        static HFONT base = nullptr, bold = nullptr;
        if (font != base)
        {
            if (bold)
                DeleteObject(bold);
            LOGFONTW lf{};
            GetObjectW(font, sizeof(lf), &lf);
            lf.lfWeight = FW_BOLD;
            bold = CreateFontIndirectW(&lf);
            base = font;
        }
        return bold;
    }

    inline void DrawPushButton(const NMCUSTOMDRAW& cd, HWND button)
    {
        HDC dc = cd.hdc;
        RECT r = cd.rc;
        bool hot = cd.uItemState & CDIS_HOT, down = cd.uItemState & CDIS_SELECTED,
             focus = cd.uItemState & CDIS_FOCUS, disabled = cd.uItemState & CDIS_DISABLED;
        bool primary = GetPropW(button, L"frPrimary") != nullptr;
        FillRect(dc, &r, Brush(BackOf(button)));
        if (primary && !disabled)
        {
            COLORREF top = down ? kLavaDeep : hot ? RGB(236, 40, 34) : RGB(196, 20, 18);
            COLORREF bottom = down ? RGB(60, 2, 2) : hot ? RGB(140, 8, 8) : RGB(112, 4, 4);
            FillGradient(dc, r, top, bottom);
            Frame(dc, r, hot ? RGB(255, 226, 160) : RGB(120, 30, 0));
        }
        else
        {
            RECT in = r;
            FillRect(dc, &in, Brush(disabled ? kPanel : down ? RGB(70, 38, 18) : hot ? kHover : RGB(38, 34, 31)));
            Frame(dc, r, disabled ? kEdge : (hot || focus) ? kLava : kEdge);
        }
        wchar_t text[128] = {};
        GetWindowTextW(button, text, 128);
        HFONT font = HFONT(SendMessageW(button, WM_GETFONT, 0, 0));
        HGDIOBJ old = SelectObject(dc, primary ? BoldOf(font) : font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, disabled ? kDisabled : primary ? kOnLava : kText);
        RECT t = r;
        if (down)
            OffsetRect(&t, 0, 1);
        DrawTextW(dc, text, -1, &t, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_HIDEPREFIX);
        SelectObject(dc, old);
    }

    inline void DrawCheckBox(const NMCUSTOMDRAW& cd, HWND button, bool radio = false)
    {
        HDC dc = cd.hdc;
        RECT r = cd.rc;
        bool hot = cd.uItemState & CDIS_HOT, focus = cd.uItemState & CDIS_FOCUS,
             disabled = cd.uItemState & CDIS_DISABLED;
        bool checked = SendMessageW(button, BM_GETCHECK, 0, 0) == BST_CHECKED;
        COLORREF back = BackOf(button);
        FillRect(dc, &r, Brush(back));
        int h = r.bottom - r.top;
        int box = std::max(12, std::min(h - 4, int(h * 0.7)));
        RECT b{ r.left + 1, r.top + (h - box) / 2, r.left + 1 + box, r.top + (h - box) / 2 + box };
        if (radio)
        {
            HPEN ring = CreatePen(PS_SOLID, 1, disabled ? kEdge : (hot || focus || checked) ? kLava : kEdge);
            HGDIOBJ oldPen = SelectObject(dc, ring), oldBrush = SelectObject(dc, Brush(RGB(24, 21, 19)));
            Ellipse(dc, b.left, b.top, b.right, b.bottom);
            if (checked)
            {
                int in = std::max(3, box / 4);
                SelectObject(dc, Brush(disabled ? kDisabled : kLava));
                SelectObject(dc, GetStockObject(NULL_PEN));
                Ellipse(dc, b.left + in, b.top + in, b.right - in + 1, b.bottom - in + 1);
            }
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            DeleteObject(ring);
        }
        else if (checked && !disabled)
            FillGradient(dc, b, kLavaHot, kLava);
        else
            FillRect(dc, &b, Brush(RGB(24, 21, 19)));
        if (!radio)
            Frame(dc, b, disabled ? kEdge : (hot || focus || checked) ? kLava : kEdge);
        if (checked && !radio)
        {
            HPEN pen = CreatePen(PS_SOLID, std::max(2, box / 7), disabled ? kDisabled : kOnLava);
            HGDIOBJ oldPen = SelectObject(dc, pen);
            POINT tick[3] = { { b.left + box * 22 / 100, b.top + box * 52 / 100 },
                              { b.left + box * 42 / 100, b.top + box * 72 / 100 },
                              { b.left + box * 78 / 100, b.top + box * 30 / 100 } };
            Polyline(dc, tick, 3);
            SelectObject(dc, oldPen);
            DeleteObject(pen);
        }
        wchar_t text[256] = {};
        GetWindowTextW(button, text, 256);
        HFONT font = HFONT(SendMessageW(button, WM_GETFONT, 0, 0));
        HGDIOBJ old = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, disabled ? kDisabled : hot ? RGB(255, 236, 214) : kText);
        RECT t{ b.right + box / 2, r.top, r.right, r.bottom };
        DrawTextW(dc, text, -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_HIDEPREFIX);
        SelectObject(dc, old);
    }

    inline LRESULT DrawSlider(NMCUSTOMDRAW& cd)
    {
        HWND slider = cd.hdr.hwndFrom;
        if (cd.dwDrawStage == CDDS_PREPAINT)
            return CDRF_NOTIFYITEMDRAW;
        if (cd.dwDrawStage != CDDS_ITEMPREPAINT)
            return CDRF_DODEFAULT;
        HDC dc = cd.hdc;
        bool disabled = !IsWindowEnabled(slider);
        RECT thumb{};
        SendMessageW(slider, TBM_GETTHUMBRECT, 0, LPARAM(&thumb));
        if (cd.dwItemSpec == TBCD_CHANNEL)
        {
            RECT c = cd.rc;
            int mid = (c.top + c.bottom) / 2;
            RECT track{ c.left, mid - 2, c.right, mid + 2 };
            FillRect(dc, &track, Brush(kEdge));
            RECT done{ c.left, mid - 2, (thumb.left + thumb.right) / 2, mid + 2 };
            if (!disabled && done.right > done.left)
                FillGradient(dc, done, kLavaHot, kLava);
            return CDRF_SKIPDEFAULT;
        }
        if (cd.dwItemSpec == TBCD_THUMB)
        {
            RECT t = cd.rc;
            bool hot = cd.uItemState & (CDIS_HOT | CDIS_SELECTED);
            int w = t.right - t.left, h = t.bottom - t.top;
            int size = std::min(w, h) - 2;
            int cx = (t.left + t.right) / 2, cy = (t.top + t.bottom) / 2;
            RECT k{ cx - size / 2, cy - size / 2, cx - size / 2 + size, cy - size / 2 + size };
            HBRUSH fill = Brush(disabled ? kEdge : hot ? kLavaHot : kLava);
            HPEN pen = CreatePen(PS_SOLID, 1, disabled ? kEdge : RGB(255, 214, 150));
            HGDIOBJ oldBrush = SelectObject(dc, fill), oldPen = SelectObject(dc, pen);
            Ellipse(dc, k.left, k.top, k.right, k.bottom);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
            DeleteObject(pen);
            return CDRF_SKIPDEFAULT;
        }
        return CDRF_SKIPDEFAULT;   // no tick marks
    }

    // WM_NOTIFY: buttons, checkboxes and sliders drawn in the theme.
    inline bool Notify(LPARAM lp, LRESULT& out)
    {
        auto* hdr = reinterpret_cast<NMHDR*>(lp);
        if (!hdr || hdr->code != NM_CUSTOMDRAW)
            return false;
        wchar_t cls[64] = {};
        GetClassNameW(hdr->hwndFrom, cls, 64);
        auto& cd = *reinterpret_cast<NMCUSTOMDRAW*>(lp);
        if (!_wcsicmp(cls, TRACKBAR_CLASSW))
        {
            out = DrawSlider(cd);
            return true;
        }
        if (_wcsicmp(cls, L"Button"))
            return false;
        if (cd.dwDrawStage != CDDS_PREPAINT)
        {
            out = CDRF_DODEFAULT;
            return true;
        }
        LONG type = GetWindowLongW(hdr->hwndFrom, GWL_STYLE) & BS_TYPEMASK;
        if (type == BS_PUSHBUTTON || type == BS_DEFPUSHBUTTON)
            DrawPushButton(cd, hdr->hwndFrom);
        else if (type == BS_CHECKBOX || type == BS_AUTOCHECKBOX)
            DrawCheckBox(cd, hdr->hwndFrom);
        else if (type == BS_RADIOBUTTON || type == BS_AUTORADIOBUTTON)
            DrawCheckBox(cd, hdr->hwndFrom, true);
        else
            return false;
        out = CDRF_SKIPDEFAULT;
        return true;
    }

    // ---- Banner: cracked stone, lava in the cracks, the title ----
    namespace detail
    {
        inline uint32_t Hash(int x, int y, uint32_t seed)
        {
            uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u + seed * 2246822519u;
            h = (h ^ (h >> 13)) * 1274126177u;
            return h ^ (h >> 16);
        }
        inline double Noise(double x, double y, uint32_t seed)
        {
            int xi = int(std::floor(x)), yi = int(std::floor(y));
            double fx = x - xi, fy = y - yi;
            auto v = [&](int a, int b) { return (Hash(xi + a, yi + b, seed) & 0xFFFF) / 65535.0; };
            double sx = fx * fx * (3 - 2 * fx), sy = fy * fy * (3 - 2 * fy);
            double top = v(0, 0) + (v(1, 0) - v(0, 0)) * sx, bottom = v(0, 1) + (v(1, 1) - v(0, 1)) * sx;
            return top + (bottom - top) * sy;
        }
        inline double Fbm(double x, double y, uint32_t seed)
        {
            double sum = 0, amp = 0.5, total = 0;
            for (int o = 0; o < 5; o++)
            {
                sum += Noise(x, y, seed + o * 17) * amp;
                total += amp;
                x *= 2.03;
                y *= 2.03;
                amp *= 0.5;
            }
            return sum / total;
        }
        struct Rng
        {
            uint32_t s;
            double Next()
            {
                s ^= s << 13;
                s ^= s >> 17;
                s ^= s << 5;
                return (s & 0xFFFFFF) / double(0x1000000);
            }
        };
        // Box blur, run three times (about a Gaussian).
        inline void Blur(std::vector<float>& a, int w, int h, int radius)
        {
            if (radius < 1)
                return;
            std::vector<float> tmp(a.size());
            for (int pass = 0; pass < 3; pass++)
            {
                for (int y = 0; y < h; y++)
                {
                    double sum = 0;
                    for (int x = -radius; x <= radius; x++)
                        sum += a[y * w + std::clamp(x, 0, w - 1)];
                    for (int x = 0; x < w; x++)
                    {
                        tmp[y * w + x] = float(sum / (2 * radius + 1));
                        sum += a[y * w + std::min(x + radius + 1, w - 1)] - a[y * w + std::max(x - radius, 0)];
                    }
                }
                for (int x = 0; x < w; x++)
                {
                    double sum = 0;
                    for (int y = -radius; y <= radius; y++)
                        sum += tmp[std::clamp(y, 0, h - 1) * w + x];
                    for (int y = 0; y < h; y++)
                    {
                        a[y * w + x] = float(sum / (2 * radius + 1));
                        sum += tmp[std::min(y + radius + 1, h - 1) * w + x] - tmp[std::max(y - radius, 0) * w + x];
                    }
                }
            }
        }
        // White text on black in a w x h grey mask; returns the text's box.
        inline RECT TextMask(std::vector<float>& mask, int w, int h, const wchar_t* text, const wchar_t* const* faces,
                             int height, int weight, int spacing, int x, int y, bool centre)
        {
            BITMAPINFO bi{};
            bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            void* bits = nullptr;
            HDC dc = CreateCompatibleDC(nullptr);
            HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            RECT box{};
            if (!bmp || !bits)
            {
                DeleteDC(dc);
                return box;
            }
            HGDIOBJ oldBmp = SelectObject(dc, bmp);
            HFONT font = nullptr;
            for (int i = 0; faces[i] && !font; i++)
            {
                HFONT f = CreateFontW(-height, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, 0,
                                      ANTIALIASED_QUALITY, 0, faces[i]);
                HGDIOBJ old = SelectObject(dc, f);
                wchar_t got[LF_FACESIZE] = {};
                GetTextFaceW(dc, LF_FACESIZE, got);
                SelectObject(dc, old);
                if (!_wcsicmp(got, faces[i]) || !faces[i + 1])
                    font = f;
                else
                    DeleteObject(f);
            }
            HGDIOBJ oldFont = SelectObject(dc, font);
            SetTextCharacterExtra(dc, spacing);
            SetTextColor(dc, RGB(255, 255, 255));
            SetBkMode(dc, TRANSPARENT);
            SIZE size{};
            GetTextExtentPoint32W(dc, text, int(wcslen(text)), &size);
            TEXTMETRICW tm{};
            GetTextMetricsW(dc, &tm);
            int left = centre ? x - size.cx / 2 : x;
            TextOutW(dc, left, y, text, int(wcslen(text)));
            GdiFlush();
            const uint8_t* p = static_cast<const uint8_t*>(bits);
            for (int i = 0; i < w * h; i++)
                mask[i] = std::max(mask[i], p[i * 4 + 1] / 255.0f);
            box = { left, y + tm.tmInternalLeading, left + size.cx - spacing, y + tm.tmAscent };
            SelectObject(dc, oldFont);
            DeleteObject(font);
            SelectObject(dc, oldBmp);
            DeleteObject(bmp);
            DeleteDC(dc);
            return box;
        }
    }

    // A w x h banner (device pixels); icon drawn at the left if given.
    inline HBITMAP MakeBanner(int w, int h, HICON icon, const wchar_t* subtitle)
    {
        using namespace detail;
        const double k = h / 150.0;   // drawn for 150 px high, scaled
        std::vector<float> r(size_t(w) * h), g(r.size()), b(r.size());

        // Stone: warm dark grey with grain, darker at the edges.
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                double n = Fbm(x / (46.0 * k), y / (46.0 * k), 7);
                double grain = Noise(x / (2.2 * k), y / (2.2 * k), 99) - 0.5;
                double nx = (x - w * 0.5) / (w * 0.62), ny = (y - h * 0.45) / (h * 0.95);
                double vignette = std::clamp(1.0 - (nx * nx + ny * ny) * 0.75, 0.25, 1.0);
                double v = (14 + n * 40 + grain * 9) * vignette;
                size_t i = size_t(y) * w + x;
                r[i] = float(v * 1.08);
                g[i] = float(v * 0.97);
                b[i] = float(v * 0.90);
            }

        // Cracks: branching random walks out from the title, dark blood in them.
        std::vector<float> core(r.size()), heat(r.size());
        Rng rng{ 0x53504C41u };   // "SPLA"
        struct Walker { double x, y, angle, width; int steps; };
        std::vector<Walker> walkers;
        // They start around the title and run outwards, as if it broke the stone.
        const double cx = w * 0.55, cy = h * 0.45;
        for (int i = 0; i < 8; i++)
        {
            double angle = (i / 8.0) * 6.2832 + rng.Next() * 0.6;
            walkers.push_back({ cx + std::cos(angle) * w * 0.27, cy + std::sin(angle) * h * 0.42, angle,
                                (1.3 + rng.Next() * 1.3) * k, int((50 + rng.Next() * 70) * k) });
        }
        auto stamp = [&](double cx, double cy, double width) {
            int rad = int(width + 2);
            for (int y = int(cy) - rad; y <= int(cy) + rad; y++)
                for (int x = int(cx) - rad; x <= int(cx) + rad; x++)
                {
                    if (x < 0 || y < 0 || x >= w || y >= h)
                        continue;
                    double d = std::hypot(x - cx, y - cy);
                    float v = float(std::clamp(width * 0.5 + 0.6 - d, 0.0, 1.0));
                    size_t i = size_t(y) * w + x;
                    core[i] = std::max(core[i], v);
                }
        };
        for (size_t i = 0; i < walkers.size() && i < 60; i++)
        {
            Walker wk = walkers[i];
            for (int s = 0; s < wk.steps; s++)
            {
                wk.angle += (rng.Next() - 0.5) * 0.9;
                // Stamped every half pixel along the step, so the line is solid.
                int sub = std::max(1, int(std::ceil(4.0 * k)));
                double dx = std::cos(wk.angle) * 2.0 * k / sub, dy = std::sin(wk.angle) * 2.0 * k / sub;
                for (int j = 0; j < sub; j++)
                {
                    wk.x += dx;
                    wk.y += dy;
                    stamp(wk.x, wk.y, wk.width);
                }
                wk.width *= 0.993;
                if (wk.x < -10 || wk.y < -10 || wk.x > w + 10 || wk.y > h + 10 || wk.width < 0.35)
                    break;
                if (rng.Next() < 0.025 && walkers.size() < 60)
                    walkers.push_back({ wk.x, wk.y, wk.angle + (rng.Next() < 0.5 ? -1 : 1) * (0.5 + rng.Next() * 0.7),
                                        wk.width * 0.6, int(wk.steps * 0.5) });
            }
        }
        heat = core;
        Blur(heat, w, h, std::max(2, int(5 * k)));
        for (size_t i = 0; i < r.size(); i++)
        {
            double glow = std::min(1.0, heat[i] * 1.8);
            double c = core[i] * 0.85;
            // The stone darkens at the lip of a crack, then the glow and the molten core.
            double lip = std::min(1.0, heat[i] * 6.0) * (1 - c);
            r[i] = float(r[i] * (1 - 0.55 * lip) + glow * 70 + c * 120);
            g[i] = float(g[i] * (1 - 0.55 * lip) + glow * 2 + c * 6);
            b[i] = float(b[i] * (1 - 0.55 * lip) + glow * 2 + c * 6);
        }

        // Title.
        static const wchar_t* const kTitleFaces[] = { L"Bahnschrift SemiBold Condensed", L"Impact", L"Arial Black",
                                                      L"Arial", nullptr };
        std::vector<float> title(r.size(), 0.0f);
        int titleHeight = int(h * 0.50);
        int iconSize = icon ? int(h * 0.62) : 0;
        int titleX = w / 2 + iconSize / 3;
        RECT box = TextMask(title, w, h, L"NEVERDEAD", kTitleFaces, titleHeight, FW_BOLD, int(5 * k), titleX,
                            int(h * 0.12), true);
        // Blood running off the letters: from the lowest inked pixel of some columns,
        // a run that thins as it goes, ending in a drop.
        {
            Rng drip{ 0x44524950u };   // "DRIP"
            int x = std::max(0, int(box.left));
            while (x < std::min(w, int(box.right)))
            {
                int lowest = -1;
                for (int y = std::min(h - 1, int(box.bottom) + 2); y >= int(box.top); y--)
                    if (title[size_t(y) * w + x] > 0.6f) { lowest = y; break; }
                if (lowest >= 0 && drip.Next() < 0.5)
                {
                    double len = (0.1 + drip.Next() * drip.Next() * 0.32) * h;
                    double width = (1.6 + drip.Next() * 2.2) * k;
                    for (int y = lowest; y < std::min(h, int(lowest + len)); y++)
                    {
                        double t = (y - lowest) / len;
                        double half = width * (1 - 0.45 * t);
                        for (int xx = int(x - half - 1); xx <= int(x + half + 1); xx++)
                            if (xx >= 0 && xx < w)
                            {
                                float v = float(std::clamp(half + 0.5 - std::abs(xx - double(x)), 0.0, 1.0));
                                size_t i = size_t(y) * w + xx;
                                title[i] = std::max(title[i], v);
                            }
                    }
                    double r0 = width * 1.15, cyd = lowest + len;
                    for (int y = int(cyd - r0 - 1); y <= int(cyd + r0 + 1); y++)
                        for (int xx = int(x - r0 - 1); xx <= int(x + r0 + 1); xx++)
                            if (xx >= 0 && xx < w && y >= 0 && y < h)
                            {
                                float v = float(std::clamp(r0 + 0.5 - std::hypot(xx - double(x), y - cyd), 0.0, 1.0));
                                size_t i = size_t(y) * w + xx;
                                title[i] = std::max(title[i], v);
                            }
                    x += int((10 + drip.Next() * 26) * k);
                }
                else
                    x += int(std::max(1.0, 3 * k));
            }
        }
        std::vector<float> glow = title, edge = title;
        Blur(glow, w, h, std::max(3, int(10 * k)));
        Blur(edge, w, h, std::max(1, int(1.5 * k)));
        int top = box.top, bottom = std::max(box.bottom, box.top + 1);
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
            {
                size_t i = size_t(y) * w + x;
                // Shadow / dark rim, then the outer glow.
                double rim = std::clamp(edge[i] * 1.8 - title[i], 0.0, 1.0);
                r[i] = float(r[i] * (1 - 0.7 * rim) + glow[i] * 90);
                g[i] = float(g[i] * (1 - 0.7 * rim) + glow[i] * 4);
                b[i] = float(b[i] * (1 - 0.7 * rim) + glow[i] * 4);
                if (title[i] <= 0)
                    continue;
                // Fill: wet blood, a glossy highlight near the top, darkening downwards
                // (the drips are darkest).
                double t = std::clamp(double(y - top) / std::max(1, bottom - top), 0.0, 1.6);
                double grain = (Fbm(x / (6.0 * k), y / (6.0 * k), 31) - 0.5) * 18;
                double fr = 218 - std::min(t, 1.0) * 70 - std::max(0.0, t - 1.0) * 90;
                double fg = 22 - std::min(t, 1.0) * 14;
                double fb = 18 - std::min(t, 1.0) * 12;
                double gloss = std::exp(-std::pow((t - 0.16) / 0.07, 2)) * 0.55;
                fr += (255 - fr) * gloss;
                fg += (150 - fg) * gloss;
                fb += (140 - fb) * gloss;
                // Cracks run through the letters too.
                // Cracks show faintly through the letters.
                double crack = std::min(1.0, core[i] * 0.7 + heat[i] * 0.2);
                fr = fr * (1 - 0.4 * crack) + 40 * crack;
                fg = fg * (1 - 0.4 * crack) + 4 * crack;
                fb = fb * (1 - 0.4 * crack) + 4 * crack;
                double a = title[i];
                r[i] = float(r[i] * (1 - a) + (fr + grain) * a);
                g[i] = float(g[i] * (1 - a) + (fg + grain * 0.6) * a);
                b[i] = float(b[i] * (1 - a) + fb * a);
            }

        // Blood line along the bottom edge, brightest in the middle.
        for (int y = h - std::max(2, int(3 * k)); y < h; y++)
            for (int x = 0; x < w; x++)
            {
                double t = 1 - std::abs(x - w * 0.5) / (w * 0.5);
                size_t i = size_t(y) * w + x;
                r[i] = float(r[i] * (1 - t) + 210 * t);
                g[i] = float(g[i] * (1 - t) + 16 * t);
                b[i] = float(b[i] * (1 - t) + 14 * t);
            }

        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!bmp || !bits)
            return bmp;
        auto* p = static_cast<uint8_t*>(bits);
        for (size_t i = 0; i < r.size(); i++)
        {
            p[i * 4 + 0] = uint8_t(std::clamp(b[i], 0.0f, 255.0f));
            p[i * 4 + 1] = uint8_t(std::clamp(g[i], 0.0f, 255.0f));
            p[i * 4 + 2] = uint8_t(std::clamp(r[i], 0.0f, 255.0f));
            p[i * 4 + 3] = 255;
        }

        HDC dc = CreateCompatibleDC(nullptr);
        HGDIOBJ old = SelectObject(dc, bmp);
        if (icon)
            DrawIconEx(dc, int(h * 0.16), (h - iconSize) / 2, icon, iconSize, iconSize, 0, nullptr, DI_NORMAL);
        if (subtitle && *subtitle)
        {
            HFONT font = CreateFontW(-int(h * 0.105), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, 0,
                                     CLEARTYPE_QUALITY, 0, L"Segoe UI");
            HGDIOBJ oldFont = SelectObject(dc, font);
            SetTextCharacterExtra(dc, int(6 * k));
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(222, 208, 194));
            SIZE size{};
            GetTextExtentPoint32W(dc, subtitle, int(wcslen(subtitle)), &size);
            int x = box.right - size.cx + int(6 * k);
            TextOutW(dc, std::max(0, x), box.bottom + int(h * 0.05), subtitle, int(wcslen(subtitle)));
            SelectObject(dc, oldFont);
            DeleteObject(font);
        }
        SelectObject(dc, old);
        DeleteDC(dc);
        return bmp;
    }

    // The window's client area as a PNG (PrintWindow, then WIC).
    inline bool SaveSnapshot(HWND hwnd, const wchar_t* file)
    {
        RECT rc;
        GetClientRect(hwnd, &rc);
        int w = rc.right, h = rc.bottom;
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC screen = GetDC(hwnd);
        HDC mem = CreateCompatibleDC(screen);
        HBITMAP bmp = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mem, bmp);
        bool ok = PrintWindow(hwnd, mem, 1 | 2);   // PW_CLIENTONLY | PW_RENDERFULLCONTENT
        GdiFlush();
        SelectObject(mem, old);
        DeleteDC(mem);
        ReleaseDC(hwnd, screen);
        if (ok && bits)
            for (int i = 0; i < w * h; i++)
                static_cast<uint8_t*>(bits)[i * 4 + 3] = 255;
        IWICImagingFactory* wic = nullptr;
        IWICStream* stream = nullptr;
        IWICBitmapEncoder* encoder = nullptr;
        IWICBitmapFrameEncode* frame = nullptr;
        WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
        ok = ok && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
             SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(file, GENERIC_WRITE)) &&
             SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
             SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache)) &&
             SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
             SUCCEEDED(frame->SetSize(w, h)) && SUCCEEDED(frame->SetPixelFormat(&format)) &&
             SUCCEEDED(frame->WritePixels(h, w * 4, w * h * 4, static_cast<BYTE*>(bits))) && SUCCEEDED(frame->Commit()) &&
             SUCCEEDED(encoder->Commit());
        for (IUnknown* u : std::initializer_list<IUnknown*>{ frame, encoder, stream, wic })
            if (u)
                u->Release();
        DeleteObject(bmp);
        return ok;
    }

}
