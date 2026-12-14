// PlayStation button prompts.
//
// Every button icon the game shows - menus, HUD, tutorials - is one of a set of
// small DDS textures in global.lu (button_A_b.dds, button_3.dds, button_a.dds,
// ...), created through the HUD's image creator (A2MImageCreator, slot 1 =
// sub_82BA0318), which reads each one from the archive with a memory stream and
// the DDS loader sub_82B9AC80(stream). The Xbox disc has no PlayStation art
// (the movies' consoleType / the scripts' GetCurrentPlateform only change key
// handling, TRC messages and rendering paths), so the art is redrawn: as the
// loader is about to read one of the button textures, its pixels in the
// archive are replaced by the PlayStation version (prompt_art.h) - same shape,
// tint and size, a cross / circle / square / triangle or L1 / R1 / L2 / R2.
// Each texture is only redrawn the first time it is read: the game then
// converts it to the GPU's layout in place, so the choice is made at startup.
//
// The stream (sub_82B9C1A8): +16 the archive entry { +0 name, +8 data, +12 size }.
//
// Setting button_prompts: 0 = automatic (keyboard / mouse art with no
// controller connected as the images load, PlayStation art with a PlayStation
// controller, Xbox otherwise), 1 = Xbox, 2 = PlayStation, 3 = keyboard / mouse
// (each button shows the key or mouse button it is bound to).
#include "game.h"
#include "input.h"
#include "keybinds.h"
#include "log.h"
#include "memory.h"
#include "options.h"
#include "ppc_context.h"
#include "prompt_art.h"
#include "prompt_art_ps.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>

namespace
{
    enum class Art { Xbox, PlayStation, Keyboard };

    // Decided as each texture loads (so in practice at startup).
    Art WantedArt()
    {
        switch (nd::options::ButtonPrompts())
        {
        case 1: return Art::Xbox;
        case 2: return Art::PlayStation;
        case 3: return Art::Keyboard;
        default:
        {
            bool any = false;
            for (auto& name : nd::ConnectedControllers())
                any |= !name.empty();
            if (!any)
                return Art::Keyboard;
            return nd::PlayStationControllerConnected() ? Art::PlayStation : Art::Xbox;
        }
        }
    }

    // The first key bound to a keybinds action ("" if none).
    std::string FirstKey(const char* action)
    {
        for (int i = 0; i < nd::keybinds::kActionCount; i++)
        {
            if (std::strcmp(action, nd::keybinds::kActions[i].id))
                continue;
            std::string keys = nd::options::KeyBinding(i);
            std::string first = keys.substr(0, keys.find(','));
            size_t a = first.find_first_not_of(" \t"), z = first.find_last_not_of(" \t");
            first = a == std::string::npos ? std::string() : first.substr(a, z - a + 1);
            return first == "NONE" ? std::string() : first;
        }
        return {};
    }

    // What a pad button is bound to on the keyboard / mouse: a mouse button
    // (with mouse aim on) first, otherwise the first key. False if neither.
    bool KeyboardLabel(nd::prompt_art::Symbol sym, nd::prompt_art::Label& label)
    {
        using nd::prompt_art::Symbol;
        const char* pad = nullptr;
        switch (sym)
        {
        case Symbol::Cross: pad = "A"; break;
        case Symbol::Circle: pad = "B"; break;
        case Symbol::Square: pad = "X"; break;
        case Symbol::Triangle: pad = "Y"; break;
        case Symbol::L1: pad = "LB"; break;
        case Symbol::R1: pad = "RB"; break;
        case Symbol::L2: pad = "LT"; break;
        case Symbol::R2: pad = "RT"; break;
        case Symbol::Start: pad = "START"; break;
        case Symbol::Back: pad = "BACK"; break;
        case Symbol::LPress: pad = "LTHUMB"; break;
        case Symbol::RPress: pad = "RTHUMB"; break;
        case Symbol::Up: pad = "DPAD_UP"; break;
        case Symbol::Down: pad = "DPAD_DOWN"; break;
        case Symbol::Left: pad = "DPAD_LEFT"; break;
        case Symbol::Right: pad = "DPAD_RIGHT"; break;
        case Symbol::LStick:   // moving: the movement keys
            label.kind = nd::prompt_art::Label::Kind::Text;
            label.text = nd::prompt_art::ShortKeyName(FirstKey("move_up")) + nd::prompt_art::ShortKeyName(FirstKey("move_left")) +
                         nd::prompt_art::ShortKeyName(FirstKey("move_down")) + nd::prompt_art::ShortKeyName(FirstKey("move_right"));
            if (label.text.size() > 4)
                label.text = "MOVE";
            return true;
        case Symbol::RStick:   // looking: the mouse
            if (!nd::options::MouseAim())
                return false;
            label.kind = nd::prompt_art::Label::Kind::Mouse;
            label.mouseButton = -1;
            return true;
        default: return false;
        }
        if (nd::options::MouseAim())
            for (int b = 0; b < 5; b++)
                if (nd::options::MouseBinding(b) == (std::strncmp(pad, "DPAD_", 5) == 0 ? pad + 5 : pad))
                {
                    if (b < 3)
                    {
                        label.kind = nd::prompt_art::Label::Kind::Mouse;
                        label.mouseButton = b;
                    }
                    else
                    {
                        label.kind = nd::prompt_art::Label::Kind::Text;
                        label.text = b == 3 ? "M4" : "M5";
                    }
                    return true;
                }
        std::string id = pad;
        for (auto& c : id)
            c = char(std::tolower(static_cast<unsigned char>(c)));
        std::string first = FirstKey(id.c_str());
        if (first.empty())
            return false;
        label.kind = nd::prompt_art::Label::Kind::Text;
        label.text = nd::prompt_art::ShortKeyName(first);
        return true;
    }

    std::mutex s_lock;
    std::unordered_map<uint32_t, uint64_t> s_seen;   // data address -> hash of its DDS header
    int s_logged = 0, s_redrawn = 0;

    uint64_t Hash(const uint8_t* p, size_t n)
    {
        uint64_t h = 1469598103934665603ull;
        for (size_t i = 0; i < n; i++)
            h = (h ^ p[i]) * 1099511628211ull;
        return h;
    }

    bool Valid(uint32_t a) { return a >= 0x10000 && a < 0xFFFF0000u; }

    void Redraw(uint8_t* base, uint32_t stream)
    {
        uint32_t entry = PPC_LOAD_U32(stream + 16);
        if (!Valid(entry))
            return;
        uint32_t namePtr = PPC_LOAD_U32(entry + 0), data = PPC_LOAD_U32(entry + 8), size = PPC_LOAD_U32(entry + 12);
        if (!Valid(namePtr) || !Valid(data) || size < 128 || size > (1u << 20) || data + size < data)
            return;
        std::string name(reinterpret_cast<const char*>(base + namePtr), strnlen(reinterpret_cast<const char*>(base + namePtr), 128));
        bool orb, flatten;
        bool button = nd::prompt_art::ForName(name, orb, flatten) != nd::prompt_art::Symbol::None;

        std::lock_guard lock(s_lock);
        // ND_TEXTURE_LIST=1: every image this loader reads, once each, to
        // textures.txt (finding prompt images that aren't redrawn yet).
        {
            static std::unordered_map<std::string, int> s_names;
            static FILE* s_list = (std::getenv("ND_TEXTURE_LIST") || std::getenv("ND_DUMP_HUD_IMAGES"))
                                      ? std::fopen("textures.txt", "w")
                                      : nullptr;
            if (s_list && s_names.size() < 20000 && s_names.emplace(name, 1).second)
            {
                // ND_DUMP_HUD_IMAGES=<folder>: also the DDS files themselves.
                static const char* s_dump = std::getenv("ND_DUMP_HUD_IMAGES");
                if (s_dump && *s_dump)
                    if (FILE* f = std::fopen((std::string(s_dump) + "/" + name).c_str(), "wb"))
                    {
                        std::fwrite(base + data, 1, size, f);
                        std::fclose(f);
                    }
                std::fprintf(s_list, "%s\t%u bytes%s\n", name.c_str(), size, button ? "\tbutton" : "");
                std::fflush(s_list);
            }
        }
        if (s_logged < 6 || (button && s_logged < 12))
        {
            s_logged++;
            nd::Log("Prompts: image \"%s\" (%u bytes at %08X)%s", name.c_str(), size, data, button ? " - a button" : "");
        }
        if (!button)
            return;
        // Only the first time a texture is read: after that the game has
        // converted its pixels to the GPU's layout in place (redrawing those
        // gave garbage when the setting changed mid-game).
        uint8_t* dds = base + data;
        auto it = s_seen.find(data);
        if (it != s_seen.end() && it->second == Hash(dds, 128))
            return;
        Art art = WantedArt();
        nd::prompt_art::Label label;
        bool orbUnused, flattenUnused;
        nd::prompt_art::Symbol sym = nd::prompt_art::ForName(name, orbUnused, flattenUnused);
        if (art == Art::Keyboard && !KeyboardLabel(sym, label))
            art = Art::Xbox;   // not bound to anything: keep the pad button
        if (art == Art::PlayStation && sym > nd::prompt_art::Symbol::R2)
            art = Art::Xbox;   // start, stick and d-pad icons have no PlayStation version
        if (art == Art::Xbox)
        {
            s_seen[data] = Hash(dds, 128);
            return;
        }
        if (data >= 0xA0000000u)
            nd::PrepareHostWrite(data, size);
        if (!nd::prompt_art::RedrawDds(name, dds, size, art == Art::Keyboard ? &label : nullptr))
        {
            nd::Log("Prompts: \"%s\" isn't in a format the button art handles", name.c_str());
            return;
        }
        s_seen[data] = Hash(dds, 128);
        if (++s_redrawn <= 3 || s_redrawn % 20 == 0)
            nd::Log("Prompts: \"%s\" redrawn with %s art (%d so far)", name.c_str(),
                     art == Art::Keyboard ? "keyboard / mouse" : "PlayStation", s_redrawn);
    }
}

// ---- In-world prompts ----
// The button over an enemy to finish (and on usable objects) is a texture in the
// level's data, not the HUD's: an opaque 64x64 DXT1 disc in the button's colour
// (prompt_art::FindWorldOrb). The GPU emulation shows the runtime each small
// texture a draw reads, before it loads it (Xenia's ShCheckTextures); the disc
// is redrawn there, in guest memory (tiled, 8-in-16 byte order).
namespace
{
    // texture_address::Tiled2D: byte offset of block (x, y), pitch in blocks.
    uint32_t Tiled2D(uint32_t x, uint32_t y, uint32_t pitch, unsigned bpbLog2)
    {
        uint32_t outer = ((y >> 5) * (pitch >> 5) + (x >> 5)) << 6;
        uint32_t inner = (((y >> 1) & 7) << 3) | (x & 7);
        uint32_t oib = (outer | inner) << bpbLog2;
        uint32_t bank = (y >> 4) & 1, pipe = ((x >> 3) & 3) ^ (((y >> 3) & 1) << 1);
        return ((y & 1) << 4) | (pipe << 6) | (bank << 11) | (oib & 15) | (((oib >> 4) & 1) << 5) |
               (((oib >> 5) & 7) << 8) | (oib >> 8 << 12);
    }

    std::mutex s_worldLock;
    int s_worldRedrawn = 0;
}

namespace nd::prompts
{
    void WorldTextureSeen(uint32_t phys, uint8_t* data, uint32_t format, uint32_t w, uint32_t h, bool tiled,
                          uint32_t endian, uint32_t pitch)
    {
#if !GAME_WET
        return;   // WET's in-world button discs; Conan's come from the HUD sheets
#endif
        using namespace nd::prompt_art;
        constexpr uint32_t kDxt1 = 18;
        if (format != kDxt1 || w != 64 || h != 64 || !tiled || endian != 1 || nd::options::ButtonPrompts() == 1)
            return;
        // Untile and byte-swap the 16x16 blocks.
        constexpr uint32_t kBlocks = 16;
        std::vector<uint8_t> linear(kBlocks * kBlocks * 8);
        for (uint32_t y = 0; y < kBlocks; y++)
            for (uint32_t x = 0; x < kBlocks; x++)
            {
                const uint8_t* src = data + Tiled2D(x, y, pitch, 3);
                uint8_t* dst = &linear[(y * kBlocks + x) * 8];
                for (int i = 0; i < 8; i += 2)
                {
                    dst[i] = src[i + 1];
                    dst[i + 1] = src[i];
                }
            }
        std::vector<Rgba> px(64 * 64);
        DecodeDxt1(linear.data(), 64, 64, px.data());
        float cx, cy, radius;
        Symbol sym = FindWorldOrb(px.data(), 64, 64, cx, cy, radius);
        if (sym == Symbol::None)
            return;
        Art art = WantedArt();
        Label label;
        if (art == Art::Keyboard && !KeyboardLabel(sym, label))
            art = Art::Xbox;
        static const char* kNames[] = { "", "A", "B", "X", "Y" };
        const char* pad = kNames[sym == Symbol::Cross ? 1 : sym == Symbol::Circle ? 2 : sym == Symbol::Square ? 3 : 4];
        std::lock_guard lock(s_worldLock);
        if (art == Art::Xbox)
        {
            nd::Log("Prompts: in-world %s button at %08X (left as it is)", pad, phys);
            return;
        }
        RedrawWorldOrb(px.data(), 64, 64, cx, cy, radius, sym, art == Art::Keyboard ? &label : nullptr);
        EncodeDxt1(px.data(), 64, 64, linear.data());
        // The GPU emulation's copy of the old texture goes (the write-watch).
        nd::PrepareHostWrite(0xA0000000u + phys, pitch * 32 * 8);
        for (uint32_t y = 0; y < kBlocks; y++)
            for (uint32_t x = 0; x < kBlocks; x++)
            {
                uint8_t* dst = data + Tiled2D(x, y, pitch, 3);
                const uint8_t* src = &linear[(y * kBlocks + x) * 8];
                for (int i = 0; i < 8; i += 2)
                {
                    dst[i] = src[i + 1];
                    dst[i + 1] = src[i];
                }
            }
        ++s_worldRedrawn;
        nd::Log("Prompts: in-world %s button at %08X redrawn with %s art (%d so far)", pad, phys,
                 art == Art::Keyboard ? "keyboard / mouse" : "PlayStation", s_worldRedrawn);
    }
}

// The HUD's DDS loader: reads the texture from the stream (r3).
#if GAME_WET
extern "C" void __imp__sub_82B9AC80(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82B9AC80)
{
    if (ctx.r3.u32 && nd::options::ButtonPrompts() != 1)
        Redraw(base, ctx.r3.u32);
    __imp__sub_82B9AC80(ctx, base);
}
#endif

// ---- Conan: the HUD's button sheets ----
// The HUD's button icons are on UI_HUD_Controller_XB.dds and UI_HUD_Sticks_XB.dds,
// the controls screen is UI_SHL_CNTRL_XB.dds - the disc has PlayStation versions
// of all three (_PS) - and the icons inside text ({ok}, {pickup}...) are on
// UI_HUD_RenderText.dds, which has the PlayStation ones beside the Xbox ones. The file system (fs.cpp) asks for a substitute as the game
// opens one: the _PS file for PlayStation art, or for the keyboard a copy of
// the Xbox sheet with the bound keys drawn in (prompt_art_ps.h), written to
// game\hdd\cache\prompts. The controls screen stays the Xbox one for the
// keyboard. The game loads them once, at startup.
#if GAME_ND
#include "nd_button_art.h"
namespace nd::prompts
{
    int WantedArtIndex();
    bool KeyboardLabelFor(nd::prompt_art::Symbol sym, nd::prompt_art::Label& label);
}

// ---- NeverDead: the button font ----
// Every button icon is a 40x40 cell of one 256x256 texture, Fonts\buttons.asrBE
// (an Asura resource: an A8R8G8B8 DDS, stored B G R A, then a table of named
// cells: u0 v0 u1 v1, 256, 256, "\buttons\xbox360_a.tga"). For PlayStation or
// keyboard / mouse art (button_prompts, or the controller at startup) a copy is
// written to game\hdd\cache\prompts with the cells redrawn (nd_button_art.h,
// modelled on the PS3 version's icons); the game loads it once, at startup.
namespace
{
    bool ReadAll(const std::filesystem::path& p, std::vector<uint8_t>& d)
    {
        std::ifstream f(p, std::ios::binary);
        if (!f)
            return false;
        d.assign(std::istreambuf_iterator<char>(f), {});
        return true;
    }

    // Cell origin (pixels) of "\buttons\<name>.tga" in the button file.
    bool FindCell(const std::vector<uint8_t>& d, const std::string& name, int& x, int& y)
    {
        std::string key = "\\buttons\\" + name + ".tga";
        key.push_back('\0');
        auto it = std::search(d.begin(), d.end(), key.begin(), key.end());
        if (it == d.end() || it - d.begin() < 24)
            return false;
        size_t o = size_t(it - d.begin()) - 24;
        auto f = [&](size_t a) {
            uint32_t v = uint32_t(d[a]) << 24 | uint32_t(d[a + 1]) << 16 | uint32_t(d[a + 2]) << 8 | d[a + 3];
            float r;
            std::memcpy(&r, &v, 4);
            return r;
        };
        x = int(f(o) * 256.0f + 0.01f);
        y = int(f(o + 4) * 256.0f + 0.01f);
        return true;
    }

    std::filesystem::path NdButtons(const std::filesystem::path& host, const std::filesystem::path& hddDir)
    {
        namespace fs = std::filesystem;
        using nd::prompt_art::Label;
        using nd::prompt_art::Symbol;
        using Shape = nd::nd_button_art::Shape;
        int art = nd::prompts::WantedArtIndex();   // 0 Xbox, 1 PlayStation, 2 keyboard / mouse
        if (art == 0)
            return host;
        std::vector<uint8_t> xb;
        if (!ReadAll(host, xb))
            return host;
        static const char kDds[] = "DDS ";
        auto dds = std::search(xb.begin(), xb.end(), kDds, kDds + 4);
        size_t px = size_t(dds - xb.begin()) + 128;
        if (dds == xb.end() || px + 256 * 256 * 4 > xb.size())
        {
            nd::Log("Prompts: buttons.asrBE not as expected, Xbox art kept");
            return host;
        }
        struct Icon { const char* cell; Symbol sym; Shape shape; const char* text; };   // text: the PlayStation label
        static const Icon kIcons[] = {
            { "xbox360_a", Symbol::Cross, Shape::Disc, nullptr }, { "xbox360_b", Symbol::Circle, Shape::Disc, nullptr },
            { "xbox360_x", Symbol::Square, Shape::Disc, nullptr }, { "xbox360_y", Symbol::Triangle, Shape::Disc, nullptr },
            { "xbox360_lb", Symbol::L1, Shape::Pill, "L1" }, { "xbox360_rb", Symbol::R1, Shape::Pill, "R1" },
            { "xbox360_lt", Symbol::L2, Shape::Pill, "L2" }, { "xbox360_rt", Symbol::R2, Shape::Pill, "R2" },
            { "xbox360_ls", Symbol::LPress, Shape::Disc, "L3" }, { "xbox360_rs", Symbol::RPress, Shape::Disc, "R3" },
            { "xbox360_analogue_left", Symbol::LStick, Shape::Disc, "L" },
            { "xbox360_analogue_right", Symbol::RStick, Shape::Disc, "R" },
            { "xbox_360_start", Symbol::Start, Shape::Start, nullptr }, { "xbox_360_back", Symbol::Back, Shape::Select, nullptr },
            { "xbox360_na", Symbol::None, Shape::Disc, "NA" },
            { "xbox_dpad_up", Symbol::Up, Shape::Key, nullptr }, { "xbox_dpad_down", Symbol::Down, Shape::Key, nullptr },
            { "xbox360_dpad_left", Symbol::Left, Shape::Key, nullptr }, { "xbox360_dpad_right", Symbol::Right, Shape::Key, nullptr },
        };
        int done = 0;
        for (const Icon& icon : kIcons)
        {
            int cx, cy;
            if (!FindCell(xb, icon.cell, cx, cy) || cx + 40 > 256 || cy + 40 > 256)
                continue;
            nd::prompt_art::Rgba cell[40 * 40];
            Label label;
            if (art == 2)
            {
                if (icon.sym == Symbol::None || !nd::prompts::KeyboardLabelFor(icon.sym, label))
                    continue;   // not bound: the pad button stays
                nd::nd_button_art::Draw(cell, Shape::Key, &label, Symbol::None);
            }
            else
            {
                if (icon.shape == Shape::Key)
                    continue;   // the d-pad: the Xbox one is the same shape
                if (icon.text)
                    label.text = icon.text;
                nd::nd_button_art::Draw(cell, icon.shape, icon.text ? &label : nullptr, icon.sym);
            }
            for (int y = 0; y < 40; y++)
                for (int x = 0; x < 40; x++)
                {
                    const auto& c = cell[y * 40 + x];
                    uint8_t* o = &xb[px + (size_t(cy + y) * 256 + cx + x) * 4];
                    o[0] = c.b, o[1] = c.g, o[2] = c.r, o[3] = c.a;
                }
            done++;
        }
        fs::path out = hddDir / "cache" / "prompts" / (art == 1 ? "buttons_ps.asrBE" : "buttons_kb.asrBE");
        std::error_code ec;
        fs::create_directories(out.parent_path(), ec);
        std::ofstream f(out, std::ios::binary);
        f.write(reinterpret_cast<const char*>(xb.data()), std::streamsize(xb.size()));
        if (!f)
            return host;
        nd::Log("Prompts: buttons.asrBE -> %s art (%d icons redrawn)", art == 1 ? "PlayStation" : "keyboard / mouse", done);
        return out;
    }
}
#endif

namespace nd::prompts
{
    namespace
    {
        // A DXT5 DDS file; false unless it is one.
        bool ReadDds(const std::filesystem::path& path, std::vector<uint8_t>& dds, uint32_t& w, uint32_t& h)
        {
            std::ifstream in(path, std::ios::binary);
            dds.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            if (dds.size() < 128 || std::memcmp(dds.data(), "DDS ", 4) || std::memcmp(&dds[84], "DXT5", 4))
                return false;
            std::memcpy(&h, &dds[12], 4);
            std::memcpy(&w, &dds[16], 4);
            return w && h && w <= 4096 && h <= 4096 && dds.size() >= 128 + size_t(w) * h;
        }
    }

    std::filesystem::path SubstituteTexture(const std::filesystem::path& host, const std::filesystem::path& hddDir)
    {
        namespace fs = std::filesystem;
        std::string name = host.filename().string(), lower = name;
        for (auto& c : lower)
            c = char(std::tolower(static_cast<unsigned char>(c)));
#if GAME_ND
        if (lower == "buttons.asrbe")
            return NdButtons(host, hddDir);
#endif
        bool controller = lower == "ui_hud_controller_xb.dds", sticks = lower == "ui_hud_sticks_xb.dds";
        bool screen = lower == "ui_shl_cntrl_xb.dds", text = lower == "ui_hud_rendertext.dds";
        if (!controller && !sticks && !screen && !text)
            return host;
        Art art = WantedArt();
        std::error_code ec;
        if (art == Art::Xbox || (screen && art == Art::Keyboard))
            return host;
        // The controls screen is a whole picture: the PlayStation file as it is.
        fs::path psPath = host.parent_path() / (name.substr(0, name.size() - 6) + "PS.dds");   // "_XB.dds" -> "_PS.dds"
        if (screen)
        {
            if (!fs::exists(psPath, ec))
                return host;
            nd::Log("Prompts: %s -> PlayStation art (%s)", name.c_str(), psPath.filename().string().c_str());
            return psPath;
        }

        std::vector<uint8_t> dds;
        uint32_t w = 0, h = 0;
        if (!ReadDds(host, dds, w, h) || (text && (w != 1024 || h != 256)))
            return host;
        std::vector<prompt_art::Rgba> px(size_t(w) * h);
        prompt_art::DecodeDxt5(&dds[128], int(w), int(h), px.data());
        int done = 0;
        size_t total = 0;
        if (art == Art::PlayStation)
        {
            // The PlayStation icons: from the _PS sheet, or for the text icons
            // from the PlayStation cells of the same sheet.
            std::vector<prompt_art::Rgba> ps;
            if (text)
                ps = px;
            else
            {
                std::vector<uint8_t> psDds;
                uint32_t pw = 0, ph = 0;
                if (!ReadDds(psPath, psDds, pw, ph) || pw != w || ph != h)
                    return host;
                ps.resize(size_t(w) * h);
                prompt_art::DecodeDxt5(&psDds[128], int(w), int(h), ps.data());
            }
            auto pairs = text ? prompt_art_ps::RenderTextPlayStationPairs()
                         : controller ? prompt_art_ps::ControllerPlayStationPairs()
                                      : prompt_art_ps::StickPlayStationPairs();
            total = pairs.size();
            // The Xbox Back icon's bounds, before it's replaced.
            prompt_art_ps::Rect back{}, backSearch = text ? prompt_art_ps::Rect{ 131, 59, 196, 115 }
                                                             : prompt_art_ps::Rect{ 77, 418, 136, 480 };
            bool haveBack = !sticks && prompt_art_ps::AlphaBounds(px.data(), int(w), backSearch, back);
            done = prompt_art_ps::FitPlayStationIcons(ps.data(), px.data(), int(w), int(h), pairs);
            if (haveBack)
                prompt_art_ps::DrawSelectButton(px.data(), int(w), back);
        }
        else
        {
            auto icons = text         ? prompt_art_ps::RenderTextIcons()
                         : controller ? prompt_art_ps::ControllerIcons()
                                      : prompt_art_ps::StickIcons();
            total = icons.size();
            done = prompt_art_ps::RedrawSheet(px.data(), int(w), int(h), icons,
                                                 [](prompt_art::Symbol sym, prompt_art::Label& label) {
                                                     return KeyboardLabel(sym, label);
                                                 });
        }
        prompt_art::EncodeDxt5(px.data(), int(w), int(h), &dds[128]);
        fs::path out = hddDir / "cache" / "prompts" / name;
        fs::create_directories(out.parent_path(), ec);
        std::ofstream file(out, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(dds.data()), std::streamsize(dds.size()));
        if (!file)
        {
            nd::Log("Prompts: couldn't write %s", out.string().c_str());
            return host;
        }
        nd::Log("Prompts: %s -> %s art, %d of %zu icons", name.c_str(),
                 art == Art::PlayStation ? "PlayStation" : "keyboard / mouse", done, total);
        return out;
    }
}

// For other games' prompt code (ds_keyprompts.cpp): the art wanted (0 Xbox, 1
// PlayStation, 2 keyboard / mouse) and what a pad button is bound to.
namespace nd::prompts
{
    int WantedArtIndex()
    {
        Art a = WantedArt();
        return a == Art::Xbox ? 0 : a == Art::PlayStation ? 1 : 2;
    }
    bool KeyboardLabelFor(nd::prompt_art::Symbol sym, nd::prompt_art::Label& label)
    {
        return KeyboardLabel(sym, label);
    }
}

// ---- Fracture: the button icons are small DXT5 textures in memory ----
// Each icon is its own texture (Ctrl+F9 dumps, 2026-12-04): the shoulder and
// trigger buttons and Back 48x48 (light grey shape, black lettering), LS / RS and
// the D-pad 40x40 (dark disc, light lettering), the face buttons 32x32 glossy
// orbs (X blue; A, B and Y told apart by colour). They're recognised when a draw
// first reads them (the GPU emulation's texture hook) by a hash of the base level
// - or for a face button by its colour - and redrawn in place: the old lettering
// painted over with the shape around it, the new label (L1 / R2 / L3 / a key
// name / a mouse) in the lettering's colour, or a PlayStation symbol on the orb.
// The original is kept, so the art follows the input device: no controller ->
// keyboard / mouse, a PlayStation controller -> PlayStation, else Xbox; checked
// twice a second (OnFrame), and the textures are looked at again when it changes.
//
// Splatterhouse works the same way: its HUD and menu button icons are small
// textures of the Scaleform movies (data\swf\globalui\xbox360\*.dds, XCTD
// compressed on the disc, so they're recognised in memory rather than in the
// files). Until its table below is filled, every small texture a draw reads is
// saved once to texscan\ (set ND_PROMPT_SCAN=1 to turn that on) to find them.
#if GAME_FR || GAME_SH
#include "gpu/renderer.h"
namespace
{
    using nd::prompt_art::Rgba;
    using nd::prompt_art::Symbol;

    enum class ShKind { Face, Label };
    struct ShIcon
    {
        Symbol sym = Symbol::None;
        ShKind kind = ShKind::Label;
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> original;   // linear DXT5 blocks, little-endian
        uint64_t written = 0;            // hash of what's in memory now
        int art = -1;
    };
    std::mutex s_frLock;
    std::unordered_map<uint32_t, ShIcon> s_frIcons;   // physical address -> icon
    std::atomic<int> s_frArt{ -1 };

    uint64_t Fnv(const uint8_t* p, size_t n)
    {
        uint64_t h = 0xcbf29ce484222325ull;
        for (size_t i = 0; i < n; i++)
            h = (h ^ p[i]) * 0x100000001b3ull;
        return h;
    }

    Symbol KnownIcon(uint64_t hash, uint32_t w, uint32_t h)
    {
        struct Known { uint64_t hash; uint32_t w, h; Symbol sym; };
#if GAME_FR
        static const Known kIcons[] = {
            { 0x9c6bfbd938503ef6ull, 48, 48, Symbol::R2 },      // RT
            { 0xb92dfd1b93d970b6ull, 48, 48, Symbol::R1 },      // RB
            { 0xf33913d5275329f6ull, 48, 48, Symbol::L2 },      // LT
            { 0x8a91ee02f6e17fb9ull, 48, 48, Symbol::L1 },      // LB
            { 0x2191fb99fa6ca368ull, 48, 48, Symbol::Back },    // Back (arrow)
            { 0xeed5a4943c4930dbull, 40, 40, Symbol::LPress },  // LS
            { 0x1c45e62520d5b93cull, 40, 40, Symbol::RPress },  // RS
            { 0x6e01160fcc50e6a4ull, 32, 32, Symbol::Square },  // X
        };
#else
        // Splatterhouse (texscan\, 2026-12-11): the stick icons, a picture with a
        // white caption. The face buttons (64x64 orbs) are told apart by colour.
        static const Known kIcons[] = {
            { 0xb824e771721bd228ull, 64, 64, Symbol::LPress },  // LS
            { 0x19a9f3664a41d5b8ull, 64, 64, Symbol::R1 },      // RB (grey key, dark letters)
            { 0x81ece8d79dcd7cdaull, 64, 64, Symbol::L1 },      // LB
        };
#endif
        for (auto& i : kIcons)
            if (i.hash && i.hash == hash && i.w == w && i.h == h)
                return i.sym;
        return Symbol::None;
    }

    // A new label on a lettered icon: Fracture's way, or for Splatterhouse its
    // stick pictures' white captions and its bumpers' dark letters (bolder).
    bool ShRelabel(Rgba* px, int w, int h, Symbol sym, const nd::prompt_art::Label& label)
    {
#if GAME_SH
        if (sym == Symbol::LPress || sym == Symbol::RPress)
            return nd::prompt_art::RecaptionWhite(px, w, h, label);
        return nd::prompt_art::Relabel(px, w, h, label, 1.8f, 0.45f);
#else
        (void)sym;
        return nd::prompt_art::Relabel(px, w, h, label);
#endif
    }

    const char* PlayStationName(Symbol s)
    {
        switch (s)
        {
        case Symbol::L1: return "L1";
        case Symbol::R1: return "R1";
        case Symbol::L2: return "L2";
        case Symbol::R2: return "R2";
        case Symbol::LPress: return "L3";
        case Symbol::RPress: return "R3";
        default: return nullptr;
        }
    }

    // DXT5 blocks (16 bytes) of a texture in guest memory, tiled or linear, in
    // the guest's byte order (endian 1: 8-in-16, 2: 8-in-32, 3: 16-in-32).
    uint32_t ShBlock(uint32_t x, uint32_t y, uint32_t pitch, bool tiled)
    {
        return tiled ? Tiled2D(x, y, pitch, 4) : (y * pitch + x) * 16;
    }
    uint32_t ShSwap(uint32_t j, uint32_t endian)
    {
        return endian == 1 ? (j ^ 1) : endian == 2 ? (j ^ 3) : endian == 3 ? (j ^ 2) : j;
    }

    void ShLinear(const uint8_t* data, uint32_t pitch, bool tiled, uint32_t endian, uint32_t bw, uint32_t bh,
                  std::vector<uint8_t>& out)
    {
        out.resize(size_t(bw) * bh * 16);
        for (uint32_t y = 0; y < bh; y++)
            for (uint32_t x = 0; x < bw; x++)
            {
                const uint8_t* s = data + ShBlock(x, y, pitch, tiled);
                uint8_t* d = &out[(y * bw + x) * 16];
                for (uint32_t i = 0; i < 16; i += 4)
                    for (uint32_t j = 0; j < 4; j++)
                        d[i + j] = s[i + ShSwap(j, endian)];
            }
    }

    void ShStore(uint32_t phys, uint8_t* data, uint32_t pitch, bool tiled, uint32_t endian, uint32_t bw, uint32_t bh,
                 const std::vector<uint8_t>& lin)
    {
        nd::PrepareHostWrite(0xA0000000u + phys, tiled ? pitch * ((bh + 31) & ~31u) * 16 : pitch * bh * 16);
        for (uint32_t y = 0; y < bh; y++)
            for (uint32_t x = 0; x < bw; x++)
            {
                uint8_t* d = data + ShBlock(x, y, pitch, tiled);
                const uint8_t* s = &lin[(y * bw + x) * 16];
                for (uint32_t i = 0; i < 16; i += 4)
                    for (uint32_t j = 0; j < 4; j++)
                        d[i + ShSwap(j, endian)] = s[i + j];
            }
    }
}

#if GAME_SH
namespace
{
    // texscan\: every small texture a draw reads, once each, as a DDS file named
    // by the hash KnownIcon matches (for DXT5, the same hash).
    void ScanTexture(uint8_t* data, uint32_t format, uint32_t w, uint32_t h, bool tiled, uint32_t endian, uint32_t pitch)
    {
        static const bool on = [] {
            const char* e = std::getenv("ND_PROMPT_SCAN");
            return e && e[0] == '1';
        }();
        constexpr uint32_t kDxt1 = 18, kDxt3 = 19, kDxt5 = 20, k8888 = 6;
        if (!on || w > 128 || h > 128 || w < 8 || h < 8)
            return;
        unsigned bpbLog2;
        uint32_t bw, bh;
        const char* fourcc = nullptr;
        if (format == kDxt1 || format == kDxt3 || format == kDxt5)
        {
            bpbLog2 = format == kDxt1 ? 3 : 4;
            bw = (w + 3) / 4;
            bh = (h + 3) / 4;
            fourcc = format == kDxt1 ? "DXT1" : format == kDxt3 ? "DXT3" : "DXT5";
        }
        else if (format == k8888)
        {
            bpbLog2 = 2;
            bw = w;
            bh = h;
        }
        else
            return;
        uint32_t bpb = 1u << bpbLog2;
        std::vector<uint8_t> lin(size_t(bw) * bh * bpb);
        for (uint32_t y = 0; y < bh; y++)
            for (uint32_t x = 0; x < bw; x++)
            {
                const uint8_t* src = data + (tiled ? Tiled2D(x, y, pitch, bpbLog2) : (y * pitch + x) * bpb);
                uint8_t* d = &lin[(size_t(y) * bw + x) * bpb];
                for (uint32_t i = 0; i < bpb; i += 4)
                    for (uint32_t j = 0; j < 4 && i + j < bpb; j++)
                    {
                        uint32_t k = endian == 1 ? (j ^ 1) : endian == 2 ? (3 - j) : endian == 3 ? (j ^ 2) : j;
                        d[i + j] = src[i + k];
                    }
            }
        uint64_t hash = Fnv(lin.data(), lin.size());
        static std::mutex lock;
        static std::unordered_map<uint64_t, int> seen;
        std::lock_guard g(lock);
        if (seen.size() >= 5000 || !seen.emplace(hash, 1).second)
            return;
        std::error_code ec;
        std::filesystem::create_directories("texscan", ec);
        char name[96];
        std::snprintf(name, sizeof(name), "texscan/%016llx_f%u_%ux%u.dds", (unsigned long long)hash, format, w, h);
        FILE* f = std::fopen(name, "wb");
        if (!f)
            return;
        uint8_t hdr[128] = {};
        auto put = [&](int o, uint32_t v) { std::memcpy(hdr + o, &v, 4); };
        std::memcpy(hdr, "DDS ", 4);
        put(4, 124);
        put(8, 0x1007 | (fourcc ? 0x80000 : 0x8));
        put(12, h);
        put(16, w);
        put(20, fourcc ? uint32_t(lin.size()) : w * 4);
        put(76, 32);
        if (fourcc)
        {
            put(80, 4);
            std::memcpy(hdr + 84, fourcc, 4);
        }
        else
        {
            // 8_8_8_8 after the byte swap: B G R A in memory order on the guest's ARGB.
            put(80, 0x41);
            put(88, 32);
            put(92, 0x0000FF00);
            put(96, 0x00FF0000);
            put(100, 0xFF000000);
            put(104, 0x000000FF);
        }
        put(108, 0x1000);
        std::fwrite(hdr, 1, 128, f);
        std::fwrite(lin.data(), 1, lin.size(), f);
        std::fclose(f);
        if (seen.size() <= 3 || seen.size() % 100 == 0)
            nd::Log("Prompts: %zu small textures saved to texscan so far", seen.size());
    }
}
#endif

namespace nd::prompts
{
    void ShTextureSeen(uint32_t phys, uint8_t* data, uint32_t format, uint32_t w, uint32_t h, bool tiled,
                       uint32_t endian, uint32_t pitch)
    {
        using namespace nd::prompt_art;
        constexpr uint32_t kDxt5 = 20;
#if GAME_SH
        ScanTexture(data, format, w, h, tiled, endian, pitch);
        if (format != kDxt5 || w > 128 || h > 128 || (w & 3) || (h & 3))
            return;
#else
        if (format != kDxt5 || !tiled || endian != 1 || w != h || (w != 32 && w != 40 && w != 48))
            return;
#endif
        uint32_t bw = w / 4, bh = h / 4;
        std::vector<uint8_t> lin;
        ShLinear(data, pitch, tiled, endian, bw, bh, lin);
        uint64_t hash = Fnv(lin.data(), lin.size());
        int art = int(WantedArt());
        std::lock_guard lock(s_frLock);
        auto it = s_frIcons.find(phys);
        if (it != s_frIcons.end() && it->second.written == hash)
        {
            if (it->second.art == art)
                return;   // ours, still wanted
        }
        else
        {
            // New here (or the game loaded something else at this address).
            ShIcon icon;
            icon.sym = KnownIcon(hash, w, h);
            icon.kind = ShKind::Label;
            if ((GAME_FR && (icon.sym == Symbol::Square || (icon.sym == Symbol::None && w == 32))) ||
                (GAME_SH && icon.sym == Symbol::None && w == 64 && h == 64))
            {
                std::vector<Rgba> px(w * h);
                DecodeDxt5(lin.data(), int(w), int(h), px.data());
                icon.sym = nd::prompt_art::FaceByColour(px.data(), int(w), int(h));
                icon.kind = ShKind::Face;
            }
            if (icon.sym == Symbol::None)
            {
#if GAME_SH
                static int s_unmatched = 0;
                if (w == 64 && h == 64 && s_unmatched++ < 40)
                    nd::Log("Prompts: 64x64 texture %016llx at %08X (tiled %d, endian %u) - not a button",
                            (unsigned long long)hash, phys, int(tiled), endian);
#endif
                s_frIcons.erase(phys);
                return;
            }
            icon.w = w;
            icon.h = h;
            icon.original = lin;
            icon.written = hash;
            icon.art = int(Art::Xbox);
            it = s_frIcons.insert_or_assign(phys, std::move(icon)).first;
        }
        ShIcon& icon = it->second;
        std::vector<uint8_t> out = icon.original;
        Art want = Art(art);
        bool redrawn = false;
        if (want != Art::Xbox)
        {
            std::vector<Rgba> px(w * h);
            DecodeDxt5(icon.original.data(), int(w), int(h), px.data());
            Label label;
            bool haveKey = want == Art::Keyboard && KeyboardLabel(icon.sym, label);
            if (icon.kind == ShKind::Face)
                redrawn = want == Art::PlayStation ? RedrawOrb(px.data(), int(w), int(h), icon.sym)
                                                   : haveKey && RedrawOrb(px.data(), int(w), int(h), icon.sym, &label);
            else if (want == Art::PlayStation)
            {
                if (const char* name = PlayStationName(icon.sym))
                {
                    label.kind = Label::Kind::Text;
                    label.text = name;
                    redrawn = ShRelabel(px.data(), int(w), int(h), icon.sym, label);
                }
            }
            else if (haveKey)
                redrawn = ShRelabel(px.data(), int(w), int(h), icon.sym, label);
            if (redrawn)
                EncodeDxt5(px.data(), int(w), int(h), out.data());
        }
        uint64_t outHash = Fnv(out.data(), out.size());
        if (outHash != hash)
            ShStore(phys, data, pitch, tiled, endian, bw, bh, out);
        icon.written = outHash;
        icon.art = art;
        static const char* kArt[] = { "Xbox", "PlayStation", "keyboard / mouse" };
        nd::Log("Prompts: %ux%u button icon at %08X (%d) %s", w, h, phys, int(icon.sym),
                redrawn ? (std::string("redrawn with ") + kArt[art] + " art").c_str()
                        : want == Art::Xbox ? "Xbox art" : "left as it is (nothing to draw for it)");
    }

    // Each frame (VdSwap): the device the icons should match, twice a second.
    void OnFrame()
    {
        static int frames = 0;
        if (++frames % 30)
            return;
        int art = int(WantedArt());
        int was = s_frArt.exchange(art);
        if (was != art && was != -1)
        {
            static const char* kArt[] = { "Xbox", "PlayStation", "keyboard / mouse" };
            nd::Log("Prompts: %s button art from now on", kArt[art]);
            nd::renderer::RecheckTextures();
        }
    }
}
#endif
