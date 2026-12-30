// NeverDead Launcher: a small settings window that edits neverdead.ini (the same file the
// in-game F1 overlay uses) and starts NeverDeadRecomp.exe. Painted like the F1 menu
// (blood_ui.h); plain Win32, no dependencies. Keys it doesn't know are kept as they are.
#ifndef UNICODE
#define UNICODE
#endif
#define NOMINMAX
#include "nd_version.h"
#include "effects.h"
#include "keybinds.h"
#include "gpu_info.h"
#include "maintenance.h"
#include "theme.h"
#include "ink_ui.h"
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <commctrl.h>
#include <shellapi.h>
#include <winhttp.h>
#include <xinput.h>
#include <mmsystem.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "pad.h"   // needs the standard headers and NOMINMAX from above

namespace fs = std::filesystem;

namespace
{
    // ---- neverdead.ini: the lines as they are, values updated in place ----
    struct Ini
    {
        std::vector<std::string> lines;
        std::map<std::string, std::string> values;

        static std::string Trim(const std::string& s)
        {
            size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
            return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
        }

        void Load(const fs::path& path)
        {
            std::ifstream in(path);
            std::string line;
            while (std::getline(in, line))
            {
                lines.push_back(line);
                std::string t = Trim(line);
                size_t eq = t.find('=');
                if (t.empty() || t[0] == '#' || eq == std::string::npos)
                    continue;
                values[Trim(t.substr(0, eq))] = Trim(t.substr(eq + 1));
            }
        }

        std::string GetString(const std::string& key, const std::string& fallback) const
        {
            auto it = values.find(key);
            return it == values.end() || it->second.empty() ? fallback : it->second;
        }

        int Get(const std::string& key, int fallback) const
        {
            auto it = values.find(key);
            return it == values.end() || it->second.empty() ? fallback : std::atoi(it->second.c_str());
        }

        void Set(const std::string& key, int value) { SetString(key, std::to_string(value)); }

        void SetString(const std::string& key, const std::string& v)
        {
            values[key] = v;
            for (auto& line : lines)
            {
                std::string t = Trim(line);
                size_t eq = t.find('=');
                if (!t.empty() && t[0] != '#' && eq != std::string::npos && Trim(t.substr(0, eq)) == key)
                {
                    line = key + " = " + v;
                    return;
                }
            }
            lines.push_back(key + " = " + v);
        }

        bool Save(const fs::path& path) const
        {
            std::ofstream out(path, std::ios::trunc);
            if (!out)
                return false;
            if (lines.empty())
                out << "# NeverDead Recomp options (F1, or Back + Start on a controller, opens the settings overlay in game)\n";
            for (auto& line : lines)
                out << line << "\n";
            return bool(out);
        }
    };

    // ---- Controls ----
    enum : int
    {
        kFps = 100, kResolution, kFullscreen, kShowFps,
        kFilter, kSharpness, kSharpnessValue, kAntialiasing,
        kMouseAim, kSensitivity, kSensitivityValue, kInvertY, kNativeLook,
        kShaderCache, kVideoMode, kPopups, kSkipIntro, kAniso, kSaveBackups, kBrightness, kBrightnessValue, kContrast, kContrastValue, kGamma, kGammaValue, kSaturation, kSaturationValue, kFov, kFovValue, kAsyncShaders, kShaderPreload, kLanguage,
        kScreenFilter, kFilterStrength, kFilterStrengthValue, kRememberWindow,
        kStatus, kPlay, kSaves, kClearShaders, kKeyboard,
        kVsync, kCheckUpdates, kReportBug, kUpdateText, kPrompts,
        kMonitor, kPadTest, kAchievements, kUltrawide, kRenderPath, kHandheld, kVibration, kNoLimbLoss, kToughness, kInfiniteHealth, kNoDamage, kInfiniteAmmo,
        kHelp, kTabFirst,   // the sections, in order
        kMenuOpenSaves = 500, kMenuBackup, kMenuImportZip, kMenuImportFolder, kMenuClearShaders, kMenuFreeSpace,
        kEffectFirst = 600,                    // one slider per effect (effects.h)
        kKeyFirst = 300,                       // one combo per keybinds action (its first key)
        kKeysOk = kKeyFirst + nd::keybinds::kActionCount, kKeysReset, kKeysCancel,
        kKey2First = 350,                      // ... and its second key
        kMouseFirst = 400,                     // one combo per mouse button
    };

    HWND s_window = nullptr, s_keysWindow = nullptr;
    HFONT s_font = nullptr;
    double s_scale = 1.0;
    fs::path s_dir, s_iniPath, s_gameDir, s_hddDir;
    Ini s_ini;

    // 0 = match the monitor; a rate from neverdead.ini that isn't listed gets its own item.
    std::vector<int> s_fpsValues = { 30, 40, 60, 120, 144, 165, 240, 360, 0 };

    // Percent: 200 = half the damage. A value from neverdead.ini that isn't listed gets its own item.
    std::vector<int> s_toughValues = { 100, 150, 200, 300, 400 };

    int S(int v) { return int(v * s_scale + 0.5); }

    HWND s_parent = nullptr;   // where Make() puts controls (the main window or the keyboard window)

    HWND Make(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id)
    {
        HWND h_ = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), s_parent,
                                  reinterpret_cast<HMENU>(intptr_t(id)), GetModuleHandleW(nullptr), nullptr);
        SendMessageW(h_, WM_SETFONT, WPARAM(s_font), TRUE);
        nd::theme::Style(h_);
        return h_;
    }

    HWND Item(int id) { return GetDlgItem(s_window, id); }
    HWND KeyItem(int id) { return GetDlgItem(s_keysWindow, id); }

    std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

    // ---- Keyboard bindings window ----
    // Each action gets two lists of the key names. A name the lists don't have is
    // shown as an extra item, and keys past the second (neverdead.ini can list
    // more) are kept here, so both survive unchanged.
    std::vector<std::string> s_moreKeys[nd::keybinds::kActionCount];

    void SelectKeyIn(HWND c, const std::string& value)
    {
        SendMessageW(c, CB_RESETCONTENT, 0, 0);
        SendMessageW(c, CB_ADDSTRING, 0, LPARAM(L"NONE"));
        int sel = 0;
        for (int k = 0; k < nd::keybinds::kKeyCount; k++)
        {
            SendMessageW(c, CB_ADDSTRING, 0, LPARAM(Wide(nd::keybinds::kKeys[k].name).c_str()));
            if (value == nd::keybinds::kKeys[k].name)
                sel = k + 1;
        }
        if (sel == 0 && value != "NONE" && !value.empty())
        {
            SendMessageW(c, CB_ADDSTRING, 0, LPARAM(Wide(value).c_str()));
            sel = nd::keybinds::kKeyCount + 1;
        }
        SendMessageW(c, CB_SETCURSEL, WPARAM(sel), 0);
    }

    void SelectKey(int action, const std::string& value)
    {
        std::vector<std::string> names = nd::keybinds::Names(value);
        SelectKeyIn(KeyItem(kKeyFirst + action), names.size() > 0 ? names[0] : "NONE");
        SelectKeyIn(KeyItem(kKey2First + action), names.size() > 1 ? names[1] : "NONE");
        s_moreKeys[action].assign(names.begin() + std::min<size_t>(names.size(), 2), names.end());
    }

    std::string SelectedKeyIn(HWND c)
    {
        int sel = int(SendMessageW(c, CB_GETCURSEL, 0, 0));
        wchar_t text[64] = {};
        if (sel >= 0)
            SendMessageW(c, CB_GETLBTEXT, WPARAM(sel), LPARAM(text));
        std::string out;
        for (wchar_t* p = text; *p; p++)
            out += char(*p);
        return out.empty() ? "NONE" : out;
    }

    std::string SelectedKey(int action)   // "Q, F"
    {
        std::string all = SelectedKeyIn(KeyItem(kKeyFirst + action)) + "," + SelectedKeyIn(KeyItem(kKey2First + action));
        for (auto& name : s_moreKeys[action])
            all += "," + name;
        return nd::keybinds::Join(nd::keybinds::Names(all));
    }

    // Mouse button combos: the controller button each one presses.
    void SelectMouse(int button, const std::string& value)
    {
        HWND c = KeyItem(kMouseFirst + button);
        SendMessageW(c, CB_RESETCONTENT, 0, 0);
        int sel = 0;
        for (int i = 0; i < nd::keybinds::kPadChoiceCount; i++)
        {
            SendMessageW(c, CB_ADDSTRING, 0, LPARAM(Wide(nd::keybinds::kPadChoices[i].label).c_str()));
            if (value == nd::keybinds::kPadChoices[i].name)
                sel = i;
        }
        SendMessageW(c, CB_SETCURSEL, WPARAM(sel), 0);
    }

    std::string SelectedMouse(int button)
    {
        int sel = int(SendMessageW(KeyItem(kMouseFirst + button), CB_GETCURSEL, 0, 0));
        return sel >= 0 && sel < nd::keybinds::kPadChoiceCount ? nd::keybinds::kPadChoices[sel].name : "NONE";
    }

    void CloseKeys()
    {
        if (!s_keysWindow)
            return;
        EnableWindow(s_window, TRUE);
        DestroyWindow(s_keysWindow);
        s_keysWindow = nullptr;
        SetForegroundWindow(s_window);
    }

    LRESULT CALLBACK KeysProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_COMMAND:
            switch (LOWORD(wp))
            {
            case kKeysOk:
                for (int i = 0; i < nd::keybinds::kActionCount; i++)
                    s_ini.SetString(std::string("key_") + nd::keybinds::kActions[i].id, SelectedKey(i));
                for (int b = 0; b < 5; b++)
                    s_ini.SetString(nd::keybinds::kMouseButtons[b].id, SelectedMouse(b));
                CloseKeys();
                return 0;
            case kKeysReset:
                for (int i = 0; i < nd::keybinds::kActionCount; i++)
                    SelectKey(i, nd::keybinds::kActions[i].fallback);
                for (int b = 0; b < 5; b++)
                    SelectMouse(b, nd::keybinds::kMouseButtons[b].fallback);
                return 0;
            case kKeysCancel:
            case IDCANCEL:
                CloseKeys();
                return 0;
            }
            break;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLOREDIT:
        {
            LRESULT r = 0;
            nd::theme::CtlColor(msg, wp, lp, r);
            return r;
        }
        case WM_NOTIFY:
        {
            LRESULT r = 0;
            if (nd::theme::Notify(lp, r))
                return r;
            break;
        }
        case WM_CLOSE:
            CloseKeys();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void OpenKeys()
    {
        if (s_keysWindow)
            return;
        constexpr int kRows = (nd::keybinds::kActionCount + 1) / 2;
        constexpr int kMouseRows = 3;   // five mouse buttons, two per row, under a heading
        RECT rc{ 0, 0, S(720), S(kRows * 30 + 64 + 28 + kMouseRows * 30) };
        DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
        AdjustWindowRect(&rc, style, FALSE);
        RECT owner;
        GetWindowRect(s_window, &owner);
        int w = rc.right - rc.left, h = rc.bottom - rc.top;
        s_keysWindow = CreateWindowExW(WS_EX_DLGMODALFRAME, L"NeverDeadLauncherKeys", L"Keyboard and mouse bindings", style,
                                       (owner.left + owner.right - w) / 2, (owner.top + owner.bottom - h) / 2, w, h,
                                       s_window, nullptr, GetModuleHandleW(nullptr), nullptr);
        nd::theme::DarkTitleBar(s_keysWindow);
        s_parent = s_keysWindow;
        for (int i = 0; i < nd::keybinds::kActionCount; i++)
        {
            int x = (i % 2) * 354 + 12, y = (i / 2) * 30 + 12;
            Make(L"STATIC", Wide(nd::keybinds::kActions[i].label).c_str(), SS_LEFT, x, y + 3, 120, 18, 0);
            Make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, x + 124, y, 104, 300, kKeyFirst + i);
            Make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, x + 234, y, 104, 300, kKey2First + i);
            std::string key = std::string("key_") + nd::keybinds::kActions[i].id;
            SelectKey(i, s_ini.GetString(key, nd::keybinds::kActions[i].fallback));
        }
        int my = kRows * 30 + 18;
        Make(L"STATIC", L"Mouse buttons (each presses a controller button)", SS_LEFT, 12, my, 400, 18, 0);
        for (int b = 0; b < 5; b++)
        {
            int x = (b % 2) * 354 + 12, y = my + 24 + (b / 2) * 30;
            Make(L"STATIC", Wide(nd::keybinds::kMouseButtons[b].label).c_str(), SS_LEFT, x, y + 3, 120, 18, 0);
            Make(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, x + 124, y, 214, 300, kMouseFirst + b);
            SelectMouse(b, s_ini.GetString(nd::keybinds::kMouseButtons[b].id, nd::keybinds::kMouseButtons[b].fallback));
        }
        int by = my + 24 + kMouseRows * 30 + 4;
        Make(L"BUTTON", L"Reset to defaults", BS_PUSHBUTTON | WS_TABSTOP, 12, by, 140, 28, kKeysReset);
        Make(L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, 496, by, 100, 28, kKeysOk);
        Make(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, 606, by, 100, 28, kKeysCancel);
        s_parent = s_window;
        EnableWindow(s_window, FALSE);
        ShowWindow(s_keysWindow, SW_SHOW);
    }

    // ---- The options, a section at a time (ink_ui.h paints them) ----
    struct Section { const wchar_t* name; const wchar_t* help; std::vector<HWND> rows; };
    std::vector<Section> s_sections;
    int s_section = 0;

    void AddSection(const wchar_t* name, const wchar_t* help)
    {
        HWND tab = nd::ui::Make(s_window, nd::ui::Kind::Tab, kTabFirst + int(s_sections.size()), name, 24, 262 + 64 * float(s_sections.size()), 306, 60, help);
        (void)tab;
        s_sections.push_back({ name, help, {} });
    }
    HWND AddRow(nd::ui::Kind kind, int id, const wchar_t* label, const wchar_t* help)
    {
        auto& rows = s_sections.back().rows;
        HWND h = nd::ui::Make(s_window, kind, id, label, nd::ui::kRowX, nd::ui::kRowY + nd::ui::kRowH * float(rows.size()), nd::ui::kRowW, nd::ui::kRowH, help);
        rows.push_back(h);
        return h;
    }
    HWND Combo(int id, const wchar_t* label, std::initializer_list<const wchar_t*> items, int selected, const wchar_t* help)
    {
        HWND c = AddRow(nd::ui::Kind::List, id, label, help);
        for (auto* item : items)
            SendMessageW(c, CB_ADDSTRING, 0, LPARAM(item));
        SendMessageW(c, CB_SETCURSEL, WPARAM(selected), 0);
        return c;
    }
    void Check(int id, const wchar_t* label, bool on, const wchar_t* help)
    {
        SendMessageW(AddRow(nd::ui::Kind::Check, id, label, help), BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    void Slider(int id, const wchar_t* label, int lo, int hi, int value, const wchar_t* suffix, const wchar_t* help)
    {
        HWND t = AddRow(nd::ui::Kind::Slider, id, label, help);
        nd::ui::Data(t)->suffix = suffix;
        SendMessageW(t, TBM_SETRANGE, TRUE, MAKELPARAM(lo, hi));
        SendMessageW(t, TBM_SETPOS, TRUE, value);
    }
    void Button(int id, const wchar_t* label, const wchar_t* button, const wchar_t* help)
    {
        nd::ui::Data(AddRow(nd::ui::Kind::Button, id, label, help))->button = button;
    }

    // Opens a section: its name on the band of paint and its options.
    void ShowSection(int pick)
    {
        using namespace nd::ui;
        s_section = std::clamp(pick, 0, int(s_sections.size()) - 1);
        const Section& open = s_sections[size_t(s_section)];
        s_sectionHelp = open.help;
        SendMessageW(s_window, WM_SETREDRAW, FALSE, 0);
        PaintTitle(open.name, open.help);
        for (size_t i = 0; i < s_sections.size(); i++)
        {
            Data(Item(kTabFirst + int(i)))->on = int(i) == s_section;
            for (HWND row : s_sections[i].rows)
                ShowWindow(row, int(i) == s_section ? SW_SHOWNA : SW_HIDE);
        }
        SendMessageW(s_window, WM_SETREDRAW, TRUE, 0);
        if (s_help)
            SetWindowTextW(s_help, s_sectionHelp.c_str());
        RedrawWindow(s_window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE);
    }

    // game/extracted above the launcher's folder (as NeverDeadRecomp.exe looks for it).
    fs::path FindGame()
    {
        std::error_code ec;
        for (fs::path dir = s_dir; !dir.empty(); dir = dir.parent_path())
        {
            if (fs::exists(dir / "game" / "extracted" / "default.xex", ec))
                return dir / "game" / "extracted";
            if (dir == dir.parent_path())
                break;
        }
        return {};
    }

    // ---- The picture ----
    // The picture at the right: launcher_banner.png / .jpg next to the launcher
    // (put your own there if you like), otherwise the game's own dashboard
    // background, read from your disc (game\extracted\nxeart) when the launcher
    // starts. Nothing of the game is stored with the launcher.
    std::vector<uint8_t> ReadAll(const fs::path& path)
    {
        std::ifstream f(path, std::ios::binary);
        return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }

    // nxebg.jpg from the disc's NXE art package (an STFS package whose file
    // table and files are in consecutive 4 KB blocks).
    std::vector<uint8_t> DashboardBackground()
    {
        if (s_gameDir.empty())
            return {};
        std::vector<uint8_t> d = ReadAll(s_gameDir / "nxeart");
        if (d.size() < 0x10000 || (std::memcmp(d.data(), "PIRS", 4) && std::memcmp(d.data(), "LIVE", 4) &&
                                   std::memcmp(d.data(), "CON ", 4)))
            return {};
        static const char kName[] = "nxebg.jpg";
        for (size_t entry = 0x1000; entry + 0x40 <= d.size(); entry += 0x40)
        {
            if (std::memcmp(&d[entry], kName, sizeof(kName)))
                continue;
            size_t table = entry & ~size_t(0xFFF);   // the file table is block 0
            size_t block = d[entry + 0x2F] | (d[entry + 0x30] << 8) | (d[entry + 0x31] << 16);
            size_t size = (size_t(d[entry + 0x34]) << 24) | (d[entry + 0x35] << 16) | (d[entry + 0x36] << 8) |
                          d[entry + 0x37];
            size_t start = table + block * 0x1000;
            if (size < 4 || start + size > d.size() || d[start] != 0xFF || d[start + 1] != 0xD8 ||
                d[start + size - 2] != 0xFF || d[start + size - 1] != 0xD9)
                return {};   // not stored in one piece: no banner rather than a broken one
            return std::vector<uint8_t>(d.begin() + start, d.begin() + start + size);
        }
        return {};
    }

    // Decodes an image, crops it to the space's shape (from the top, or the middle for
    // your own picture) and scales it to width x height pixels. focus: which part of a
    // wide picture is kept, 0 the left edge .. 1 the right.
    HBITMAP DecodeBanner(const std::vector<uint8_t>& data, bool fromTop, double focus, int width, int height)
    {
        IWICImagingFactory* wic = nullptr;
        if (data.empty() || FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                                    IID_PPV_ARGS(&wic))))
            return nullptr;
        HBITMAP result = nullptr;
        IWICStream* stream = nullptr;
        IWICBitmapDecoder* decoder = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* converter = nullptr;
        IWICBitmapClipper* clipper = nullptr;
        IWICBitmapScaler* scaler = nullptr;
        UINT w = 0, h = 0;
        if (SUCCEEDED(wic->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(data.data()), DWORD(data.size()))) &&
            SUCCEEDED(wic->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) &&
            SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w && h &&
            SUCCEEDED(wic->CreateFormatConverter(&converter)) &&
            SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr,
                                            0.0, WICBitmapPaletteTypeCustom)))
        {
            // Largest part of the image with the banner's shape.
            WICRect crop{ 0, 0, INT(w), INT(h) };
            if (uint64_t(w) * height > uint64_t(h) * width)
            {
                crop.Width = INT(uint64_t(h) * width / height);
                crop.X = std::clamp(INT(w * focus) - crop.Width / 2, 0, INT(w) - crop.Width);
            }
            else
            {
                crop.Height = INT(uint64_t(w) * height / width);
                crop.Y = fromTop ? 0 : (INT(h) - crop.Height) / 2;
            }
            std::vector<uint8_t> pixels(size_t(width) * height * 4);
            if (SUCCEEDED(wic->CreateBitmapClipper(&clipper)) && SUCCEEDED(clipper->Initialize(converter, &crop)) &&
                SUCCEEDED(wic->CreateBitmapScaler(&scaler)) &&
                // 4 = high-quality cubic (Windows 10; not in every SDK's headers).
                (SUCCEEDED(scaler->Initialize(clipper, width, height, WICBitmapInterpolationMode(4))) ||
                 SUCCEEDED(scaler->Initialize(clipper, width, height, WICBitmapInterpolationModeFant))) &&
                SUCCEEDED(scaler->CopyPixels(nullptr, width * 4, UINT(pixels.size()), pixels.data())))
            {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
                bi.bmiHeader.biWidth = width;
                bi.bmiHeader.biHeight = -height;   // top-down
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                bi.bmiHeader.biCompression = BI_RGB;
                void* bits = nullptr;
                result = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                if (result && bits)
                    std::memcpy(bits, pixels.data(), pixels.size());
            }
        }
        for (IUnknown* u : std::initializer_list<IUnknown*>{ scaler, clipper, converter, frame, decoder, stream, wic })
            if (u)
                u->Release();
        return result;
    }

    void PaintBackground()
    {
        const int w = nd::ui::K(nd::ui::kArtW), h = nd::ui::K(nd::ui::kArtH);
        HBITMAP art = nullptr;
        for (const char* name : { "launcher_banner.png", "launcher_banner.jpg", "launcher_banner.jpeg" })
            if (!art && fs::exists(s_dir / name))
                art = DecodeBanner(ReadAll(s_dir / name), false, 0.44, w, h);
        if (!art)
            art = DecodeBanner(DashboardBackground(), true, 0.5, w, h);
        nd::ui::PaintWall(art);   // without a picture: ink
        if (art)
            DeleteObject(art);
    }

    std::wstring s_padGuide;   // what the controller's buttons do, while one is connected

    void UpdateStatus()
    {
        std::wstring text;
        if (!fs::exists(s_dir / "NeverDeadRecomp.exe"))
            text = L"NeverDeadRecomp.exe is missing - the launcher must be next to it.";
        else if (s_gameDir.empty())
            text = L"Game files not found: put your extracted disc in game\\extracted (with default.xex).";
        else if (!s_padGuide.empty())
            text = s_padGuide;
        else
            text = L"Game files: " + s_gameDir.wstring();
        SetWindowTextW(Item(kStatus), text.c_str());
        EnableWindow(Item(kPlay), fs::exists(s_dir / "NeverDeadRecomp.exe") && !s_gameDir.empty());
    }

    bool Checked(int id) { return SendMessageW(Item(id), BM_GETCHECK, 0, 0) == BST_CHECKED; }
    int Selected(int id) { return int(SendMessageW(Item(id), CB_GETCURSEL, 0, 0)); }
    int Pos(int id) { return int(SendMessageW(Item(id), TBM_GETPOS, 0, 0)); }

    std::string ChosenMonitor(int sel);

    void SaveSettings()
    {
        int fps = Selected(kFps);
        s_ini.Set("fps", s_fpsValues[fps < 0 ? 0 : size_t(fps)]);
        s_ini.Set("resolution_scale", Selected(kResolution) + 1);
        s_ini.Set("fullscreen", Checked(kFullscreen));
        s_ini.Set("show_fps", Checked(kShowFps));
        s_ini.Set("filter", Selected(kFilter));
        s_ini.Set("sharpness", Pos(kSharpness));
        s_ini.Set("antialiasing", Selected(kAntialiasing));
        s_ini.Set("vsync", Checked(kVsync));
        s_ini.Set("mouse_aim", Checked(kMouseAim));
        s_ini.Set("mouse_sensitivity", Pos(kSensitivity));
        s_ini.Set("brightness", Pos(kBrightness));
        s_ini.Set("contrast", Pos(kContrast));
        s_ini.Set("gamma", Pos(kGamma));
        s_ini.Set("saturation", Pos(kSaturation));
        s_ini.Set("screen_filter", Selected(kScreenFilter));
        s_ini.Set("screen_filter_strength", Pos(kFilterStrength));
        s_ini.Set("remember_window", Checked(kRememberWindow));
        s_ini.Set("ultrawide", Selected(kUltrawide));
        for (int i = 0; i < nd::effects::kCount; i++)
            s_ini.Set(nd::effects::kEffects[i].key, (Pos(kEffectFirst + i) + nd::effects::kStep / 2) / nd::effects::kStep * nd::effects::kStep);
        s_ini.Set("rov_path", Selected(kRenderPath) == 1);
        s_ini.Set("vibration", Checked(kVibration));
        s_ini.Set("no_limb_loss", Checked(kNoLimbLoss));
        s_ini.Set("infinite_health", Checked(kInfiniteHealth));
        s_ini.Set("god_mode", Checked(kNoDamage));
        s_ini.Set("infinite_ammo", Checked(kInfiniteAmmo));
        if (int sel = Selected(kToughness); sel >= 0 && sel < int(s_toughValues.size()))
            s_ini.Set("toughness", s_toughValues[size_t(sel)]);
        s_ini.Set("field_of_view", Pos(kFov));
        s_ini.Set("button_prompts", Selected(kPrompts));
        s_ini.Set("mouse_invert_y", Checked(kInvertY));
        s_ini.Set("mouse_native", Checked(kNativeLook));
        s_ini.Set("shader_cache", Checked(kShaderCache));
        s_ini.Set("achievement_popups", Checked(kPopups));
        s_ini.Set("skip_intro", Checked(kSkipIntro));
        s_ini.Set("anisotropic_filtering", Checked(kAniso));
        s_ini.Set("save_backups", Checked(kSaveBackups));
        s_ini.Set("async_shaders", Checked(kAsyncShaders));
        s_ini.Set("shader_preload", Checked(kShaderPreload));
        {
            static const int kLanguageIds[] = { 0, 1, 3, 4, 5, 6 };
            int pick = Selected(kLanguage);
            s_ini.Set("language", kLanguageIds[pick >= 0 && pick < 6 ? pick : 0]);
        }
        s_ini.SetString("monitor", ChosenMonitor(Selected(kMonitor)));
        if (!s_ini.Save(s_iniPath))
            MessageBoxW(s_window, L"Could not save neverdead.ini.", L"NeverDead Launcher", MB_ICONERROR);
    }

    void Play()
    {
        SaveSettings();
        std::wstring exe = (s_dir / "NeverDeadRecomp.exe").wstring();
        std::wstring cmd = L"\"" + exe + L"\"";
        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, s_dir.c_str(), &si, &pi))
        {
            MessageBoxW(s_window, L"Could not start NeverDeadRecomp.exe.", L"NeverDead Launcher", MB_ICONERROR);
            return;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        DestroyWindow(s_window);
    }

    // ---- Saves: back up and import ----
    // The saves are game\hdd\content\4B4E081F\00000001 (NeverDead's save
    // packages, e.g. PROFILE.PRF, each a folder plus a .name file), the
    // achievements game\hdd\achievements.ini. Xenia keeps the same
    // 4B4E081F\00000001 folder under content\<profile id>.
    fs::path SaveFolder() { return s_hddDir / L"content" / L"4B4E081F" / L"00000001"; }

    bool SameName(const fs::path& p, const wchar_t* name) { return _wcsicmp(p.filename().c_str(), name) == 0; }

    // NeverDead's save folder: 4B4E081F\00000001 with something in it.
    bool IsSaveDir(const fs::path& dir)
    {
        std::error_code ec;
        return SameName(dir, L"00000001") && SameName(dir.parent_path(), L"4B4E081F") && fs::is_directory(dir, ec) &&
               !fs::is_empty(dir, ec);
    }

    // PowerShell's Compress-Archive / Expand-Archive, hidden; true when it worked.
    bool PowerShell(const std::wstring& script)
    {
        std::wstring cmd = L"powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"" + script + L"\"";
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, s_dir.c_str(), &si,
                            &pi))
            return false;
        WaitForSingleObject(pi.hProcess, 120000);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return code == 0;
    }

    std::wstring Stamp()
    {
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t text[32];
        std::swprintf(text, 32, L"%04d-%02d-%02d_%02d-%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
        return text;
    }

    // Zips the saves (content folder) and achievements.ini to `zip`.
    bool BackupTo(const fs::path& zip)
    {
        std::error_code ec;
        std::vector<std::wstring> parts;
        if (fs::exists(s_hddDir / L"content", ec))
            parts.push_back(L"'" + (s_hddDir / L"content").wstring() + L"'");
        if (fs::exists(s_hddDir / L"achievements.ini", ec))
            parts.push_back(L"'" + (s_hddDir / L"achievements.ini").wstring() + L"'");
        if (parts.empty())
            return false;
        std::wstring list;
        for (auto& p : parts)
            list += (list.empty() ? L"" : L",") + p;
        fs::create_directories(zip.parent_path(), ec);
        return PowerShell(L"Compress-Archive -Force -Path " + list + L" -DestinationPath '" + zip.wstring() + L"'") &&
               fs::exists(zip, ec);
    }

    bool HaveSaves()
    {
        std::error_code ec;
        return fs::exists(SaveFolder(), ec) && !fs::is_empty(SaveFolder(), ec);
    }

    void BackupSaves()
    {
        if (!HaveSaves())
        {
            MessageBoxW(s_window, L"There are no saves yet.", L"NeverDead Launcher", MB_ICONINFORMATION);
            return;
        }
        wchar_t file[MAX_PATH] = {};
        std::wstring name = L"NeverDead-saves-" + Stamp() + L".zip";
        wcsncpy(file, name.c_str(), MAX_PATH - 1);
        wchar_t docs[MAX_PATH] = {};
        SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, 0, docs);
        OPENFILENAMEW ofn{ sizeof(ofn) };
        ofn.hwndOwner = s_window;
        ofn.lpstrFilter = L"Zip files (*.zip)\0*.zip\0";
        ofn.lpstrFile = file;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrInitialDir = docs;
        ofn.lpstrDefExt = L"zip";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
        if (!GetSaveFileNameW(&ofn))
            return;
        if (BackupTo(file))
        {
            std::wstring select = L"/select,\"" + std::wstring(file) + L"\"";
            ShellExecuteW(s_window, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
            MessageBoxW(s_window, (L"Saves and achievements backed up to\n" + std::wstring(file)).c_str(), L"NeverDead Launcher",
                        MB_ICONINFORMATION);
        }
        else
            MessageBoxW(s_window, L"Couldn't make the backup.", L"NeverDead Launcher", MB_ICONWARNING);
    }

    // The folder holding the saves in `dir`: the parent of the first save folder
    // found (our backups, Xenia's content folder), searched up to 8 levels down.
    fs::path FindSaveFiles(const fs::path& dir)
    {
        std::error_code ec;
        if (IsSaveDir(dir))
            return dir;
        for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
             it != end; it.increment(ec))
        {
            if (it.depth() > 8)
            {
                it.disable_recursion_pending();
                continue;
            }
            if (it->is_directory(ec) && IsSaveDir(it->path()))
                return it->path();
        }
        return {};
    }

    void ImportSaves(bool fromZip)
    {
        fs::path source;
        if (fromZip)
        {
            wchar_t file[MAX_PATH] = {};
            OPENFILENAMEW ofn{ sizeof(ofn) };
            ofn.hwndOwner = s_window;
            ofn.lpstrFilter = L"Save backups (*.zip)\0*.zip\0";
            ofn.lpstrFile = file;
            ofn.nMaxFile = MAX_PATH;
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
            if (!GetOpenFileNameW(&ofn))
                return;
            source = file;
        }
        else
        {
            IFileOpenDialog* dlg = nullptr;
            if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_IFileOpenDialog,
                                        reinterpret_cast<void**>(&dlg))))
                return;
            DWORD opts = 0;
            dlg->GetOptions(&opts);
            dlg->SetOptions(opts | FOS_PICKFOLDERS);
            dlg->SetTitle(L"The folder with your NeverDead saves (a save folder, or one above it, e.g. Xenia's content folder)");
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->Show(s_window)) && SUCCEEDED(dlg->GetResult(&item)))
            {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)))
                {
                    source = path;
                    CoTaskMemFree(path);
                }
                item->Release();
            }
            dlg->Release();
            if (source.empty())
                return;
        }

        std::error_code ec;
        fs::path temp;
        fs::path from = source;
        if (fromZip)
        {
            wchar_t tmp[MAX_PATH];
            GetTempPathW(MAX_PATH, tmp);
            temp = fs::path(tmp) / (L"neverdead-save-import-" + Stamp());
            fs::remove_all(temp, ec);
            if (!PowerShell(L"Expand-Archive -Force -Path '" + source.wstring() + L"' -DestinationPath '" + temp.wstring() + L"'"))
            {
                MessageBoxW(s_window, L"Couldn't open that zip.", L"NeverDead Launcher", MB_ICONWARNING);
                return;
            }
            from = temp;
        }
        fs::path saves = FindSaveFiles(from);
        if (saves.empty())
        {
            fs::remove_all(temp, ec);
            MessageBoxW(s_window,
                        L"No NeverDead saves found there (a 4B4E081F\\00000001 folder).",
                        L"NeverDead Launcher", MB_ICONWARNING);
            return;
        }
        // Our own backup also has achievements.ini at its top.
        fs::path achievements = from / L"achievements.ini";
        bool withAchievements = fromZip && fs::exists(achievements, ec);
        if (MessageBoxW(s_window,
                        (L"Import the saves from\n" + saves.wstring() + L"?\n\nYour current saves" +
                         std::wstring(withAchievements ? L" and achievements" : L"") +
                         L" are replaced. They're backed up first to game\\hdd\\save-backups. Close the game before "
                         L"importing.")
                            .c_str(),
                        L"NeverDead Launcher", MB_YESNO | MB_ICONQUESTION) != IDYES)
        {
            fs::remove_all(temp, ec);
            return;
        }
        if (HaveSaves() && !BackupTo(s_hddDir / L"save-backups" / (L"before-import-" + Stamp() + L".zip")))
        {
            fs::remove_all(temp, ec);
            MessageBoxW(s_window, L"Couldn't back up the current saves, so nothing was imported.", L"NeverDead Launcher",
                        MB_ICONWARNING);
            return;
        }
        fs::path target = SaveFolder();
        fs::remove_all(target, ec);
        fs::create_directories(target, ec);
        fs::copy(saves, target, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        bool ok = !ec;
        if (ok && withAchievements)
            fs::copy_file(achievements, s_hddDir / L"achievements.ini", fs::copy_options::overwrite_existing, ec);
        fs::remove_all(temp, ec);
        MessageBoxW(s_window, ok ? L"Saves imported." : L"Some files couldn't be copied (is the game running?).",
                    L"NeverDead Launcher", ok ? MB_ICONINFORMATION : MB_ICONWARNING);
    }

    // ---- Free up space: what only building needed (launcher/maintenance.h) ----
    void FreeSpace()
    {
        fs::path repo = s_dir.parent_path().parent_path();   // <repo>\build\runtime
        std::error_code ec;
        std::vector<nd::maintenance::Part> parts;
        if (fs::exists(repo / L".git", ec) || fs::exists(repo / L"CMakeLists.txt", ec))
        {
            parts.push_back(nd::maintenance::Leftovers(repo));
            parts.push_back(nd::maintenance::Tools(repo));
        }
        parts.push_back(nd::maintenance::Captures(s_dir));
        uint64_t total = 0;
        std::wstring list;
        for (auto& p : parts)
            if (p.bytes)
            {
                total += p.bytes;
                list += L"  \u2022 " + p.what + L": " + nd::maintenance::Size(p.bytes) + L"\n";
            }
        if (!total)
        {
            MessageBoxW(s_window, L"Nothing to clean up.", L"NeverDead Launcher", MB_ICONINFORMATION);
            return;
        }
        if (MessageBoxW(s_window,
                        (L"Delete these?\n\n" + list + L"\nThat frees " + nd::maintenance::Size(total) +
                         L". The game keeps working, and your saves and settings stay. The next update downloads the "
                         L"tools again and rebuilds from scratch, so it takes as long as the first install.")
                            .c_str(),
                        L"NeverDead Launcher - free up space", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return;
        bool ok = true;
        for (auto& p : parts)
            ok &= nd::maintenance::Delete(p);
        MessageBoxW(s_window, ok ? (L"Freed " + nd::maintenance::Size(total) + L".").c_str()
                                 : L"Some files couldn't be deleted (is something using them?).",
                    L"NeverDead Launcher", ok ? MB_ICONINFORMATION : MB_ICONWARNING);
    }

    // A small menu under a button.
    int ButtonMenu(int buttonId, std::initializer_list<std::pair<int, const wchar_t*>> items)
    {
        std::vector<nd::ui::MenuItem> list;
        for (auto& [id, text] : items)
            list.push_back({ id, text ? text : L"", false });
        return nd::ui::PickFrom(s_window, list, nd::ui::BelowValue(Item(buttonId)), TPM_CENTERALIGN);
    }

    void OpenSaves()
    {
        std::error_code ec;
        fs::create_directories(s_hddDir, ec);
        ShellExecuteW(s_window, L"open", s_hddDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void ClearShaders()
    {
        fs::path dir = s_hddDir / "shaders";
        std::error_code ec;
        if (!fs::exists(dir, ec))
        {
            MessageBoxW(s_window, L"The shader cache is already empty.", L"NeverDead Launcher", MB_ICONINFORMATION);
            return;
        }
        if (MessageBoxW(s_window,
                        L"Delete the shader cache?\n\nIt is rebuilt as you play; effects stutter once more the "
                        L"first time they appear.",
                        L"NeverDead Launcher", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return;
        fs::remove_all(dir, ec);
        MessageBoxW(s_window, ec ? L"Some files could not be deleted (is the game running?)." : L"Shader cache cleared.",
                    L"NeverDead Launcher", ec ? MB_ICONWARNING : MB_ICONINFORMATION);
    }

    // ---- Update check: the latest release on GitHub vs. this build ----
    constexpr UINT kUpdateResult = WM_APP + 1;   // lParam: new std::wstring*

    std::string HttpsGet(const wchar_t* host, const wchar_t* path)
    {
        std::string body;
        HINTERNET session = WinHttpOpen(L"NeverDead-Launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                        WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session)
            return body;
        WinHttpSetTimeouts(session, 5000, 5000, 5000, 5000);
        HINTERNET connect = WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
        HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                                         WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                    : nullptr;
        if (request && WinHttpSendRequest(request, L"Accept: application/vnd.github+json\r\n", DWORD(-1), nullptr, 0,
                                          0, 0) &&
            WinHttpReceiveResponse(request, nullptr))
        {
            DWORD size = 0;
            while (WinHttpQueryDataAvailable(request, &size) && size)
            {
                std::string chunk(size, '\0');
                DWORD read = 0;
                if (!WinHttpReadData(request, chunk.data(), size, &read) || !read)
                    break;
                body.append(chunk.data(), read);
            }
        }
        if (request)
            WinHttpCloseHandle(request);
        if (connect)
            WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return body;
    }

    // "0.1.0" -> {0, 1, 0}
    std::vector<int> VersionNumbers(const std::string& v)
    {
        std::vector<int> out;
        int n = -1;
        for (char c : v)
        {
            if (c >= '0' && c <= '9')
                n = (n < 0 ? 0 : n * 10) + (c - '0');
            else if (c == '.' && n >= 0)
            {
                out.push_back(n);
                n = -1;
            }
            else if (n >= 0 || !out.empty())
                break;
        }
        if (n >= 0)
            out.push_back(n);
        return out;
    }

    std::atomic<bool> s_updateAvailable{ false };

    // Update now: Setup (built with the launcher) updates the source to the
    // latest release and rebuilds. It runs from a copy, since the build replaces
    // the programs in this folder, and the launcher closes so its exe can be replaced.
    void UpdateNow()
    {
        fs::path repo = s_dir.parent_path().parent_path();   // <repo>\build\runtime
        fs::path setup = s_dir / L"NeverDeadSetup.exe";
        std::error_code ec;
        if (!fs::exists(repo / L".git", ec) || !fs::exists(setup, ec))
        {
            MessageBoxW(s_window,
                        L"This copy can't update itself (it isn't a built source folder with NeverDeadSetup.exe). Download "
                        L"NeverDeadSetup.exe from the GitHub releases page and run it.",
                        L"NeverDead Launcher", MB_ICONINFORMATION);
            ShellExecuteW(s_window, L"open", L"https://github.com/zonehammer/neverdead-recomp/releases/latest", nullptr,
                          nullptr, SW_SHOWNORMAL);
            return;
        }
        if (MessageBoxW(s_window,
                        L"Update to the latest version?\n\nThe launcher closes, Setup downloads the new code and "
                        L"rebuilds (a few minutes, longer if the tools have to be downloaded again), then the launcher "
                        L"opens again. Your saves and settings stay. Close the game first.",
                        L"NeverDead Launcher", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return;
        SaveSettings();
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        fs::path copy = fs::path(tmp) / L"NeverDeadSetup-update.exe";
        fs::copy_file(setup, copy, fs::copy_options::overwrite_existing, ec);
        std::wstring cmd = L"\"" + copy.wstring() + L"\" --update \"" + repo.parent_path().wstring() + L"\"";
        STARTUPINFOW si{ sizeof(si) };
        PROCESS_INFORMATION pi{};
        if (ec || !CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, tmp, &si, &pi))
        {
            MessageBoxW(s_window, L"Couldn't start Setup for the update.", L"NeverDead Launcher", MB_ICONWARNING);
            return;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        DestroyWindow(s_window);
    }

    void CheckForUpdates()
    {
        if (s_updateAvailable)
        {
            UpdateNow();
            return;
        }
        SetWindowTextW(Item(kUpdateText), L"Checking...");
        EnableWindow(Item(kCheckUpdates), FALSE);
        std::thread([] {
            std::string json = HttpsGet(L"api.github.com", L"/repos/zonehammer/neverdead-recomp/releases/latest");
            std::wstring* text = new std::wstring;
            size_t at = json.find("\"tag_name\"");
            size_t q1 = at == std::string::npos ? at : json.find('"', json.find(':', at) + 1);
            size_t q2 = q1 == std::string::npos ? q1 : json.find('"', q1 + 1);
            if (q2 == std::string::npos)
                *text = json.find("\"Not Found\"") != std::string::npos ? L"No release published yet."
                                                                          : L"Couldn't reach GitHub (offline?).";
            else
            {
                std::string tag = json.substr(q1 + 1, q2 - q1 - 1);
                std::vector<int> latest = VersionNumbers(tag), mine = VersionNumbers(ND_VERSION);
                std::wstring wtag(tag.begin(), tag.end());
                if (latest > mine)
                {
                    *text = L"Version " + wtag + L" is out: press Update now to get it (it rebuilds; 2-30 minutes).";
                    s_updateAvailable = true;
                }
                else
                    *text = L"Up to date (latest release " + wtag + L").";
            }
            PostMessageW(s_window, kUpdateResult, 0, LPARAM(text));
        }).detach();
    }

    // ---- Bug report: neverdead.log, neverdead.ini, xenia_gpu.log and system info in a zip ----
    std::wstring RegString(const wchar_t* key, const wchar_t* value)
    {
        wchar_t buf[256] = {};
        DWORD size = sizeof(buf);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS)
            return buf;
        return L"?";
    }

    void ReportBug()
    {
        std::error_code ec;
        fs::path dir = s_dir / L"bug-report";
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        for (const wchar_t* name : { L"neverdead.log", L"neverdead.ini", L"xenia_gpu.log", L"profile.txt" })
            if (fs::exists(s_dir / name, ec))
                fs::copy_file(s_dir / name, dir / name, fs::copy_options::overwrite_existing, ec);
        {
            std::wofstream info(dir / L"system.txt");
            info << L"NeverDead Recomp " << std::wstring(ND_VERSION, ND_VERSION + std::strlen(ND_VERSION)) << L"\n";
            const wchar_t* nt = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
            info << L"Windows: " << RegString(nt, L"ProductName") << L" " << RegString(nt, L"DisplayVersion")
                 << L" build " << RegString(nt, L"CurrentBuild") << L"\n";
            info << L"CPU: " << RegString(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString")
                 << L"\n";
            DISPLAY_DEVICEW dev{ sizeof(dev) };
            for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dev, 0); i++)
                if (dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)
                    info << L"GPU: " << dev.DeviceString << L"\n";
            MEMORYSTATUSEX mem{ sizeof(mem) };
            GlobalMemoryStatusEx(&mem);
            info << L"RAM: " << (mem.ullTotalPhys >> 20) << L" MB\n";
            info << L"Screen: " << GetSystemMetrics(SM_CXSCREEN) << L"x" << GetSystemMetrics(SM_CYSCREEN) << L"\n";
        }
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t name[64];
        std::swprintf(name, 64, L"NeverDead-bug-report-%04d%02d%02d-%02d%02d.zip", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
        fs::path zip = s_dir / name;
        std::wstring cmd = L"powershell -NoProfile -NonInteractive -Command \"Compress-Archive -Force -Path '" +
                           (dir / L"*").wstring() + L"' -DestinationPath '" + zip.wstring() + L"'\"";
        STARTUPINFOW si{ sizeof(si) };
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        bool ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                                 s_dir.c_str(), &si, &pi);
        if (ok)
        {
            WaitForSingleObject(pi.hProcess, 30000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        if (!ok || !fs::exists(zip, ec))
        {
            MessageBoxW(s_window, (L"Couldn't make the zip. The files are in:\n" + dir.wstring()).c_str(),
                        L"NeverDead Launcher", MB_ICONWARNING);
            ShellExecuteW(s_window, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
        fs::remove_all(dir, ec);
        std::wstring select = L"/select,\"" + zip.wstring() + L"\"";
        ShellExecuteW(s_window, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
        if (MessageBoxW(s_window,
                        (std::wstring(L"Saved ") + name +
                         L" (logs, settings and system info - nothing else).\n\nOpen the GitHub issue page to "
                         L"report the bug? Attach the zip and describe what happened.")
                            .c_str(),
                        L"NeverDead Launcher", MB_YESNO | MB_ICONINFORMATION) == IDYES)
            ShellExecuteW(s_window, L"open", L"https://github.com/zonehammer/neverdead-recomp/issues/new", nullptr, nullptr,
                          SW_SHOWNORMAL);
    }

    // ---- Monitor choice (neverdead.ini monitor = \\.\DISPLAYn; empty = the main display) ----
    std::vector<std::wstring> s_monitors;   // device names, in the combo's order after "Main display"

    void FillMonitors(HWND combo, const std::string& chosen)
    {
        struct Ctx { HWND combo; const std::string* chosen; int sel; };
        Ctx c{ combo, &chosen, 0 };
        SendMessageW(combo, CB_ADDSTRING, 0, LPARAM(L"Main display"));
        s_monitors.clear();
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(p);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (!GetMonitorInfoW(m, &info)) return TRUE;
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode);
            std::wstring name = info.szDevice;
            std::wstring shortName = name.substr(name.find_last_of(L'\\') + 1);   // DISPLAY2
            wchar_t text[160];
            std::swprintf(text, 160, L"%ls: %ldx%ld, %lu Hz%ls", shortName.c_str(), info.rcMonitor.right - info.rcMonitor.left,
                          info.rcMonitor.bottom - info.rcMonitor.top, mode.dmDisplayFrequency,
                          (info.dwFlags & MONITORINFOF_PRIMARY) ? L" (main)" : L"");
            SendMessageW(c->combo, CB_ADDSTRING, 0, LPARAM(text));
            s_monitors.push_back(name);
            std::wstring want(c->chosen->begin(), c->chosen->end());
            if (!want.empty() && _wcsicmp(want.c_str(), name.c_str()) == 0)
                c->sel = int(s_monitors.size());
            return TRUE;
        }, reinterpret_cast<LPARAM>(&c));
        SendMessageW(combo, CB_SETCURSEL, WPARAM(c.sel), 0);
    }

    std::string ChosenMonitor(int sel)
    {
        if (sel <= 0 || size_t(sel) > s_monitors.size()) return {};
        const std::wstring& w = s_monitors[size_t(sel) - 1];
        return std::string(w.begin(), w.end());   // \\.\DISPLAYn: ASCII
    }

    // ---- Small tool windows: achievements, controller test ----
    HWND s_toolWindow = nullptr;

    HWND OpenTool(const wchar_t* cls, const wchar_t* title, int w, int h)
    {
        if (s_toolWindow)
            DestroyWindow(s_toolWindow);
        RECT rc{ 0, 0, S(w), S(h) };
        DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
        AdjustWindowRect(&rc, style, FALSE);
        RECT owner;
        GetWindowRect(s_window, &owner);
        int ww = rc.right - rc.left, hh = rc.bottom - rc.top;
        s_toolWindow = CreateWindowExW(0, cls, title, style, (owner.left + owner.right - ww) / 2,
                                       (owner.top + owner.bottom - hh) / 2, ww, hh, s_window, nullptr,
                                       GetModuleHandleW(nullptr), nullptr);
        nd::theme::DarkTitleBar(s_toolWindow);
        return s_toolWindow;
    }

    std::wstring FromUtf8(const std::string& s)
    {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
        std::wstring w(size_t(std::max(n, 0)), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
        return w;
    }

    // The game writes <hdd>/achievements_list.txt (tab-separated: id, gamerscore,
    // unlocked, unlock time, secret, name, description).
    void OpenAchievements()
    {
        std::ifstream in(s_hddDir / "achievements_list.txt");
        if (!in)
        {
            MessageBoxW(s_window, L"No achievements list yet: start the game once and it is written.", L"NeverDead Launcher",
                        MB_ICONINFORMATION);
            return;
        }
        struct Row { std::wstring name, desc, when; int points; bool unlocked; };
        std::vector<Row> rows;
        int got = 0, total = 0, pts = 0, totalPts = 0;
        std::string line;
        while (std::getline(in, line))
        {
            if (line.empty() || line[0] == '#') continue;
            std::vector<std::string> f;
            size_t a = 0;
            for (size_t b; (b = line.find('\t', a)) != std::string::npos; a = b + 1)
                f.push_back(line.substr(a, b - a));
            f.push_back(line.substr(a));
            if (f.size() < 7) continue;
            Row r;
            r.points = std::atoi(f[1].c_str());
            r.unlocked = f[2] == "1";
            r.name = FromUtf8(f[5]);
            r.desc = FromUtf8(f[6]);
            if (!f[6].empty() && f[6].back() == '\r') r.desc.pop_back();
            unsigned long long t = std::strtoull(f[3].c_str(), nullptr, 10);
            if (r.unlocked && t)
            {
                // A FILETIME (100 ns since 1601) or a Unix time.
                FILETIME ft;
                ULARGE_INTEGER u;
                u.QuadPart = t > 100000000000ull ? t : t * 10000000ull + 116444736000000000ull;
                ft.dwLowDateTime = u.LowPart;
                ft.dwHighDateTime = u.HighPart;
                SYSTEMTIME st, local;
                FileTimeToSystemTime(&ft, &st);
                SystemTimeToTzSpecificLocalTime(nullptr, &st, &local);
                wchar_t d[64];
                std::swprintf(d, 64, L"%04d-%02d-%02d", local.wYear, local.wMonth, local.wDay);
                r.when = d;
            }
            else if (r.unlocked)
                r.when = L"yes";
            total++;
            totalPts += r.points;
            if (r.unlocked) { got++; pts += r.points; }
            rows.push_back(std::move(r));
        }
        std::stable_sort(rows.begin(), rows.end(), [](const Row& x, const Row& y) { return x.unlocked > y.unlocked; });
        wchar_t title[128];
        std::swprintf(title, 128, L"Achievements: %d of %d, %d of %d G", got, total, pts, totalPts);
        HWND w = OpenTool(L"NeverDeadLauncherTool", title, 640, 420);
        HWND list = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_NOSORTHEADER,
                                    S(8), S(8), S(624), S(404), w, nullptr, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(list, WM_SETFONT, WPARAM(s_font), TRUE);
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT);
        nd::theme::Style(list);
        const struct { const wchar_t* name; int width; } cols[] = {
            { L"Achievement", 170 }, { L"Description", 300 }, { L"G", 40 }, { L"Unlocked", 90 },
        };
        for (int i = 0; i < 4; i++)
        {
            LVCOLUMNW c{};
            c.mask = LVCF_TEXT | LVCF_WIDTH;
            c.pszText = const_cast<wchar_t*>(cols[i].name);
            c.cx = S(cols[i].width);
            ListView_InsertColumn(list, i, &c);
        }
        for (size_t i = 0; i < rows.size(); i++)
        {
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = int(i);
            item.pszText = rows[i].name.data();
            ListView_InsertItem(list, &item);
            ListView_SetItemText(list, int(i), 1, rows[i].desc.data());
            std::wstring p = std::to_wstring(rows[i].points);
            ListView_SetItemText(list, int(i), 2, p.data());
            ListView_SetItemText(list, int(i), 3, rows[i].when.data());
        }
        ShowWindow(w, SW_SHOW);
    }

    // Controller test: XInput pads (Xbox and compatible) and other game
    // controllers (DirectInput / WinMM: PlayStation pads and the like), live.
    typedef DWORD(WINAPI* XInputGetStateFn)(DWORD, XINPUT_STATE*);
    XInputGetStateFn s_xinput = nullptr;
    constexpr UINT_PTR kPadTimer = 1;
    constexpr int kPadText = 900;

    std::wstring PadReport()
    {
        std::wstring out;
        bool any = false;
        if (s_xinput)
            for (DWORD i = 0; i < 4; i++)
            {
                XINPUT_STATE st{};
                if (s_xinput(i, &st) != ERROR_SUCCESS) continue;
                any = true;
                const XINPUT_GAMEPAD& g = st.Gamepad;
                static const struct { WORD bit; const wchar_t* name; } buttons[] = {
                    { XINPUT_GAMEPAD_A, L"A" }, { XINPUT_GAMEPAD_B, L"B" }, { XINPUT_GAMEPAD_X, L"X" },
                    { XINPUT_GAMEPAD_Y, L"Y" }, { XINPUT_GAMEPAD_LEFT_SHOULDER, L"LB" },
                    { XINPUT_GAMEPAD_RIGHT_SHOULDER, L"RB" }, { XINPUT_GAMEPAD_BACK, L"Back" },
                    { XINPUT_GAMEPAD_START, L"Start" }, { XINPUT_GAMEPAD_LEFT_THUMB, L"L-stick" },
                    { XINPUT_GAMEPAD_RIGHT_THUMB, L"R-stick" }, { XINPUT_GAMEPAD_DPAD_UP, L"Up" },
                    { XINPUT_GAMEPAD_DPAD_DOWN, L"Down" }, { XINPUT_GAMEPAD_DPAD_LEFT, L"Left" },
                    { XINPUT_GAMEPAD_DPAD_RIGHT, L"Right" },
                };
                std::wstring pressed;
                for (auto& b : buttons)
                    if (g.wButtons & b.bit) pressed += std::wstring(pressed.empty() ? L"" : L" ") + b.name;
                wchar_t line[400];
                std::swprintf(line, 400,
                              L"Xbox controller %lu\r\n   Left stick %+5.2f %+5.2f    Right stick %+5.2f %+5.2f\r\n"
                              L"   Triggers  LT %3d%%  RT %3d%%\r\n   Buttons: %ls\r\n\r\n",
                              i + 1, g.sThumbLX / 32767.0, g.sThumbLY / 32767.0, g.sThumbRX / 32767.0,
                              g.sThumbRY / 32767.0, g.bLeftTrigger * 100 / 255, g.bRightTrigger * 100 / 255,
                              pressed.empty() ? L"-" : pressed.c_str());
                out += line;
            }
        // Other controllers (WinMM also lists XInput pads: skip ones with the XInput name).
        UINT n = joyGetNumDevs();
        for (UINT i = 0; i < n && i < 16; i++)
        {
            JOYINFOEX ji{ sizeof(ji) };
            ji.dwFlags = JOY_RETURNALL;
            if (joyGetPosEx(i, &ji) != JOYERR_NOERROR) continue;
            JOYCAPSW caps{};
            joyGetDevCapsW(i, &caps, sizeof(caps));
            std::wstring name = caps.szPname;
            if (name.find(L"XINPUT") != std::wstring::npos || name.find(L"Xbox") != std::wstring::npos) continue;
            any = true;
            std::wstring pressed;
            for (int b = 0; b < 32; b++)
                if (ji.dwButtons & (1u << b)) pressed += (pressed.empty() ? L"" : L" ") + std::to_wstring(b + 1);
            auto axis = [](DWORD v, UINT lo, UINT hi) { return hi > lo ? (int(v) - int(lo)) * 2.0 / (hi - lo) - 1.0 : 0.0; };
            wchar_t line[400];
            std::swprintf(line, 400,
                          L"%ls (game controller %u)\r\n   Axes X %+5.2f  Y %+5.2f  Z %+5.2f  R %+5.2f\r\n"
                          L"   Buttons: %ls\r\n\r\n",
                          name.empty() ? L"Controller" : name.c_str(), i + 1, axis(ji.dwXpos, caps.wXmin, caps.wXmax),
                          axis(ji.dwYpos, caps.wYmin, caps.wYmax), axis(ji.dwZpos, caps.wZmin, caps.wZmax),
                          axis(ji.dwRpos, caps.wRmin, caps.wRmax), pressed.empty() ? L"-" : pressed.c_str());
            out += line;
        }
        if (!any)
            out = L"No controller found. Connect one (USB or Bluetooth) - it shows up here within a second.";
        else
            out += L"The game reads PlayStation and other controllers through SDL, with the Xbox layout.";
        return out;
    }

    LRESULT CALLBACK ToolProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_TIMER:
            if (wp == kPadTimer)
            {
                std::wstring text = PadReport();
                wchar_t old[2048] = {};
                GetDlgItemTextW(hwnd, kPadText, old, 2048);
                if (text != old)
                    SetDlgItemTextW(hwnd, kPadText, text.c_str());
            }
            return 0;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
        case WM_CTLCOLORLISTBOX:
        case WM_CTLCOLOREDIT:
        {
            LRESULT r = 0;
            nd::theme::CtlColor(msg, wp, lp, r);
            return r;
        }
        case WM_NOTIFY:
        {
            LRESULT r = 0;
            if (nd::theme::Notify(lp, r))
                return r;
            break;
        }
        case WM_DESTROY:
            KillTimer(hwnd, kPadTimer);
            if (hwnd == s_toolWindow) s_toolWindow = nullptr;
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void OpenPadTest()
    {
        if (!s_xinput)
            if (HMODULE x = LoadLibraryW(L"xinput1_4.dll"); x || (x = LoadLibraryW(L"xinput9_1_0.dll")))
                s_xinput = reinterpret_cast<XInputGetStateFn>(reinterpret_cast<void*>(GetProcAddress(x, "XInputGetState")));
        HWND w = OpenTool(L"NeverDeadLauncherTool", L"Controller test", 460, 300);
        HWND t = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, S(12), S(10), S(436), S(280), w,
                                 reinterpret_cast<HMENU>(intptr_t(kPadText)), GetModuleHandleW(nullptr), nullptr);
        HFONT mono = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY,
                                 FIXED_PITCH, L"Consolas");
        SendMessageW(t, WM_SETFONT, WPARAM(mono), TRUE);
        SetWindowTextW(t, PadReport().c_str());
        SetTimer(w, kPadTimer, 50, nullptr);
        ShowWindow(w, SW_SHOW);
    }

    void BuildControls()
    {
        const Ini& ini = s_ini;
        auto clampIni = [&](const char* key, int def, int lo, int hi) {
            return std::min(std::max(ini.Get(key, def), lo), hi);
        };
        using nd::ui::Kind;
        AddSection(L"General", L"Language, button prompts and saves.");
        {
            static const int kLanguageIds[] = { 0, 1, 3, 4, 5, 6 };
            int lang = ini.Get("language", 0), pick = 0;
            for (int i = 0; i < 6; i++)
                if (kLanguageIds[i] == lang)
                    pick = i;
            Combo(kLanguage, L"Language", { L"Automatic (Windows)", L"English", L"Deutsch", L"Français", L"Español", L"Italiano" }, pick,
                  L"Text and speech.");
        }
        Combo(kPrompts, L"Button prompts", { L"Automatic", L"Xbox", L"PlayStation", L"Keyboard / mouse" }, clampIni("button_prompts", 0, 0, 3),
              L"Automatic: keyboard and mouse with no controller connected at startup, PlayStation symbols with a PlayStation controller, Xbox otherwise.");
        Check(kShowFps, L"FPS counter", ini.Get("show_fps", 0) != 0, L"Shows the frame rate while you play.");
        Check(kSkipIntro, L"Skip intro movies", ini.Get("skip_intro", 1) != 0, L"Straight to the title screen at startup (no logo and legal movies).");
        Check(kPopups, L"Achievement pop-ups", ini.Get("achievement_popups", 1) != 0, L"Shows a pop-up when you unlock an achievement.");
        Check(kSaveBackups, L"Back up saves at start", ini.Get("save_backups", 1) != 0,
              L"Each start copies the saves and achievements to game\\hdd\\save-backups; the last 10 are kept.");
        Button(kSaves, L"Saves", L"Manage", L"Open the saves folder, back your saves up, or import them from a backup, Xenia or another PC.");
        Button(kClearShaders, L"Clean up", L"Choose", L"Free up disk space, or clear the shader cache.");

        AddSection(L"Display", L"Window, resolution and field of view.");
        FillMonitors(AddRow(Kind::List, kMonitor, L"Monitor", L"The screen the game opens on."), ini.GetString("monitor", ""));
        Check(kFullscreen, L"Borderless fullscreen", ini.Get("fullscreen", 0) != 0, L"Fills the screen. F11 does the same in the game.");
        Check(kRememberWindow, L"Remember window", ini.Get("remember_window", 1) != 0, L"The window reopens at the size and position you left it.");
        Combo(kResolution, L"Resolution", { L"720p (original)", L"1440p", L"2160p (4K)" }, clampIni("resolution_scale", 1, 1, 3) - 1,
              L"The game renders at this resolution.");
        Combo(kUltrawide, L"Picture shape", { L"16:9 (original)", L"Automatic", L"21:9", L"32:9" }, clampIni("ultrawide", 1, 0, 3),
              L"Wider screens see more at the sides. Menus stay in the middle.");
        Slider(kFov, L"Field of view", 50, 170, clampIni("field_of_view", 77, 50, 170), L"\u00B0",
               L"Horizontal, in degrees at 16:9 (wider screens see more at the sides). 77 is the game's own.");
        Check(kVsync, L"V-Sync", ini.Get("vsync", 0) != 0, L"No tearing. Turn off for G-Sync / FreeSync.");

        AddSection(L"Graphics", L"Anti-aliasing, scaling and the look of the picture.");
        Combo(kAntialiasing, L"Anti-aliasing", { L"Off", L"FXAA", L"FXAA (extreme)", L"SMAA (sharper)" }, clampIni("antialiasing", 0, 0, 3),
              L"Smooths jagged edges. SMAA keeps the picture sharpest.");
        Combo(kFilter, L"Scaling", { L"Bilinear", L"AMD CAS (sharpen)", L"AMD FSR (upscale)", L"NVIDIA NIS (upscale)" }, clampIni("filter", 0, 0, 3),
              L"How the image is scaled to the window or screen.");
        Slider(kSharpness, L"NIS sharpness", 0, 100, ini.Get("sharpness", 50), L"%", L"How much NVIDIA NIS sharpens the picture. Only used with that scaling.");
        Slider(kBrightness, L"Brightness", -50, 50, clampIni("brightness", 0, -50, 50), L"", L"0 is the game's own.");
        Slider(kContrast, L"Contrast", 50, 150, clampIni("contrast", 100, 50, 150), L"%", L"100% is the game's own.");
        Slider(kGamma, L"Gamma", 50, 150, clampIni("gamma", 100, 50, 150), L"%", L"100% is the game's own.");
        Slider(kSaturation, L"Colour", 0, 200, clampIni("saturation", 100, 0, 200), L"%", L"100% is the game's own. 0% is black and white.");
        Combo(kScreenFilter, L"Screen filter", { L"Off", L"Grindhouse (film grain)", L"Immortal (drained, blood red kept)", L"Demon Hunter (comic ink)",
                                                 L"Archive Reel (old film)", L"Arcade (CRT)", L"Night Vision", L"Blood Rage (red pulse)",
                                                 L"Noir (black and white)", L"Vivid (rich colour)" }, clampIni("screen_filter", 0, 0, 9),
              L"A look laid over the final picture.");
        Slider(kFilterStrength, L"Filter strength", 0, 200, clampIni("screen_filter_strength", 100, 0, 200), L"%", L"How strong the screen filter is. 100% is normal.");
        Check(kAniso, L"16x texture filtering", ini.Get("anisotropic_filtering", 1) != 0, L"Sharper floors and walls seen at an angle; costs very little.");

        AddSection(L"Effects", L"The game's own effects, from 0 to 200%.");
        for (int i = 0; i < nd::effects::kCount; i++)
        {
            const nd::effects::Effect& e = nd::effects::kEffects[i];
            const std::wstring name(e.name, e.name + std::strlen(e.name)), help(e.help, e.help + std::strlen(e.help));
            Slider(kEffectFirst + i, name.c_str(), 0, nd::effects::kMax, clampIni(e.key, 100, 0, nd::effects::kMax), L"%", help.c_str());
        }

        AddSection(L"Performance", L"Frame rate and shader loading.");
        int fps = ini.Get("fps", 30), fpsIndex = -1;
        for (size_t i = 0; i < s_fpsValues.size(); i++)
            if (s_fpsValues[i] == fps)
                fpsIndex = int(i);
        HWND fpsCombo = Combo(kFps, L"Frame rate",
                              { L"30 (original)", L"40 (handheld)", L"60", L"120", L"144", L"165", L"240", L"360", L"Match monitor" }, 0,
                              L"The game's own speed is 30 FPS; higher rates keep game time correct.");
        if (fpsIndex < 0)
        {
            // A custom rate from neverdead.ini: keep it as its own choice.
            std::wstring text = std::to_wstring(fps) + L" (neverdead.ini)";
            SendMessageW(fpsCombo, CB_ADDSTRING, 0, LPARAM(text.c_str()));
            s_fpsValues.push_back(fps);
            fpsIndex = int(s_fpsValues.size()) - 1;
        }
        SendMessageW(fpsCombo, CB_SETCURSEL, WPARAM(fpsIndex), 0);
        Check(kShaderCache, L"Shader cache", ini.Get("shader_cache", 1) != 0, L"Keeps shaders between runs: less stutter after the first time.");
        Check(kAsyncShaders, L"Don't wait for shaders", ini.Get("async_shaders", 1) != 0,
              L"Less stutter the first time something is drawn; an object may appear a moment late instead.");
        Check(kShaderPreload, L"Build shaders first", ini.Get("shader_preload", 0) != 0, L"Builds all cached shaders before the game starts. Slower to start, smoother to play.");
        // Render path: render targets (default, faster) or ROV (console-exact video memory).
        Combo(kRenderPath, L"Render path", { L"Render targets", L"ROV" }, ini.Get("rov_path", 0) != 0 ? 1 : 0,
              L"Render targets are faster on most graphics cards. ROV copies the console's video memory exactly; compare the frame rate.");

        AddSection(L"Controls", L"Controller, mouse and keyboard.");
        Check(kVibration, L"Vibration", ini.Get("vibration", 1) != 0, L"Controller rumble.");
        Check(kMouseAim, L"Mouse aim", ini.Get("mouse_aim", 1) != 0, L"Play with WASD and the mouse: the mouse turns the camera and aims.");
        Slider(kSensitivity, L"Mouse sensitivity", 1, 200, ini.Get("mouse_sensitivity", 50), L"", L"How far the camera turns when the mouse moves.");
        Check(kInvertY, L"Invert mouse Y", ini.Get("mouse_invert_y", 0) != 0, L"Moving the mouse up looks down.");
        Check(kNativeLook, L"Native mouse look", ini.Get("mouse_native", 1) != 0,
              L"The mouse turns the camera directly, always by the same angle. Off: it acts as the right stick.");
        Button(kKeyboard, L"Key bindings", L"Change", L"Which key or mouse button does what.");
        Button(kPadTest, L"Controller test", L"Open", L"Shows what the game sees from your controllers.");

        // Cheats (the game's own development cheats and toughness; nd_cheats.cpp in the game, F1 > Cheats).
        AddSection(L"Cheats", L"The game's own cheats, and how much Bryce can take.");
        Check(kNoLimbLoss, L"No limb loss", ini.Get("no_limb_loss", 0) != 0, L"Bryce's arms, legs and head stay on.");
        int tough = ini.Get("toughness", 100), toughIndex = -1;
        for (size_t i = 0; i < s_toughValues.size(); i++)
            if (s_toughValues[i] == tough)
                toughIndex = int(i);
        HWND toughCombo = Combo(kToughness, L"Toughness", { L"100% (original)", L"150%", L"200%", L"300%", L"400%" }, 0,
                                L"Bryce takes less damage, so limbs come off less often: 200% is half the damage, 400% a quarter.");
        if (toughIndex < 0)
        {
            SendMessageW(toughCombo, CB_ADDSTRING, 0, LPARAM((std::to_wstring(tough) + L"%").c_str()));
            s_toughValues.push_back(tough);
            toughIndex = int(s_toughValues.size()) - 1;
        }
        SendMessageW(toughCombo, CB_SETCURSEL, WPARAM(toughIndex), 0);
        Check(kInfiniteHealth, L"Infinite health", ini.Get("infinite_health", 0) != 0, L"Bryce's health never runs out.");
        Check(kNoDamage, L"No damage", ini.Get("god_mode", 0) != 0, L"Bryce takes no damage at all.");
        Check(kInfiniteAmmo, L"Infinite ammo", ini.Get("infinite_ammo", 0) != 0, L"Never run out of bullets.");

        AddSection(L"Help", L"Updates, bug reports and your achievements.");
        Button(kCheckUpdates, L"Updates", L"Check", L"Looks for a new release on GitHub.");
        Button(kReportBug, L"Report a bug", L"Open", L"Gathers the logs and opens the bug report page.");
        Button(kAchievements, L"Achievements", L"Show", L"What you have unlocked so far.");

        nd::ui::Make(s_window, Kind::Note, kUpdateText, L"", 420, 884, 830, 34);
        nd::ui::Make(s_window, Kind::Foot, kHandheld, L"Handheld preset", 420, 936, 290, 50,
                     L"For handheld PCs (Ryzen Z1 Extreme and similar): 720p upscaled with AMD FSR, FXAA, 40 FPS, render targets, shaders built before play.");
        nd::ui::Make(s_window, Kind::Help, kHelp, L"", 1318, 690, 536, 130);
        nd::ui::Make(s_window, Kind::Play, kPlay, L"Play", 1292, 856, 580, 164, L"Saves your settings and starts NeverDead.");
        nd::ui::Make(s_window, Kind::Note, kStatus, L"", 96, 1034, 1160, 32);
        for (int i = int(s_sections.size()); i-- > 0;)   // the sections come first for Tab and the arrow keys
            SetWindowPos(Item(kTabFirst + i), HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        ShowSection(0);
        UpdateStatus();
    }

    // The controller (pad.h): what this window does with the buttons.
    void StartPad()
    {
        launcher_pad::Host pad;
        pad.window = s_window;
        pad.testText = kPadText;
        pad.tabEnter = VK_RIGHT;
        pad.lit = [] { return nd::ui::s_lit; };
        pad.tab = [] { return Item(kTabFirst + s_section); };
        pad.section = [](int by) {
            const int count = int(s_sections.size());
            ShowSection((s_section + by + count) % count);
            SetFocus(Item(kTabFirst + s_section));
        };
        pad.play = [] {
            if (IsWindowEnabled(Item(kPlay)))
                PostMessageW(s_window, WM_COMMAND, kPlay, 0);
        };
        pad.menuAt = [] {
            HWND row = GetFocus();
            const bool ours = row && GetParent(row) == s_window;
            nd::ui::RowData* d = ours ? nd::ui::Data(row) : nullptr;
            return d && d->kind == nd::ui::Kind::List ? d->value : 0;
        };
        pad.changed = [](bool connected, bool playstation) {
            s_padGuide = launcher_pad::Guide(connected, playstation);
            UpdateStatus();
        };
        launcher_pad::Start(std::move(pad));
    }

    LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_COMMAND:
            switch (LOWORD(wp))
            {
            case kPlay: Play(); return 0;
            case kTabFirst ... kTabFirst + 15: ShowSection(LOWORD(wp) - kTabFirst); return 0;
            case kHandheld:
                // Handheld PCs (Ryzen Z1 Extreme class): 720p + FSR, FXAA, 40 FPS,
                // render target path, shaders built first.
                SendMessageW(Item(kResolution), CB_SETCURSEL, 0, 0);
                SendMessageW(Item(kFilter), CB_SETCURSEL, 2, 0);
                SendMessageW(Item(kAntialiasing), CB_SETCURSEL, 1, 0);
                for (size_t i = 0; i < s_fpsValues.size(); i++)
                    if (s_fpsValues[i] == 40)
                        SendMessageW(Item(kFps), CB_SETCURSEL, WPARAM(i), 0);
                SendMessageW(Item(kAsyncShaders), BM_SETCHECK, BST_CHECKED, 0);
                SendMessageW(Item(kShaderPreload), BM_SETCHECK, BST_CHECKED, 0);
                SendMessageW(Item(kShaderCache), BM_SETCHECK, BST_CHECKED, 0);
                SendMessageW(Item(kRenderPath), CB_SETCURSEL, 0, 0);
                s_ini.Set("gpu_wait", 1);
                SaveSettings();
                MessageBoxW(s_window, L"Handheld settings applied: 720p upscaled with AMD FSR, FXAA, 40 FPS, "
                            L"render target path, shaders built before play.",
                            L"Handheld preset", MB_OK | MB_ICONINFORMATION);
                return 0;
            case kSaves:
                switch (ButtonMenu(kSaves, { { kMenuOpenSaves, L"Open the saves folder" },
                                             { 0, nullptr },
                                             { kMenuBackup, L"Back up saves and achievements..." },
                                             { kMenuImportZip, L"Import saves from a backup (.zip)..." },
                                             { kMenuImportFolder, L"Import saves from a folder (Xenia, another PC)..." } }))
                {
                case kMenuOpenSaves: OpenSaves(); break;
                case kMenuBackup: BackupSaves(); break;
                case kMenuImportZip: ImportSaves(true); break;
                case kMenuImportFolder: ImportSaves(false); break;
                }
                return 0;
            case kClearShaders:
                switch (ButtonMenu(kClearShaders, { { kMenuFreeSpace, L"Free up disk space..." },
                                                    { kMenuClearShaders, L"Clear the shader cache..." } }))
                {
                case kMenuFreeSpace: FreeSpace(); break;
                case kMenuClearShaders: ClearShaders(); break;
                }
                return 0;
            case kKeyboard: OpenKeys(); return 0;
            case kCheckUpdates: CheckForUpdates(); return 0;
            case kReportBug: ReportBug(); return 0;
            case kPadTest: OpenPadTest(); return 0;
            case kAchievements: OpenAchievements(); return 0;
            case IDCANCEL: DestroyWindow(hwnd); return 0;
            }
            break;
        case WM_MEASUREITEM:
        case WM_DRAWITEM:
            if (nd::ui::MenuMessage(msg, lp))
                return TRUE;
            break;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            if (nd::ui::s_wall)
                BitBlt(dc, 0, 0, nd::ui::s_wall->w, nd::ui::s_wall->h, nd::ui::s_wall->dc, 0, 0, SRCCOPY);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case kUpdateResult:
        {
            std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lp));
            SetWindowTextW(Item(kUpdateText), text->c_str());
            EnableWindow(Item(kCheckUpdates), TRUE);
            if (s_updateAvailable)
                {
                nd::ui::Data(Item(kCheckUpdates))->button = L"Update now";
                InvalidateRect(Item(kCheckUpdates), nullptr, FALSE);
            }
            return 0;
        }
        case WM_CLOSE:
            SaveSettings();   // keep changes even without playing
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    SetProcessDPIAware();
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_LISTVIEW_CLASSES };
    InitCommonControlsEx(&icc);

    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    s_dir = fs::path(self).parent_path();
    s_iniPath = s_dir / "neverdead.ini";
    s_gameDir = FindGame();
    s_hddDir = s_gameDir.empty() ? s_dir / "game" / "hdd" : s_gameDir.parent_path() / "hdd";
    // First start (no neverdead.ini yet): resolution and anti-aliasing to suit the
    // graphics card, rather than the same for every PC.
    std::wstring firstStartNote;
    if (!fs::exists(s_iniPath))
    {
        nd::gpu_info::Info gpu = nd::gpu_info::Query();
        nd::gpu_info::Recommended r = nd::gpu_info::Recommend(gpu);
        s_ini.Set("resolution_scale", r.scale);
        s_ini.Set("antialiasing", r.aa);
        s_ini.Set("filter", r.filter);
        if (gpu.found)
            firstStartNote = L"Settings picked for " + Wide(gpu.name) + L" (" + Wide(r.tier) +
                             L"); change them here any time.";
    }
    s_ini.Load(s_iniPath);

    // The smaller windows need up to 640 x 490 at 100%.
    const nd::theme::Screen screen = nd::theme::FitScreen(640, 490);
    s_scale = screen.fit;
    s_font = screen.font;

    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nd::theme::BgBrush();
    wc.lpszClassName = L"NeverDeadLauncher";
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
    RegisterClassExW(&wc);
    WNDCLASSEXW kc = wc;
    kc.lpfnWndProc = KeysProc;
    kc.lpszClassName = L"NeverDeadLauncherKeys";
    RegisterClassExW(&kc);
    WNDCLASSEXW tc = wc;
    tc.lpfnWndProc = ToolProc;
    tc.lpszClassName = L"NeverDeadLauncherTool";
    RegisterClassExW(&tc);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    nd::ui::Register(instance);
    // 1080 x 608 at 100%; smaller on screens too short for it.
    nd::ui::s_k = float(std::min({ 0.5625 * screen.scale, screen.h / 1080.0, screen.w / 1920.0 }));
    PaintBackground();
    RECT rc{ 0, 0, nd::ui::K(1920), nd::ui::K(1080) };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    AdjustWindowRect(&rc, style, FALSE);
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    std::wstring title = L"NeverDead Recompiled " + std::wstring(ND_VERSION, ND_VERSION + std::strlen(ND_VERSION));
    s_window = CreateWindowExW(0, wc.lpszClassName, title.c_str(), style,
                               (GetSystemMetrics(SM_CXSCREEN) - w) / 2, (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h,
                               nullptr, nullptr, instance, nullptr);
    nd::theme::DarkTitleBar(s_window);
    s_parent = s_window;
    BuildControls();
    if (!firstStartNote.empty())
        SetWindowTextW(Item(kUpdateText), firstStartNote.c_str());
    ShowWindow(s_window, show);
    SetFocus(Item(kPlay));

    // --snapshot <file.png>: save a picture of the window and exit (CI checks the look).
    {
        int argc = 0;
        wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        for (int i = 1; argv && i + 1 < argc; i++)
            if (!wcscmp(argv[i], L"--snapshot"))
            {
                if (i + 2 < argc)   // --snapshot <file.png> <section>
                    ShowSection(_wtoi(argv[i + 2]));
                if (i + 3 < argc && size_t(_wtoi(argv[i + 3])) < s_sections[size_t(s_section)].rows.size())   // ... <chosen row>
                    nd::ui::Light(s_sections[size_t(s_section)].rows[size_t(_wtoi(argv[i + 3]))]);
                UpdateWindow(s_window);
                MSG pending;
                for (int n = 0; n < 50 && PeekMessageW(&pending, nullptr, 0, 0, PM_REMOVE); n++)
                {
                    TranslateMessage(&pending);
                    DispatchMessageW(&pending);
                }
                int code = nd::theme::SaveSnapshot(s_window, argv[i + 1]) ? 0 : 1;
                LocalFree(argv);
                return code;
            }
        LocalFree(argv);
    }

    StartPad();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0))
    {
        if (!(s_keysWindow && IsDialogMessageW(s_keysWindow, &msg)) && !IsDialogMessageW(s_window, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    launcher_pad::Stop();
    return 0;
}
