// Hosts Xenia's GPU emulation (Vulkan backend) inside the runtime.
//
// Xenia's command processor, shader translator, texture / render-target caches
// and presenter are used unchanged. This file provides the few emulator
// services they expect (see runtime/xenia_shim): guest memory, host threads
// that can run the title's interrupt callback, and the "processor" that runs it.
//
// The renderer reads and writes physical memory through its own mapping, which is
// never protected. Pages it caches are write-watched in the title's views: the
// first CPU write invalidates the GPU copy (Xenia's scheme, see xe::Memory).
#include "../../../launcher/ink.h"
#include "nd_version.h"
#include "gpu/renderer.h"
#include "game.h"
#include "options.h"
#if GAME_SH
namespace nd
{
    uint32_t GuestVideoWidth();                                // kernel/misc.cpp
    bool FrontBufferSize(uint32_t& width, uint32_t& height);   // kernel/gpu.cpp
}
#endif
#include "os.h"
#include "input.h"
#include "achievements.h"
#include "effects.h"
#include "splash_art.h"
#include "keybinds.h"
#include "gpu_info.h"
#include "photo.h"
#include "music.h"
#include <future>
#include <map>
#include <ctime>
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/gpu/render_target_cache.h"
#include "third_party/cpptoml/include/cpptoml.h"
#include <sstream>
#include "xenia/base/logging.h"
#include "xenia/base/system.h"
#include "xenia/cpu/processor.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/gpu/register_file.h"
#include "xenia/gpu/registers.h"
#include "xenia/gpu/vulkan/vulkan_graphics_system.h"
#if ND_HAVE_D3D12
#include "xenia/gpu/d3d12/d3d12_graphics_system.h"
#include "xenia/gpu/d3d12/pipeline_cache.h"
#include "xenia/gpu/d3d12/nd_colour.h"
#include "xenia/gpu/d3d12/nd_readback.h"
#endif
#include "xenia/kernel/kernel_state.h"
#include "xenia/memory.h"
#include "xenia/ui/presenter.h"
#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#include "xenia/ui/window.h"
#include "xenia/ui/window_listener.h"
#include "xenia/ui/windowed_app_context_win.h"
#include "xenia/ui/window_win.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/immediate_drawer.h"
#include "third_party/imgui/imgui.h"
#include "third_party/imgui/imgui_internal.h"
#endif

DECLARE_bool(log_to_stdout);
DECLARE_bool(host_present_from_non_ui_thread);
DECLARE_int32(log_level);
DECLARE_bool(gpu_allow_invalid_fetch_constants);
DECLARE_int32(draw_resolution_scale_x);
DECLARE_int32(draw_resolution_scale_y);
#if ND_HAVE_D3D12
DECLARE_bool(d3d12_allow_variable_refresh_rate_and_tearing);
DECLARE_string(render_target_path_d3d12);
DECLARE_bool(fixed16_render_target_as_float);
#endif
DECLARE_bool(vulkan_allow_present_mode_immediate);
DECLARE_uint32(texture_cache_memory_limit_soft);
DECLARE_uint32(texture_cache_memory_limit_hard);
DECLARE_uint32(texture_cache_memory_limit_render_to_texture);
DECLARE_path(dump_shaders);
DECLARE_path(log_file);

// ---------------------------------------------------------------------------
// Shim implementations
// ---------------------------------------------------------------------------
namespace
{
    struct Watch
    {
        xe::Memory::PhysicalMemoryInvalidationCallback callback;
        void* context;
    };
    std::mutex s_watchLock;
    std::vector<std::unique_ptr<Watch>> s_watches;

    thread_local xe::kernel::XThread* t_xthread = nullptr;

    void OnPhysicalWrite(uint32_t physStart, uint32_t length)
    {
        // Like Xenia's PhysicalHeap::TriggerCallbacks: the callbacks may invalidate
        // a wider range than the written page (up to 256 KB around it); unwatching
        // what all of them invalidated saves a fault per neighbouring page.
        // All under s_watchLock, which EnablePhysicalMemoryAccessCallbacks takes
        // too: otherwise the GPU thread could upload a neighbouring page again and
        // watch it between the callbacks and the unwatch below, which then removed
        // that new watch. The GPU kept that page as valid with nothing watching
        // it, so the game's later writes never reached the GPU: models drawn from
        // stale data (exploded, see-through) until a restart (NeverDead, after
        // pausing; most often under Proton, where changing protection is slower).
        std::lock_guard lock(s_watchLock);
        if (s_watches.empty())
            return;
        uint64_t first = 0, last = UINT32_MAX;
        for (auto& w : s_watches)
        {
            auto r = w->callback(w->context, physStart, length, false);
            first = std::max<uint64_t>(first, r.first);
            last = std::min<uint64_t>(last, uint64_t(r.first) + std::max<uint32_t>(r.second, 1) - 1);
        }
        uint64_t reqLast = uint64_t(physStart) + length - 1;
        first = std::min<uint64_t>(first, physStart);
        last = std::max<uint64_t>(last, reqLast);
        constexpr uint64_t kMaxExcess = 4 * 1024 * 1024;
        first = std::max<uint64_t>(first, physStart & ~(kMaxExcess - 1));
        last = std::min<uint64_t>(last, reqLast | (kMaxExcess - 1));
        if (first < physStart || last > reqLast)
            nd::renderer_host::UnwatchPhysical(uint32_t(first), uint32_t(last - first + 1));
    }
}

#if GAME_ND
namespace nd::cheats { void KillAllEnemies(); }
#endif

#if GAME_DS
namespace nd::gamesettings
{
    int SwitchCount();
    const char* SwitchLabel(int i);
    const char* SwitchHelp(int i);
    bool SwitchOn(int i);
    void SetSwitch(int i, bool on);
    bool SwitchesNeedRestart();
}
#endif

namespace xe
{
    void* Memory::RegisterPhysicalMemoryInvalidationCallback(PhysicalMemoryInvalidationCallback callback,
                                                             void* callback_context)
    {
        std::lock_guard lock(s_watchLock);
        s_watches.push_back(std::make_unique<Watch>(Watch{ callback, callback_context }));
        return s_watches.back().get();
    }

    void Memory::UnregisterPhysicalMemoryInvalidationCallback(void* callback_handle)
    {
        std::lock_guard lock(s_watchLock);
        for (auto it = s_watches.begin(); it != s_watches.end(); ++it)
            if (it->get() == callback_handle)
            {
                s_watches.erase(it);
                return;
            }
    }

    void Memory::EnablePhysicalMemoryAccessCallbacks(uint32_t physical_address, uint32_t length,
                                                     bool enable_invalidation_notifications, bool)
    {
        if (enable_invalidation_notifications)
        {
            std::lock_guard lock(s_watchLock);   // see OnPhysicalWrite
            nd::renderer_host::WatchPhysical(physical_address, length);
        }
    }

    // No native message boxes: log and carry on (FatalError aborts afterwards).
    void ShowSimpleMessageBox(SimpleMessageBoxType type, std::string_view message)
    {
        std::string text = "Xenia GPU: ";
        text.append(message);
        nd::renderer_host::Log(text.c_str());
    }
    void LaunchWebBrowser(const std::string_view) {}
    void LaunchFileExplorer(const std::filesystem::path&) {}

    namespace cpu
    {
        uint64_t Processor::ExecuteInterrupt(ThreadState* thread_state, uint32_t address, uint64_t args[],
                                             size_t arg_count)
        {
            return nd::renderer_host::CallInterrupt(thread_state, address, args, arg_count);
        }
    }

    namespace kernel
    {
        XThread* XThread::GetCurrentThread() { return t_xthread; }

        void XThread::SetActiveCpu(uint32_t cpu)
        {
            if (thread_state_)
                nd::renderer_host::SetActiveCpu(thread_state_, cpu);
        }

        struct XHostThread::Impl
        {
            std::mutex lock;
            std::condition_variable cv;
            bool done = false;
        };

        XHostThread::~XHostThread() = default;

        void XHostThread::Entry(void* p)
        {
            auto* self = static_cast<XHostThread*>(p);
            auto impl = self->impl_;
            self->thread_state_ = static_cast<cpu::ThreadState*>(nd::renderer_host::AdoptThread(self->name_.c_str()));
            t_xthread = self;
            self->host_fn_();
            t_xthread = nullptr;
            std::lock_guard lock(impl->lock);
            impl->done = true;
            impl->cv.notify_all();
        }

        X_STATUS XHostThread::Create()
        {
            impl_ = std::make_shared<Impl>();
            nd::renderer_host::StartThread(&XHostThread::Entry, this, name_.c_str());
            return X_STATUS_SUCCESS;
        }

        X_STATUS XHostThread::Wait(uint32_t, uint32_t, uint32_t, uint64_t*)
        {
            if (!impl_)
                return X_STATUS_SUCCESS;
            std::unique_lock lock(impl_->lock);
            impl_->cv.wait(lock, [&] { return impl_->done; });
            return X_STATUS_SUCCESS;
        }
    }
}

// ---------------------------------------------------------------------------
// The renderer
// ---------------------------------------------------------------------------
namespace
{
    std::unique_ptr<xe::Memory> s_memory;
    std::unique_ptr<xe::cpu::Processor> s_processor;
    std::unique_ptr<xe::kernel::KernelState> s_kernel;
    std::unique_ptr<xe::gpu::GraphicsSystem> s_graphics;
    uint32_t s_resolutionScale = 1;   // rendering resolution = 1280x720 x this

#if GAME_ND
    // The picture's shape if one is chosen (21:9 as such screens have it: 2560x1080), else 0.
    float ChosenAspect()
    {
        const int pick = nd::options::Ultrawide();
        return pick == 2 ? 64.0f / 27 : pick == 3 ? 32.0f / 9 : 0;
    }
#endif

    // Width / height of the main monitor (16:9 if unknown).
    float ScreenAspect()
    {
#if GAME_ND
        if (const float chosen = ChosenAspect(); chosen != 0)
            return chosen;
#endif
#if XE_PLATFORM_WIN32
        int x, y, w, h;
        if (!nd::os::GameDisplayRect(x, y, w, h))
            w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
        if (w > 0 && h > 0)
            return float(w) / float(h);
#endif
        return 16.0f / 9.0f;
    }
    const char* s_backend = "Vulkan";
    std::atomic<bool> s_running{ false };

#if XE_PLATFORM_WIN32
    // The game window: Xenia's Win32 window and app context, on their own UI thread.
    struct GameWindow : xe::ui::WindowListener
    {
        std::unique_ptr<xe::ui::Win32WindowedAppContext> app;
        std::unique_ptr<xe::ui::Window> window;
        std::mutex lock;
        std::condition_variable cv;
        bool ready = false, ok = false;

        void OnClosing(xe::ui::UIEvent&) override
        {
            nd::renderer_host::Log("Window closed: exiting");
            nd::renderer_host::ExitProcess();
        }

        static void Thread(void* p)
        {
            auto* self = static_cast<GameWindow*>(p);
            self->app = std::make_unique<xe::ui::Win32WindowedAppContext>(GetModuleHandleW(nullptr), SW_SHOWNORMAL);
            bool ok = self->app->Initialize();
            if (ok)
            {
                uint32_t height = s_resolutionScale >= 2 ? 1080 : 720;
                float aspect = nd::options::Widescreen() ? std::max(16.0f / 9.0f, ScreenAspect()) : 16.0f / 9.0f;
                self->window = xe::ui::Window::Create(*self->app, "NeverDead (recompiled)", uint32_t(height * aspect + 0.5f),
                                                      height);
                ok = self->window && (self->window->AddListener(self), self->window->Open());
                // On the chosen display (neverdead.ini monitor): centred there, so
                // fullscreen (which uses the window's display) goes there too.
                int mx, my, mw, mh;
                bool chosen = ok && !nd::options::Monitor().empty() && nd::os::GameDisplayRect(mx, my, mw, mh);
                int sx, sy, sw, shh;
                if (ok && nd::options::RememberWindow() && nd::options::SavedWindow(sx, sy, sw, shh))
                {
                    // The last size and position, when its centre is still on a display
                    // (and on the chosen one, if a display is chosen).
                    POINT centre{ sx + sw / 2, sy + shh / 2 };
                    HMONITOR on = MonitorFromPoint(centre, MONITOR_DEFAULTTONULL);
                    MONITORINFO mi{ sizeof(mi) };
                    bool fits = on && GetMonitorInfoW(on, &mi);
                    if (fits && chosen)
                        fits = mi.rcMonitor.left == mx && mi.rcMonitor.top == my;
                    if (fits)
                    {
                        HWND hwnd = static_cast<xe::ui::Win32Window*>(self->window.get())->hwnd();
                        SetWindowPos(hwnd, nullptr, sx, sy, sw, shh, SWP_NOZORDER | SWP_NOACTIVATE);
                        chosen = false;
                        char text[128];
                        std::snprintf(text, sizeof(text), "Window: restored %dx%d at %d,%d", sw, shh, sx, sy);
                        nd::renderer_host::Log(text);
                    }
                }
                if (chosen)
                {
                    HWND hwnd = static_cast<xe::ui::Win32Window*>(self->window.get())->hwnd();
                    RECT r;
                    GetWindowRect(hwnd, &r);
                    int ww = std::min<int>(r.right - r.left, mw), wh = std::min<int>(r.bottom - r.top, mh);
                    SetWindowPos(hwnd, nullptr, mx + (mw - ww) / 2, my + (mh - wh) / 2, ww, wh,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
            }
            {
                std::lock_guard l(self->lock);
                self->ready = true;
                self->ok = ok;
                self->cv.notify_all();
            }
            if (ok)
                self->app->RunMainMessageLoop();
            nd::renderer_host::ExitProcess();
        }

        // Repaints the window at 60 Hz from its own thread (WM_PAINT), so presentation
        // never depends on a single paint request getting through.
        static void RepaintThread(void* p)
        {
            auto* self = static_cast<GameWindow*>(p);
            // Repaint at (a little above) the guest vblank rate, so the window
            // shows every frame at 120/144 FPS too (it was a fixed 16 ms).
            auto next = std::chrono::steady_clock::now();
            for (;;)
            {
                uint32_t hz = std::max<uint32_t>(xe::gpu::nd_vsync_hz.load(), 60);
                next += std::chrono::microseconds(1000000 / (hz + hz / 8));
                auto now = std::chrono::steady_clock::now();
                if (next < now)
                    next = now;
                else
                    std::this_thread::sleep_until(next);
                if (self->window)
                    self->window->RequestPaint();
                // About once a second: remember the window's size and position once
                // it has stayed put (windowed only: not fullscreen, minimised or maximised).
                static auto lastWindowCheck = std::chrono::steady_clock::now();
                static RECT lastRect{}, savedRect{};
                if (self->window && nd::options::RememberWindow() && now - lastWindowCheck > std::chrono::seconds(1))
                {
                    lastWindowCheck = now;
                    HWND hwnd = static_cast<xe::ui::Win32Window*>(self->window.get())->hwnd();
                    RECT rc;
                    if (hwnd && !IsIconic(hwnd) && !IsZoomed(hwnd) && (GetWindowLongW(hwnd, GWL_STYLE) & WS_CAPTION) &&
                        GetWindowRect(hwnd, &rc))
                    {
                        if (EqualRect(&rc, &lastRect) && !EqualRect(&rc, &savedRect))
                        {
                            savedRect = rc;
                            nd::options::SetSavedWindow(rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top);
                        }
                        lastRect = rc;
                    }
                }
#if ND_HAVE_D3D12
                // Every 10 s: draws skipped while their shader was compiling.
                static auto lastReport = std::chrono::steady_clock::now();
                static uint64_t reported = 0;
                if (now - lastReport > std::chrono::seconds(10))
                {
                    lastReport = now;
                    uint64_t skipped = xe::gpu::d3d12::nd_skipped_draws.load();
                    if (skipped != reported)
                    {
                        char text[128];
                        std::snprintf(text, sizeof(text), "Renderer: %llu draws skipped while their shaders compiled (%llu in total)",
                                      (unsigned long long)(skipped - reported), (unsigned long long)skipped);
                        nd::renderer_host::Log(text);
                        reported = skipped;
                    }
                }
#endif
            }
        }

        bool Open()
        {
            nd::renderer_host::StartThread(&GameWindow::Thread, this, "UI");
            std::unique_lock l(lock);
            cv.wait(l, [&] { return ready; });
            return ok;
        }
    };
    GameWindow* s_window = nullptr;

    // ---- Settings overlay (F1) and FPS counter, drawn with Xenia's Dear ImGui ----
    std::unique_ptr<xe::ui::ImmediateDrawer> s_immediateDrawer;
    std::unique_ptr<xe::ui::ImGuiDrawer> s_imgui;

    // The settings overlay's fonts: a real UI font rasterised large (Xenia's
    // own is a 10 px bitmap font, blurry when scaled up), regular + bold.
    constexpr float kOverlayFontPx = 32.0f;
    ImFont* s_fontRegular = nullptr;
    ImFont* s_fontBold = nullptr;
    ImFont* s_fontPlain = nullptr, *s_fontWorn = nullptr;   // the F1 menu's lettering, and its worn heading
    void LoadOverlayFonts(ImGuiIO& io)
    {
        static const char* kRegular[] = {
            "C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\arial.ttf", "C:\\Windows\\Fonts\\tahoma.ttf",
            "/usr/share/fonts/google-noto/NotoSans-Regular.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf",
            "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
            "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        };
        static const char* kBold[] = {
            "C:\\Windows\\Fonts\\segoeuib.ttf", "C:\\Windows\\Fonts\\arialbd.ttf", "C:\\Windows\\Fonts\\tahomabd.ttf",
            "/usr/share/fonts/google-noto/NotoSans-Bold.ttf", "/usr/share/fonts/noto/NotoSans-Bold.ttf",
            "/usr/share/fonts/truetype/noto/NotoSans-Bold.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
        };
        static const ImWchar kRanges[] = { 0x0020, 0x00FF, 0x2013, 0x2026, 0x2190, 0x2193, 0 };
        auto load = [&](const char* const* list, size_t n, int detail = 1) -> ImFont* {
            for (size_t i = 0; i < n; i++)
                if (std::filesystem::exists(list[i]))
                {
                    ImFontConfig cfg;
                    cfg.OversampleH = 2;
                    cfg.OversampleV = 1;
                    if (ImFont* f = io.Fonts->AddFontFromFileTTF(list[i], kOverlayFontPx * detail, &cfg, kRanges))
                    {
                        f->Scale = 1.0f / detail;   // the same size, sharper when drawn large
                        return f;
                    }
                }
            return nullptr;
        };
        s_fontRegular = load(kRegular, sizeof(kRegular) / sizeof(kRegular[0]));
        s_fontBold = load(kBold, sizeof(kBold) / sizeof(kBold[0]));
        if (!s_fontBold)
            s_fontBold = s_fontRegular;
        // The F1 menu: broad, heavy lettering as in the game's own menus (and the
        // launcher), and the same for its heading, worn below.
        static const char* kPlain[] = { "C:\\Windows\\Fonts\\verdanab.ttf", "C:\\Windows\\Fonts\\arialbd.ttf",
                                        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf", "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
                                        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" };
        s_fontPlain = load(kPlain, sizeof(kPlain) / sizeof(kPlain[0]), 2);
        s_fontWorn = load(kPlain, sizeof(kPlain) / sizeof(kPlain[0]), 3);
        if (s_fontWorn)
        {
            // Worn in the font picture itself, letter by letter, before it is uploaded.
            unsigned char* pixels = nullptr;
            int width = 0, height = 0;
            io.Fonts->GetTexDataAsAlpha8(&pixels, &width, &height);
            for (const ImFontGlyph& g : s_fontWorn->Glyphs)
            {
                const int x0 = int(g.U0 * width + 0.5f), y0 = int(g.V0 * height + 0.5f), x1 = int(g.U1 * width + 0.5f),
                          y1 = int(g.V1 * height + 0.5f);
                if (!g.Visible || x1 <= x0 || y1 <= y0)
                    continue;
                nd::ink::Mask m(x1 - x0, y1 - y0);
                for (int y = 0; y < m.h; y++)
                    for (int x = 0; x < m.w; x++)
                        m.At(x, y) = pixels[size_t(y0 + y) * width + x0 + x] / 255.0f;
                nd::ink::Wear(m, s_fontWorn->FontSize * 0.82f, g.Codepoint);
                for (int y = 0; y < m.h; y++)
                    for (int x = 0; x < m.w; x++)
                        pixels[size_t(y0 + y) * width + x0 + x] = uint8_t(m.At(x, y) * 255);
            }
        }
        nd::renderer_host::Log(s_fontRegular ? "Overlay: UI font loaded" : "Overlay: no UI font found - Xenia's bitmap font");
    }
    std::atomic<bool> s_overlayOpen{ false };
    std::atomic<float> s_quitHold{ -1.0f };   // pause menu quit hint (SetQuitHold)
    class OverlayDialog;
    OverlayDialog* s_overlay = nullptr;   // UI thread only
    bool s_nisUnsupported = false;        // UI thread only

    // Achievement pop-ups and icons (UI thread only).
    constexpr double kPopupSeconds = 6.0;
    bool s_popupActive = false;
    nd::achievements::Achievement s_popup;
    std::chrono::steady_clock::time_point s_popupStart;
    std::map<uint32_t, std::unique_ptr<xe::ui::ImmediateTexture>> s_icons;

    xe::ui::ImmediateTexture* AchievementIcon(uint32_t imageId)
    {
        auto it = s_icons.find(imageId);
        if (it != s_icons.end())
            return it->second.get();
        std::unique_ptr<xe::ui::ImmediateTexture> texture;
        auto png = nd::achievements::Image(imageId);
        int w = 0, h = 0, n = 0;
        if (!png.empty() && s_immediateDrawer)
            if (stbi_uc* rgba = stbi_load_from_memory(png.data(), int(png.size()), &w, &h, &n, 4))
            {
                texture = s_immediateDrawer->CreateTexture(uint32_t(w), uint32_t(h),
                                                           xe::ui::ImmediateTextureFilter::kLinear, false, rgba);
                stbi_image_free(rgba);
            }
        auto* raw = texture.get();
        s_icons[imageId] = std::move(texture);
        return raw;
    }

    // The splash: the project's picture over the window while the game starts behind it.
    constexpr double kSplashShown = 4.0, kSplashFade = 0.8;
    bool s_splash = false;
    std::chrono::steady_clock::time_point s_splashStart{};   // its first picture on the screen
    std::unique_ptr<xe::ui::ImmediateTexture> s_splashPicture;

    // The F1 menu's paint (launcher/ink.h). Painted on another thread as the game
    // starts, made into textures the first time the menu opens (UI thread).
    constexpr float kInkScale = 1.5f;   // the strokes' and boxes' pixels per unit of the 1920 x 1080 layout
    struct InkArt { nd::ink::Image row, tab, arrow, check, value, button; };
    struct InkTextures { std::unique_ptr<xe::ui::ImmediateTexture> row, tab, arrow, check, value, button; };
    std::future<InkArt> s_inkArt;
    std::unique_ptr<InkTextures> s_ink;

    // The whole page but its words: the wall of old paper, the band, the strip, the ink,
    // and at the upper right a hole torn in it, where the game shows through.
    struct InkPage { int w = 0, h = 0; nd::ink::Image image; };
    std::future<InkPage> s_pageJob;
    std::unique_ptr<xe::ui::ImmediateTexture> s_page;
    int s_pageW = 0, s_pageH = 0;   // the window it was painted for

    InkPage PaintPage(int window_w, int window_h)
    {
        using namespace nd::ink;
        InkPage page;
        page.w = window_w, page.h = window_h;
        // Never larger than 1080 lines: it is paper, and the words are drawn over it.
        const float shrink = std::min(1.0f, 1080.0f / window_h);
        const int w = std::max(16, int(std::lround(window_w * shrink))), h = std::max(16, int(std::lround(window_h * shrink)));
        const float k = std::min(w / 1920.0f, h / 1080.0f), ox = (w / k - 1920) * 0.5f, oy = (h / k - 1080) * 0.5f;   // units
        Image& out = page.image;
        out = Wall(w, h);
        auto blend = [&](int x, int y, Colour c, float a) {
            if (x < 0 || y < 0 || x >= w || y >= h || a <= 0)
                return;
            a = std::min(a, 1.0f);
            uint8_t* p = &out.rgba[(size_t(y) * w + x) * 4];
            p[0] = uint8_t(p[0] + (c.r - p[0]) * a);
            p[1] = uint8_t(p[1] + (c.g - p[1]) * a);
            p[2] = uint8_t(p[2] + (c.b - p[2]) * a);
        };
        auto paint = [&](const Image& m, int x0, int y0, float strength = 1) {
            for (int y = 0; y < m.h; y++)
                for (int x = 0; x < m.w; x++)
                {
                    const uint8_t* p = &m.rgba[(size_t(y) * m.w + x) * 4];
                    blend(x0 + x, y0 + y, Colour{ p[0], p[1], p[2] }, p[3] / 255.0f * strength);
                }
        };
        auto px = [&](float units) { return int(std::lround(units * k)); };
        auto splat = [&](float radius, uint32_t seed, float x, float y, float way) {
            const Image m = Tint(Splat(px(radius), seed, way), kPurple);
            paint(m, px(ox + x) - m.w / 2, px(oy + y) - m.h / 2);
        };
        for (int y = 0; y < px(oy); y++)
            for (int x = 0; x < w; x++)
                blend(x, y, kYellow, 1);
        paint(Tint(Band(w, k, -ox), kYellow, 0.12f, 4, k), 0, px(oy));
        splat(88, 5, 1300, 560, 2.5f);
        for (int y = 0; y < h; y++)
            for (int x = std::max(0, px(ox + 1240)); x < w; x++)
            {
                const float ux = (x + 0.5f) / k - ox - 1288, uy = (y + 0.5f) / k - oy;
                const float left = ux - 26 - (Fbm(uy / 90 + 9, 1, 31, 4) - 0.5f) * 74 - (Fbm(uy / 8 + 99, 2, 32, 2) - 0.5f) * 8 - uy * 0.035f;
                const float foot = 648 - uy + (Fbm(ux / 60 + 9, 3, 33, 4) - 0.5f) * 16 + (Fbm(ux / 8 + 99, 4, 34, 2) - 0.5f) * 8;
                const float in = std::min(left, foot), rim = 2 + (left < foot ? 8 : 2) * Noise((ux + uy) / 17, (ux - uy) / 40, 35);
                blend(x, y, Colour{ 0, 0, 0 }, 0.6f * Clamp01(1 + in / 22));
                blend(x, y, Colour{ 226, 216, 192 }, Clamp01(in * k));
                if (const float through = Clamp01((in - rim) * k); through > 0)
                {
                    const float shade = 0.55f * Clamp01(1 - (in - rim) / 26);   // the paper's shadow on the game
                    blend(x, y, Colour{ 0, 0, 0 }, through);
                    out.rgba[(size_t(y) * w + x) * 4 + 3] = uint8_t(255 * (1 - through * (1 - shade)));
                }
            }
        splat(26, 8, 1868, 668, 0.4f);
        // Black paint for the help to stand on, and the strip for what the section holds.
        paint(Tint(Box(px(586), px(160), 12), kBlack), px(ox + 1292), px(oy + 674), 0.78f);
        paint(Tint(Strip(px(1080 + ox), px(38), 6), kChalk, 0.30f, 6, k), 0, px(oy + 204));
        return page;
    }
    void StartPage(int w, int h)
    {
        if (w > 0 && h > 0)
            s_pageJob = std::async(std::launch::async, PaintPage, w, h);
    }
    std::unique_ptr<xe::ui::ImmediateTexture> InkTexture(const nd::ink::Image& m)
    {
        return s_immediateDrawer->CreateTexture(uint32_t(m.w), uint32_t(m.h), xe::ui::ImmediateTextureFilter::kLinear, false, m.rgba.data());
    }
    // The page for a window of this size. While the window is being resized the one
    // before is stretched; only the very first is waited for.
    xe::ui::ImmediateTexture* Page(int w, int h)
    {
        if (!s_immediateDrawer)
            return nullptr;
        if (!s_page && !s_pageJob.valid())
            StartPage(w, h);
        if (s_pageJob.valid() && (!s_page || s_pageJob.wait_for(std::chrono::seconds(0)) == std::future_status::ready))
        {
            InkPage page = s_pageJob.get();
            s_page = InkTexture(page.image);
            s_pageW = page.w, s_pageH = page.h;
        }
        if (!s_pageJob.valid() && (w != s_pageW || h != s_pageH))
            StartPage(w, h);
        return s_page.get();
    }

    void PaintInk()
    {
        if (s_window && s_window->window)
            StartPage(int(s_window->window->GetActualPhysicalWidth()), int(s_window->window->GetActualPhysicalHeight()));
        s_inkArt = std::async(std::launch::async, [] {
            using namespace nd::ink;
            constexpr Colour kWhite{ 255, 255, 255 };   // coloured when it is drawn
            auto px = [](float units) { return int(units * kInkScale); };
            InkArt a;
            a.row = Tint(Stroke(px(924), px(59), 3), kWhite, 0.16f, 3, kInkScale);
            a.tab = Tint(Stroke(px(298), px(56), 21), kWhite, 0.16f, 21, kInkScale);
            a.arrow = Tint(Box(px(36), px(35), 3), kWhite, 0.25f, 3, kInkScale);
            a.check = Tint(Box(px(110), px(35), 6), kWhite, 0.25f, 6, kInkScale);
            a.value = Tint(Box(px(276), px(35), 6), kWhite, 0.25f, 6, kInkScale);
            a.button = Tint(Box(px(286), px(46), 7), kWhite, 0.3f, 7, kInkScale);
            return a;
        });
    }
    InkTextures* Ink()
    {
        if (!s_ink && s_inkArt.valid() && s_immediateDrawer)
        {
            InkArt a = s_inkArt.get();
            s_ink = std::make_unique<InkTextures>();
            s_ink->row = InkTexture(a.row), s_ink->tab = InkTexture(a.tab), s_ink->arrow = InkTexture(a.arrow);
            s_ink->check = InkTexture(a.check), s_ink->value = InkTexture(a.value), s_ink->button = InkTexture(a.button);
        }
        return s_ink.get();
    }

    bool PopupPending()
    {
        return s_popupActive || (nd::options::AchievementPopups() && nd::achievements::HasPopup());
    }

    // Post-processing from the options (UI thread).
    void ApplyPostProcessing()
    {
        xe::gpu::nd_film_grain = float(nd::options::FilmGrain()) / 100.0f;
        xe::gpu::nd_force_aniso = nd::options::AnisotropicFiltering();
#if GAME_ND
        static_assert(nd::effects::kCount == xe::gpu::kNdEffectCount);
        for (int i = 0; i < nd::effects::kCount; i++)
            xe::gpu::nd_effect_strength[i] = float(nd::options::Effect(i)) / 100.0f;
#endif
#if ND_HAVE_D3D12
        xe::gpu::d3d12::nd_async_pipelines = nd::options::AsyncShaders();
        xe::gpu::d3d12::nd_brightness = nd::options::Brightness();
        xe::gpu::d3d12::nd_contrast = nd::options::Contrast();
        xe::gpu::d3d12::nd_gamma = nd::options::Gamma();
        xe::gpu::d3d12::nd_saturation = nd::options::Saturation();
        xe::gpu::d3d12::nd_screen_filter = nd::options::ScreenFilter();
        xe::gpu::d3d12::nd_screen_filter_strength = nd::options::ScreenFilterStrength();
#endif
        if (!s_graphics)
            return;
        if (auto* cp = s_graphics->command_processor())
            cp->SetDesiredSwapPostEffect(xe::gpu::CommandProcessor::SwapPostEffect(nd::options::Antialiasing()));
        if (auto* presenter = s_graphics->presenter())
        {
            auto config = presenter->GetGuestOutputPaintConfigFromUIThread();
            config.SetEffect(xe::ui::Presenter::GuestOutputPaintConfig::Effect(nd::options::Filter()));
            config.SetNisSharpness(float(nd::options::Sharpness()) / 100.0f);
            presenter->SetGuestOutputPaintConfigFromUIThread(config);
            s_nisUnsupported = !presenter->IsNisSupported();
        }
    }

    class OverlayDialog final : public xe::ui::ImGuiDialog
    {
    public:
        explicit OverlayDialog(xe::ui::ImGuiDrawer* drawer) : ImGuiDialog(drawer) {}

    protected:
        void OnClose() override { s_overlay = nullptr; }

        void OnDraw(ImGuiIO& io) override
        {
            // Readable at any window size (Xenia's font is 10 px).
            float scale = std::max(1.5f, io.DisplaySize.y / 540.0f);
            // Text the size Xenia's 10 px font had at this scale (a touch larger
            // for the UI font's shorter letters).
            io.FontGlobalScale = s_fontRegular ? scale * 11.0f / kOverlayFontPx : scale;
            if (s_fontRegular)
                io.FontDefault = s_fontRegular;

            UpdateFps();
            if (nd::options::ShowFps() && !s_overlayOpen)   // the menu shows it itself
            {
                ImGui::SetNextWindowPos(ImVec2(8 * scale, 8 * scale));
                ImGui::SetNextWindowBgAlpha(0.45f);
                ImGui::Begin("##fps", nullptr,
                             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                                 ImGuiWindowFlags_NoNav);
                ImGui::TextColored(ImVec4(1.0f, 0.816f, 0.047f, 1.0f), "%.0f FPS", fps_);
                ImGui::End();
            }

            if (s_splash)
                DrawSplash(io);

            DrawPopup(io, scale);

            if (s_overlayOpen)
            {
                FeedPad(io);
                DrawSettings(io, scale);
            }
            else
            {
                s_settingsShown = false;
                DrawQuitHint(io, scale);
                DrawPhoto(io, scale);
            }

            if (!s_overlayOpen && !nd::options::ShowFps() && !s_splash && !PopupPending() && s_quitHold < 0 &&
                !nd::photo::Active() && nd::photo::Toast().empty())
                Close();
        }

    private:
        static void DrawSplash(ImGuiIO& io)
        {
            const auto now = std::chrono::steady_clock::now();
            if (s_splashStart == std::chrono::steady_clock::time_point{})
            {
                int w = 0, h = 0, n = 0;
                if (stbi_uc* rgba = stbi_load_from_memory(nd::splash_art::Data(), int(nd::splash_art::Size()), &w, &h, &n, 4))
                {
                    s_splashPicture = s_immediateDrawer->CreateTexture(uint32_t(w), uint32_t(h), xe::ui::ImmediateTextureFilter::kLinear, false, rgba);
                    stbi_image_free(rgba);
                }
                s_splashStart = now;
                nd::renderer_host::Log("Splash: on screen");
            }
            const double t = std::chrono::duration<double>(now - s_splashStart).count();
            if (t >= kSplashShown + kSplashFade || !s_splashPicture)
            {
                s_splash = false;
                s_splashPicture.reset();
                nd::renderer_host::Log("Splash: gone");
                return;
            }
            // The whole window, black where its shape differs from the picture's (16:9).
            const float a = float(std::clamp(1.0 - (t - kSplashShown) / kSplashFade, 0.0, 1.0));
            const ImVec2 d = io.DisplaySize;
            const float w = std::min(d.x, d.y * 1672 / 941), h = w * 941 / 1672;
            ImDrawList* dl = ImGui::GetForegroundDrawList();
            dl->AddRectFilled(ImVec2(0, 0), d, IM_COL32(0, 0, 0, int(a * 255)));
            dl->AddImage(reinterpret_cast<ImTextureID>(s_splashPicture.get()), ImVec2((d.x - w) * 0.5f, (d.y - h) * 0.5f),
                         ImVec2((d.x + w) * 0.5f, (d.y + h) * 0.5f), ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, int(a * 255)));
        }

        // Controller navigation for the F1 menu: every connected controller drives it
        // (d-pad or left stick: in the sections up / down choose one, right or A goes into
        // its options; there up / down move through them and on to the buttons at the
        // foot, left / right change the lit one; B goes back to the sections, then closes;
        // LB / RB change section from anywhere; the right stick scrolls). Back + Start
        // opens and closes it (input.cpp).
        static inline int s_tabCurrent = 0, s_tabRequest = -1, s_tabCount = 1;
        static inline uint16_t s_padPrev = 0;
        static inline bool s_padFocus = false, s_settingsShown = false;
        static inline int s_rowStep = 0;            // left / right on the lit option, this frame
        static inline int s_focusRow = 0, s_focusSection = 0;   // frames left to move the cursor there
        static inline int s_sectionLit = -1;        // the section under the cursor
        // The stops the controller makes going down: each option (and each line of the
        // key list), then the buttons at the foot. A stop can hold several items side by side.
        static inline int s_stopNow = -1, s_stopCount = 0;      // being drawn; last frame's number of them
        static inline int s_stopOn = -1, s_colOn = 0, s_colsOn = 1;   // where the cursor is
        static inline int s_stopWant = -1, s_colWant = 0;       // where it goes this frame
        static inline int s_pendingVert = 0;
        static inline float s_padScroll = 0;
        static inline bool s_padBack = false;   // B pressed this frame with a list or pop-up open
        static inline bool s_menuClose = false;
        static inline int s_questionFrom = 0;   // the foot button whose question is open

        static void FeedPad(ImGuiIO& io)
        {
            io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
            io.KeyRepeatDelay = 0.45f;   // a slow tap moves one row, not two
            nd::HostPadState p;
            if (nd::OverlayPadState(p))
                io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            else
                io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
            // Which way the d-pad or the left stick points: one axis at a time, so pushing
            // the stick down a little crooked doesn't also change an option.
            static int s_side = 0, s_vert = 0;
            static double s_sideNext = 0, s_vertNext = 0;
            const int reachX = s_side ? 11000 : 17000, reachY = s_vert ? 11000 : 17000;
            const bool mostlyX = std::abs(int(p.lx)) > std::abs(int(p.ly));
            int vert = (p.buttons & 0x0002) ? 1 : (p.buttons & 0x0001) ? -1
                       : !mostlyX && p.ly < -reachY ? 1 : !mostlyX && p.ly > reachY ? -1 : 0;
            int side = vert ? 0 : (p.buttons & 0x0004) ? -1 : (p.buttons & 0x0008) ? 1
                       : mostlyX && p.lx < -reachX ? -1 : mostlyX && p.lx > reachX ? 1 : 0;
            // One step when it is pressed, then repeats while held.
            const double time = ImGui::GetTime();
            auto step = [time](int now, int& before, double& next, double repeat) {
                bool fresh = now != before, go = now && (fresh || time >= next);
                if (go || fresh)
                    next = time + (fresh ? 0.4 : repeat);
                before = now;
                return go ? now : 0;
            };
            const bool sideFresh = side != s_side;
            const int goSide = step(side, s_side, s_sideNext, 0.09), goVert = step(vert, s_vert, s_vertNext, 0.12);

            // The menu has its own order: the sections, the options from top to bottom, the
            // buttons at the foot. ImGui picks whatever is nearest on the screen, which
            // jumped between them; it only moves inside an open list, a pop-up and a
            // slider being dragged.
            const bool free = !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
            s_rowStep = 0;
            if (free && (goSide || goVert || p.buttons))
            {
                ImGui::GetCurrentContext()->NavDisableHighlight = false;   // the controller's cursor, not the mouse's
                ImGui::GetCurrentContext()->NavDisableMouseHover = true;
            }
            if (free && s_focusRow > 0)
            {
                if (goVert)
                    s_pendingVert = goVert;   // still on its way into the options: move once there
            }
            else if (free)
            {
                const int down = goVert ? goVert : s_pendingVert, foot = s_stopCount - 1;
                s_pendingVert = 0;
                if (s_sectionLit >= 0 || s_focusSection > 0)   // the sections down the left
                {
                    if (goSide > 0)
                        s_focusRow = 2, s_focusSection = 0;
                    else if (down > 0 && s_tabCurrent == s_tabCount - 1)
                        s_stopWant = foot, s_colWant = 0, s_focusSection = 0;
                    else if (down)
                    {
                        s_tabRequest = std::max(s_tabCurrent + down, 0);
                        s_focusSection = 2;
                    }
                }
                else if (s_stopOn < 0)   // nowhere: to the sections
                {
                    if (down || goSide)
                        s_focusSection = 2;
                }
                else if (down)
                {
                    if (s_stopOn + down < 0)
                        s_focusSection = 2;
                    else if (s_stopOn + down <= foot)
                        s_stopWant = s_stopOn + down, s_colWant = s_stopOn == foot ? 0 : s_colOn;
                }
                else if (goSide && s_rowFocusNext)
                    s_rowStep = goSide;
                else if (goSide < 0 && s_colOn == 0)
                    s_focusSection = 2;
                else if (goSide)
                    s_stopWant = s_stopOn, s_colWant = std::clamp(s_colOn + goSide, 0, s_colsOn - 1);
            }
            const bool guided = !free;
            io.AddKeyEvent(ImGuiKey_GamepadFaceDown, (p.buttons & 0x1000) != 0);
            io.AddKeyEvent(ImGuiKey_GamepadFaceRight, (p.buttons & 0x2000) != 0);
            io.AddKeyEvent(ImGuiKey_GamepadDpadUp, guided && goVert < 0);
            io.AddKeyEvent(ImGuiKey_GamepadDpadDown, guided && goVert > 0);
            io.AddKeyEvent(ImGuiKey_GamepadDpadLeft, guided && goSide < 0);
            io.AddKeyEvent(ImGuiKey_GamepadDpadRight, guided && goSide > 0);
            // The right stick scrolls the options (a list that is open: as the mouse wheel).
            s_padScroll = free && std::abs(int(p.ry)) > 9000 ? -p.ry / 32767.0f * ImGui::GetFontSize() * 40 * io.DeltaTime : 0.0f;
            if (!free && std::abs(int(p.ry)) > 9000)
                io.AddMouseWheelEvent(0, p.ry / 32767.0f * 0.35f);

            uint16_t pressed = p.buttons & ~s_padPrev;
            s_padPrev = p.buttons;
            if (pressed & 0x0100)   // LB
                s_tabRequest = (s_tabCurrent + s_tabCount - 1) % s_tabCount;
            if (pressed & 0x0200)   // RB
                s_tabRequest = (s_tabCurrent + 1) % s_tabCount;
            if (pressed & 0x0300)
            {
                const bool sections = s_sectionLit >= 0 || s_focusSection > 0;
                s_focusRow = sections ? 0 : 2, s_focusSection = sections ? 2 : 0;
            }
            s_padBack = (pressed & 0x2000) && ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
            // B with nothing open or being edited: back to the sections, then out of the menu.
            if ((pressed & 0x2000) && free)
            {
                if (s_stopOn >= 0 && s_sectionLit < 0 && s_focusSection == 0)
                    s_focusSection = 2, s_focusRow = 0, s_stopWant = -1;
                else
                    nd::renderer::ToggleOverlay();
            }
            if (pressed)
                s_padFocus = true;
        }

        void UpdateFps()
        {
            auto now = std::chrono::steady_clock::now();
            uint32_t frames = s_graphics && s_graphics->command_processor() ? s_graphics->command_processor()->nd_swap_count() : 0;
            double dt = std::chrono::duration<double>(now - fpsStart_).count();
            if (dt >= 0.5)
            {
                fps_ = (frames - fpsFrames_) / dt;
                fpsFrames_ = frames;
                fpsStart_ = now;
            }
        }

        void DrawPopup(ImGuiIO& io, float scale)
        {
            if (!s_popupActive)
            {
                if (!nd::options::AchievementPopups())
                {
                    nd::achievements::Achievement skip;
                    while (nd::achievements::PopPopup(skip)) {}
                    return;
                }
                if (!nd::achievements::PopPopup(s_popup))
                    return;
                s_popupActive = true;
                s_popupStart = std::chrono::steady_clock::now();
            }
            double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - s_popupStart).count();
            if (t >= kPopupSeconds)
            {
                s_popupActive = false;
                return;
            }
            float alpha = float(std::min({ t / 0.3, (kPopupSeconds - t) / 0.5, 1.0 }));
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8 * scale);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2 * scale);   // a yellow edge (as the launcher)
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.816f, 0.047f, 0.9f));
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 24 * scale), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
            ImGui::SetNextWindowBgAlpha(0.85f);
            ImGui::Begin("##achievement", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                             ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav |
                             ImGuiWindowFlags_NoSavedSettings);
            if (auto* icon = AchievementIcon(s_popup.imageId))
            {
                float size = 40 * scale;
                ImGui::Image(reinterpret_cast<ImTextureID>(icon), ImVec2(size, size));
                ImGui::SameLine();
            }
            ImGui::BeginGroup();
            ImGui::TextColored(ImVec4(1.0f, 0.816f, 0.047f, 1.0f), "Achievement unlocked - %uG", s_popup.gamerscore);
            ImGui::TextUnformatted(s_popup.name.c_str());
            if (!s_popup.description.empty())
                ImGui::TextDisabled("%s", s_popup.description.c_str());
            ImGui::EndGroup();
            ImGui::End();
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(3);
        }

        void DrawAchievements(float scale)
        {
            auto list = nd::achievements::List();
            if (list.empty())
            {
                ImGui::TextDisabled("No achievement data found in default.xex");
                return;
            }
            uint32_t unlocked = 0, score = 0, total = 0;
            for (auto& a : list)
            {
                total += a.gamerscore;
                if (a.unlocked)
                {
                    unlocked++;
                    score += a.gamerscore;
                }
            }
            BeginRows("achievements");
            char summary[64];
            std::snprintf(summary, sizeof(summary), "%u of %zu  %u/%uG", unlocked, list.size(), score, total);
            Row("Unlocked", "How many achievements you have, and their score.");
            Bar(total ? float(score) / total : 0.0f, summary);
            bool popups = nd::options::AchievementPopups();
            if (RowCheck("Pop-ups", &popups, "Shows a pop-up when you unlock an achievement."))
                nd::options::SetAchievementPopups(popups);
            EndRows();
            ImGui::Spacing();
            ImGui::SetCursorPosX(U(kTextX));
            ImGui::BeginChild("##achievements", ImVec2(0, 0), false, ImGuiWindowFlags_NoNav);
            Scroll();
            for (auto& a : list)
            {
                if (auto* icon = AchievementIcon(a.imageId))
                {
                    ImVec4 tint = a.unlocked ? ImVec4(1, 1, 1, 1) : ImVec4(0.35f, 0.35f, 0.35f, 1);
                    ImGui::Image(reinterpret_cast<ImTextureID>(icon), ImVec2(28 * scale, 28 * scale), ImVec2(0, 0),
                                 ImVec2(1, 1), tint);
                    ImGui::SameLine();
                }
                ImGui::BeginGroup();
                bool hide = !a.unlocked && a.secret;
                if (a.unlocked)
                    ImGui::Text("%s  (%uG)", a.name.c_str(), a.gamerscore);
                else
                    ImGui::TextDisabled("%s  (%uG)", hide ? "Secret achievement" : a.name.c_str(), a.gamerscore);
                const std::string& text = a.unlocked ? a.description : a.lockedDescription;
                if (!hide && !text.empty())
                    ImGui::TextDisabled("%s", text.c_str());
                if (a.unlocked && a.unlockTime)
                {
                    std::time_t t = std::time_t(a.unlockTime);
                    char when[32] = {};
                    if (std::tm* tm = std::localtime(&t))
                        std::strftime(when, sizeof(when), "%d %b %Y %H:%M", tm);
                    ImGui::TextDisabled("Unlocked %s", when);
                }
                ImGui::EndGroup();
            }
            ImGui::EndChild();
        }

        static void Scroll()   // the right stick, in the window being drawn
        {
            if (s_padScroll != 0)
                ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + s_padScroll, 0.0f, ImGui::GetScrollMaxY()));
        }

        // Keyboard bindings, two keys per action: click one, press a key. Right click
        // clears it. The action's other keys stay as they are.
        static void DrawKeyboard()
        {
            namespace kb = nd::keybinds;
            static int capture = -1, captureSlot = 0;   // the action and which of its keys
            static bool held[kb::kKeyCount];
            static bool openKeys = false;
            BeginRows("bindings");
            if (RowButton("Key bindings", openKeys ? "Hide" : "Show", "Which key or mouse button does what."))
                openKeys = !openKeys;
            EndRows();
            if (!openKeys)
            {
                capture = -1;
                return;
            }
#if XE_PLATFORM_WIN32
            if (capture >= 0)
            {
                // The first key that goes down after the click (keys already held,
                // like the Enter that pressed the button, don't count).
                for (int k = 0; k < kb::kKeyCount; k++)
                {
                    bool down = (GetAsyncKeyState(kb::kKeys[k].vk) & 0x8000) != 0;
                    if (down && !held[k] && capture >= 0)
                    {
                        nd::options::SetKeyBinding(capture, kb::WithKey(nd::options::KeyBinding(capture), captureSlot, kb::kKeys[k].name));
                        capture = -1;
                    }
                    held[k] = down;
                }
            }
#endif
            const float indent = U(kTextX);
            ImGui::Indent(indent);
            if (ImGui::BeginTable("keys", 1 + kb::kKeySlots, ImGuiTableFlags_SizingFixedFit))
            {
                for (int i = 0; i < kb::kActionCount; i++)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(kb::kActions[i].label);
                    const std::vector<std::string> keys = kb::Names(nd::options::KeyBinding(i));
                    for (int slot = 0; slot < kb::kKeySlots; slot++)
                    {
                        ImGui::TableNextColumn();
                        const bool waiting = capture == i && captureSlot == slot;
                        std::string text = waiting ? "Press a key..." : slot < int(keys.size()) ? keys[slot] : "-";
                        text += "##key" + std::to_string(i) + "_" + std::to_string(slot);
                        if (ImGui::Button(text.c_str(), ImVec2(ImGui::GetFontSize() * 8.4f, 0)))
                        {
                            capture = waiting ? -1 : i;
                            captureSlot = slot;
#if XE_PLATFORM_WIN32
                            for (int k = 0; k < kb::kKeyCount; k++)
                                held[k] = (GetAsyncKeyState(kb::kKeys[k].vk) & 0x8000) != 0;
#endif
                        }
                        Stop(slot);
                        if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                        {
                            nd::options::SetKeyBinding(i, kb::WithKey(nd::options::KeyBinding(i), slot, "NONE"));
                            capture = -1;
                        }
                    }
                }
                ImGui::EndTable();
            }
            // Mouse buttons: each presses a controller button.
            ImGui::Spacing();
            ImGui::TextDisabled("Mouse buttons");
            if (ImGui::BeginTable("mouse", 4, ImGuiTableFlags_SizingFixedFit))
            {
                for (int b = 0; b < 5; b++)
                {
                    if (b % 2 == 0)
                        ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(kb::kMouseButtons[b].label);
                    ImGui::TableNextColumn();
                    std::string bound = nd::options::MouseBinding(b);
                    int pick = 0;
                    for (int c = 0; c < kb::kPadChoiceCount; c++)
                        if (bound == kb::kPadChoices[c].name)
                            pick = c;
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 8.4f);
                    std::string id = "##mouse" + std::to_string(b);
                    const bool openList = ImGui::BeginCombo(id.c_str(), kb::kPadChoices[pick].label);
                    if (!openList)
                        Stop(b % 2);
                    else
                    {
                        if (b % 2 == 0)
                            s_stopNow++;   // counted, so the order doesn't shift while the list is open
                        for (int c = 0; c < kb::kPadChoiceCount; c++)
                            if (ListItem(kb::kPadChoices[c].label, c == pick))
                                nd::options::SetMouseBinding(b, kb::kPadChoices[c].name);
                        ImGui::EndCombo();
                    }
                }
                ImGui::EndTable();
            }
            if (ImGui::Button("Reset keyboard and mouse to defaults"))
            {
                for (int i = 0; i < kb::kActionCount; i++)
                    nd::options::SetKeyBinding(i, kb::kActions[i].fallback);
                for (int b = 0; b < 5; b++)
                    nd::options::SetMouseBinding(b, kb::kMouseButtons[b].fallback);
                capture = -1;
            }
            Stop();
            ImGui::TextDisabled("Each action can have two keys. Click one, then press a key; right click clears it.");
            ImGui::Unindent(indent);
        }

        // Photo mode's controls (bottom left) and messages such as "Screenshot saved"
        // (top middle). Screenshots are taken from the game's output, without these.
        static void DrawPhoto(ImGuiIO& io, float scale)
        {
            std::string toast = nd::photo::Toast();
            auto st = nd::photo::GetStatus();
            if (!st.active && toast.empty())
                return;
            ApplyStyle(scale);
            float em = ImGui::GetFontSize();
            const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                                           ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings;
            if (!toast.empty())
            {
                ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, em * 1.5f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
                ImGui::SetNextWindowBgAlpha(0.85f);
                ImGui::Begin("##toast", nullptr, flags);
                ImGui::TextUnformatted(toast.c_str());
                ImGui::End();
            }
            if (!st.active)
                return;
            ImGui::SetNextWindowPos(ImVec2(em, io.DisplaySize.y - em), ImGuiCond_Always, ImVec2(0.0f, 1.0f));
            ImGui::SetNextWindowBgAlpha(0.55f);
            ImGui::Begin("##photo", nullptr, flags);
            ImGui::TextColored(ImVec4(1.0f, 0.816f, 0.047f, 1.0f), "PHOTO MODE");
            ImGui::SameLine();
            ImGui::TextDisabled("  FOV %.0f%s", st.fov, st.fast ? "  - fast" : "");
            ImGui::Spacing();
            auto row = [](const char* what, const char* keys, const char* pad) {
                ImGui::TextUnformatted(what);
                ImGui::SameLine(ImGui::GetFontSize() * 7);
                ImGui::TextDisabled("%s", keys);
                ImGui::SameLine(ImGui::GetFontSize() * 17);
                ImGui::TextDisabled("%s", pad);
            };
            row("Move", "WASD", "Left stick");
            row("Look", "Mouse", "Right stick");
            row("Up / down", "E / Q", "RB / LB");
            row("Faster", "Hold Shift", "Hold L3");
            row("Zoom in / out", "Left / right click", "RT / LT");
            row(st.hudHidden ? "Show HUD" : "Hide HUD", "Y", "Y");
            row("Screenshot", "Space or F12", "A");
            row("Reset camera", "X", "X");
            row("Exit", "Esc or F5", "B or L3 + R3");
            ImGui::End();
        }

        // Pause menu: "Hold Back to quit to desktop", with the hold's progress.
        static void DrawQuitHint(ImGuiIO& io, float scale)
        {
            float progress = s_quitHold;
            if (progress < 0)
                return;
            ApplyStyle(scale);
            float em = ImGui::GetFontSize();
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y - em * 2.5f), ImGuiCond_Always,
                                    ImVec2(0.5f, 1.0f));
            ImGui::SetNextWindowBgAlpha(progress > 0 ? 0.9f : 0.6f);
            ImGui::Begin("##quit", nullptr,
                         ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                             ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings);
            // A small "exit door" icon: a frame with an arrow out of it.
            ImDrawList* draw = ImGui::GetWindowDrawList();
            ImVec2 p = ImGui::GetCursorScreenPos();
            float s = em, t = std::max(1.0f, em * 0.09f);
            ImU32 col = ImGui::GetColorU32(progress > 0 ? ImVec4(1.0f, 0.816f, 0.047f, 1.0f) : ImVec4(0.92f, 0.92f, 0.93f, 1.0f));
            draw->AddLine(ImVec2(p.x + s * 0.55f, p.y + s * 0.1f), ImVec2(p.x + s * 0.1f, p.y + s * 0.1f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.1f, p.y + s * 0.1f), ImVec2(p.x + s * 0.1f, p.y + s * 0.9f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.1f, p.y + s * 0.9f), ImVec2(p.x + s * 0.55f, p.y + s * 0.9f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.38f, p.y + s * 0.5f), ImVec2(p.x + s * 0.95f, p.y + s * 0.5f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.75f, p.y + s * 0.3f), ImVec2(p.x + s * 0.95f, p.y + s * 0.5f), col, t);
            draw->AddLine(ImVec2(p.x + s * 0.75f, p.y + s * 0.7f), ImVec2(p.x + s * 0.95f, p.y + s * 0.5f), col, t);
            ImGui::Dummy(ImVec2(s, s));
            ImGui::SameLine();
            auto pads = nd::ConnectedControllers();
            bool keyboard = std::all_of(pads.begin(), pads.end(), [](const std::string& n) { return n.empty(); });
            ImGui::Text("Hold %s to quit to desktop", keyboard ? "Backspace" : "Back");
            if (progress > 0)
            {
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(1.0f, 0.816f, 0.047f, 1.0f));
                ImGui::ProgressBar(std::min(progress, 1.0f), ImVec2(-FLT_MIN, em * 0.3f), "");
                ImGui::PopStyleColor();
            }
            ImGui::End();
        }

        // ---- Settings window (F1) ----
        // The sections, the open one's option rows, and the lit row's explanation at
        // the right. Anything added that isn't a Row... needs Stop() after it, or
        // the controller can't reach it.

        // The overlay's look; sizes follow the font scale (the text is scaled
        // with FontGlobalScale, which leaves padding and rounding alone).
        static void ApplyStyle(float scale)
        {
            static float applied = 0;
            if (applied == scale)
                return;
            applied = scale;
            ImGuiStyle& st = ImGui::GetStyle();
            st = ImGuiStyle();
            // Square and thin-lined.
            st.WindowRounding = 0;
            st.ChildRounding = 0;
            st.FrameRounding = 0;
            st.PopupRounding = 0;
            st.GrabRounding = 0;
            st.TabRounding = 0;
            st.ScrollbarRounding = 0;
            st.ScrollbarSize = 8;
            st.PopupBorderSize = 1;
            st.WindowBorderSize = 0;
            st.FrameBorderSize = 0;
            st.WindowPadding = ImVec2(16, 12);
            st.FramePadding = ImVec2(8, 4);
            st.ItemSpacing = ImVec2(10, 6);
            st.ItemInnerSpacing = ImVec2(6, 4);
            st.GrabMinSize = 10;
            st.WindowTitleAlign = ImVec2(0.0f, 0.5f);
            ImVec4* c = st.Colors;
            // Black, yellow and purple, as the launcher.
            auto rgb = [](int r, int g, int b, float a = 1.0f) { return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a); };
            const ImVec4 bg = rgb(16, 13, 6, 0.97f), panel = rgb(52, 46, 32), panelHi = rgb(104, 46, 176), yellow = rgb(255, 208, 12),
                         yellowHi = rgb(255, 236, 96), text = rgb(244, 242, 236), dim = rgb(168, 158, 136);
            c[ImGuiCol_Text] = text;
            c[ImGuiCol_TextDisabled] = dim;
            c[ImGuiCol_WindowBg] = bg;
            c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
            c[ImGuiCol_PopupBg] = rgb(16, 13, 6, 0.98f);
            c[ImGuiCol_Border] = rgb(120, 98, 20);
            c[ImGuiCol_FrameBg] = panel;
            c[ImGuiCol_FrameBgHovered] = panelHi;
            c[ImGuiCol_FrameBgActive] = panelHi;
            c[ImGuiCol_CheckMark] = yellow;
            c[ImGuiCol_SliderGrab] = yellow;
            c[ImGuiCol_SliderGrabActive] = yellowHi;
            c[ImGuiCol_Button] = panel;
            c[ImGuiCol_ButtonHovered] = panelHi;
            c[ImGuiCol_ButtonActive] = panelHi;
            c[ImGuiCol_Header] = panelHi;
            c[ImGuiCol_HeaderHovered] = panelHi;
            c[ImGuiCol_HeaderActive] = panelHi;
            c[ImGuiCol_Separator] = panel;
            c[ImGuiCol_PlotHistogram] = yellow;
            c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
            c[ImGuiCol_ScrollbarGrab] = rgb(168, 158, 136, 0.6f);
            c[ImGuiCol_ScrollbarGrabHovered] = yellow;
            c[ImGuiCol_ScrollbarGrabActive] = yellow;
            c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.72f);
            c[ImGuiCol_NavHighlight] = yellow;   // the controller's cursor
            st.ScaleAllSizes(scale / 1.5f);
        }

        // ---- Paint on old paper, after the game's own menus and as the launcher ----
        static constexpr ImU32 kYellow = IM_COL32(255, 208, 12, 255), kPurple = IM_COL32(104, 46, 176, 255), kInk = IM_COL32(10, 8, 10, 255),
                               kChalk = IM_COL32(232, 232, 228, 255), kWhite = IM_COL32(244, 242, 236, 255), kGrey = IM_COL32(168, 158, 136, 255);
        // The launcher's measures (ink_ui.h), in units of the 1920 x 1080 layout: the text
        // is 25 of them, so they follow it wherever rows are drawn.
        static constexpr float kEm = 25, kRowH = 61, kTextX = 76, kValueX = 508, kValueW = 356, kArrow = 36, kGap = 4, kBoxH = 35;
        static constexpr float kRowEm = kRowH / kEm;
        static float U(float units) { return units * ImGui::GetFontSize() / kEm; }
        static ImFont* PlainFont() { return s_fontPlain ? s_fontPlain : ImGui::GetFont(); }
        static ImVec2 Measure(ImFont* font, float size, const char* text, float wrap = 0)
        {
            return font->CalcTextSizeA(size, FLT_MAX, wrap, text);
        }
        // Lettering `size` pixels to the em (ImGui counts the whole line); y is its middle.
        // align: 0 from x, 1 around it, 2 up to it. Smaller if it is wider than room.
        static constexpr float kLine = 1.215f;
        static void Write(ImDrawList* dl, ImFont* font, float size, float x, float y, ImU32 col, const char* text, int align = 0, float room = FLT_MAX)
        {
            size *= kLine;
            float w = Measure(font, size, text).x;
            if (w > room)
                size *= room / w, w = room;
            dl->AddText(font, size, ImVec2(x - w * 0.5f * align, y - size * 0.527f), col, text);
        }
        static void Picture(ImDrawList* dl, const std::unique_ptr<xe::ui::ImmediateTexture>& t, ImVec2 lo, ImVec2 hi, ImU32 col, float part = 1)
        {
            if (t)
                dl->AddImage(reinterpret_cast<ImTextureID>(t.get()), lo, ImVec2(lo.x + (hi.x - lo.x) * part, hi.y), ImVec2(0, 0), ImVec2(part, 1), col);
        }
        static void Arrow(ImDrawList* dl, ImVec2 c, float s, int dir, ImU32 col)
        {
            const ImVec2 tip(c.x + dir * s * 0.6f, c.y), in(c.x - dir * s * 0.15f, c.y);
            const ImVec2 up(c.x - dir * s * 0.7f, c.y - s * 0.8f), low(c.x - dir * s * 0.7f, c.y + s * 0.8f);
            if (dir > 0)
                dl->AddTriangleFilled(up, tip, in, col), dl->AddTriangleFilled(in, tip, low, col);
            else
                dl->AddTriangleFilled(up, in, tip, col), dl->AddTriangleFilled(in, low, tip, col);
        }

        // ---- Options: white words, the value in painted boxes; the chosen one has a brush stroke under it ----
        static inline ImVec2 s_rowAt;            // the next row's top left
        static inline float s_rowWidth = 0, s_valueX = 0;
        static inline bool s_rowLit = false;
        static inline ImGuiID s_rowId = 0, s_rowFocus = 0, s_rowFocusNext = 0, s_rowFirst = 0;
        static inline bool s_rowSeen = false;   // an option was drawn this frame
        static inline const char* s_rowLabel = "";      // the option being drawn
        static inline std::string s_cursorOn;           // the option under the cursor, for the trace
        static inline std::string s_hint;               // the lit row's help, for the black box at the right

        static bool BeginRows(const char* id)
        {
            ImGui::PushID(id);
            s_rowAt = ImGui::GetCursorScreenPos();
            s_rowWidth = ImGui::GetContentRegionAvail().x;
            return true;
        }
        static void EndRows()
        {
            ImGui::SetCursorScreenPos(s_rowAt);
            ImGui::Dummy(ImVec2(1, 1));
            ImGui::PopID();
        }

        // A row: the label, then the control drawn at the cursor this leaves.
        static void Row(const char* label, const char* help = nullptr)
        {
            const float h = U(kRowH);
            const ImVec2 lo = s_rowAt, hi(lo.x + s_rowWidth, lo.y + h);
            const float mid = lo.y + h * 0.5f;
            s_rowId = ImGui::GetID(label);
            s_rowLabel = label;
            // One lit row: the controller's, or the mouse's once the mouse moves.
            s_rowLit = ImGui::GetCurrentContext()->NavDisableMouseHover
                           ? s_rowFocus == s_rowId
                           : ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(lo, hi);
            if (s_rowLit && help)
                s_hint = help;
            s_valueX = lo.x + U(kValueX);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (InkTextures* art = Ink(); art && s_rowLit)
                Picture(dl, art->row, ImVec2(lo.x, mid - U(29.5f)), ImVec2(lo.x + U(924), mid + U(29.5f)), kYellow);
            Write(dl, PlainFont(), U(s_rowLit ? 29.0f : 27.0f), lo.x + U(kTextX), mid, s_rowLit ? kInk : kWhite, label, 0, U(kValueX - kTextX - 14));
            ImGui::SetCursorScreenPos(ImVec2(s_valueX, mid - ImGui::GetFrameHeight() * 0.5f));
            s_rowAt.y = hi.y;
        }
        static void FocusItem()   // the controller's cursor to the item just drawn
        {
            ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            ImGui::GetCurrentContext()->NavDisableHighlight = false;
            ImGui::GetCurrentContext()->NavDisableMouseHover = true;
        }
        // After an item the controller can stop at; col > 0 is beside the one before.
        static void Stop(int col = 0)
        {
            if (col == 0)
                s_stopNow++;
            if (s_stopWant == s_stopNow && (col == 0 || col == s_colWant))
            {
                FocusItem();
                ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
            }
            if (ImGui::IsItemFocused())
                s_stopOn = s_stopNow, s_colOn = col, s_colsOn = col + 1;
            else if (s_stopOn == s_stopNow)
                s_colsOn = std::max(s_colsOn, col + 1);
        }
        static void RowItem()   // after a row's control: follow the controller's cursor
        {
            Stop();
            if (!s_rowSeen)
            {
                s_rowSeen = true;
                s_rowFirst = s_rowId;
                if (s_focusRow > 0)
                {
                    s_focusRow--;
                    FocusItem();
                }
            }
            if (ImGui::IsItemFocused())
            {
                s_rowFocusNext = s_rowId;
                s_cursorOn = s_rowLabel;
            }
        }
        static int RowStep() { return s_rowFocus == s_rowId ? s_rowStep : 0; }
        static float RowMiddle() { return s_rowAt.y - U(kRowH) * 0.5f; }   // of the row just begun
        // The two arrows, `inner` units apart.
        static void Arrows(float inner)
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            InkTextures* art = Ink();
            const float y = RowMiddle(), right = s_valueX + U(kArrow + kGap + inner + kGap);
            for (int side : { -1, 1 })
            {
                const float x = side < 0 ? s_valueX : right;
                if (art)
                    Picture(dl, art->arrow, ImVec2(x, y - U(kBoxH / 2)), ImVec2(x + U(kArrow), y + U(kBoxH / 2)), s_rowLit ? kInk : kChalk);
                Arrow(dl, ImVec2(x + U(kArrow / 2), y), U(13), side, s_rowLit ? kYellow : kInk);
            }
        }
        static constexpr float kInner = kValueW - 2 * (kArrow + kGap), kCheckW = 110;
        static void RowValue(const char* text, bool check = false)
        {
            const float inner = check ? kCheckW : kInner, x = s_valueX + U(kArrow + kGap), y = RowMiddle();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            Arrows(inner);
            if (InkTextures* art = Ink())
                Picture(dl, check ? art->check : art->value, ImVec2(x, y - U(kBoxH / 2)), ImVec2(x + U(inner), y + U(kBoxH / 2)), s_rowLit ? kInk : kChalk);
            Write(dl, PlainFont(), U(22), x + U(inner / 2), y, s_rowLit ? kWhite : kInk, text, 1, U(inner - 14));
        }
        // How far along something is: white paint over a dark box, the words across both.
        static void Bar(float part, const char* text)
        {
            const float x = s_valueX + U(kArrow + kGap), y = RowMiddle(), w = U(kInner), h = U(kBoxH / 2);
            part = std::clamp(part, 0.0f, 1.0f);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (InkTextures* art = Ink())
            {
                Picture(dl, art->value, ImVec2(x, y - h), ImVec2(x + w, y + h), s_rowLit ? kInk : IM_COL32(40, 37, 30, 255));
                if (part > 0.02f)
                    Picture(dl, art->value, ImVec2(x, y - h), ImVec2(x + w, y + h), kChalk, part);
            }
            // Black with an edge of paint, so it reads on both halves.
            for (int i = 0; i < 8; i++)
                Write(dl, PlainFont(), U(21), x + w * 0.5f + std::cos(i * 0.7854f) * U(2.4f), y + std::sin(i * 0.7854f) * U(2.4f), kChalk, text, 1, w);
            Write(dl, PlainFont(), U(21), x + w * 0.5f, y, kInk, text, 1, w);
        }

        static bool RowCheck(const char* label, bool* v, const char* help = nullptr)
        {
            Row(label, help);
            ImGui::PushID(label);
            bool changed = ImGui::InvisibleButton("##v", ImVec2(U(2 * (kArrow + kGap) + kCheckW), ImGui::GetFrameHeight()));
            RowItem();
            changed |= RowStep() != 0;
            if (changed)
                *v = !*v;
            RowValue(*v ? "On" : "Off", true);
            ImGui::PopID();
            return changed;
        }

        // The mouse on the two arrows: -1 or 1 if one was pressed. Leaves the cursor
        // between them. The controller passes them by.
        static int ArrowButtons()
        {
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const ImVec2 size(U(kArrow), ImGui::GetFrameHeight());
            int step = 0;
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (ImGui::InvisibleButton("##prev", size))
                step = -1;
            ImGui::SetCursorScreenPos(ImVec2(at.x + U(kValueW - kArrow), at.y));
            if (ImGui::InvisibleButton("##next", size))
                step = 1;
            ImGui::PopItemFlag();
            ImGui::SetCursorScreenPos(ImVec2(at.x + U(kArrow + kGap), at.y));
            return step;
        }
        // One choice of an open list, with the brush stroke under the one pointed at.
        static bool ListItem(const char* text, bool current)
        {
            for (int c : { ImGuiCol_Text, ImGuiCol_Header, ImGuiCol_HeaderHovered, ImGuiCol_HeaderActive, ImGuiCol_NavHighlight })
                ImGui::PushStyleColor(c, ImVec4(0, 0, 0, 0));
            ImGui::PushFont(PlainFont());
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(U(10), U(14)));
            const bool picked = ImGui::Selectable(("      " + std::string(text) + "      ").c_str(), current);   // room for the stroke's ends
            ImGui::PopStyleVar();
            ImGui::PopFont();
            ImGui::PopStyleColor(5);
            const bool hot = ImGui::GetCurrentContext()->NavDisableMouseHover ? ImGui::IsItemFocused() : ImGui::IsItemHovered();
            const ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (InkTextures* art = Ink(); art && hot)
            {
                // Its dry left end keeps its size however long the words are.
                const float end = 0.25f, x = lo.x + std::min((hi.y - lo.y) * 298 / 56 * end, (hi.x - lo.x) * end);
                const auto id = reinterpret_cast<ImTextureID>(art->tab.get());
                dl->AddImage(id, lo, ImVec2(x, hi.y), ImVec2(0, 0), ImVec2(end, 1), kYellow);
                dl->AddImage(id, ImVec2(x, lo.y), hi, ImVec2(end, 0), ImVec2(1, 1), kYellow);
            }
            Write(dl, PlainFont(), U(kEm) / kLine, lo.x + U(44), (lo.y + hi.y) * 0.5f, hot ? kInk : current ? kYellow : kWhite, text);
            return picked;
        }

        // The arrows step through the choices; the value itself opens the list.
        static bool RowCombo(const char* label, int* index, const char* const* items, int count, const char* help = nullptr)
        {
            Row(label, help);
            ImGui::PushID(label);
            int pick = *index;
            if (int step = ArrowButtons())
                pick = (pick + count + step) % count;
            ImGui::SetNextItemWidth(U(kInner));
            for (int c : { ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_NavHighlight })
                ImGui::PushStyleColor(c, ImVec4(0, 0, 0, 0));
            bool open = ImGui::BeginCombo("##v", "", ImGuiComboFlags_NoArrowButton | ImGuiComboFlags_HeightLarge);
            if (!open)
            {
                RowItem();
                if (int step = RowStep())
                    pick = (pick + count + step) % count;
            }
            else
            {
                s_rowFocusNext = s_rowId;
                s_stopOn = ++s_stopNow, s_colOn = 0, s_colsOn = 1;
            }
            ImGui::PopStyleColor(4);
            if (open)
            {
                for (int i = 0; i < count; i++)
                {
                    ImGui::PushID(i);
                    if (ListItem(items[i], i == *index))
                        pick = i;
                    if (i == *index)
                        ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
            bool changed = pick != *index;
            *index = pick;
            RowValue(items[std::clamp(pick, 0, count - 1)]);
            ImGui::PopID();
            return changed;
        }

        // A bar of white paint to drag, the number across it. step: how far the arrows go.
        static bool Slider(const char* id, int* v, int lo, int hi, const char* format = "%d", int step = 0)
        {
            ImGui::PushID(id);
            int go = ArrowButtons();
            ImGui::SetNextItemWidth(U(kInner));
            for (int c : { ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive, ImGuiCol_NavHighlight,
                           ImGuiCol_SliderGrab, ImGuiCol_SliderGrabActive })
                ImGui::PushStyleColor(c, ImVec4(0, 0, 0, 0));
            ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 1.0f);
            bool changed = ImGui::SliderInt("##v", v, lo, hi, "", ImGuiSliderFlags_NoInput);
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(6);
            RowItem();
            if (!go)
                go = RowStep();
            if (go)
            {
                *v = std::clamp(*v + go * (step ? step : std::max(1, (hi - lo) / 100)), lo, hi);
                changed = true;
            }
            char text[32];
            std::snprintf(text, sizeof(text), format, *v);
            Arrows(kInner);
            Bar(float(*v - lo) / float(hi - lo), text);
            ImGui::PopID();
            return changed;
        }

        // A button: black words on a painted box, yellow when it is chosen.
        static bool PaintButton(const char* label, float width = 0)
        {
            const float size = U(23), h = U(46);
            const float w = std::max({ width, U(170), Measure(PlainFont(), size * kLine, label).x + U(52) });
            const ImVec2 lo = ImGui::GetCursorScreenPos(), hi(lo.x + w, lo.y + h);
            const bool pressed = ImGui::InvisibleButton(label, ImVec2(w, h));
            const bool hot = ImGui::IsItemHovered() || (ImGui::IsItemFocused() && ImGui::GetIO().NavVisible);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (InkTextures* art = Ink())
                Picture(dl, art->button, lo, hi, hot ? kYellow : kChalk);
            Write(dl, PlainFont(), size, (lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f, kInk, label, 1);
            return pressed;
        }
        static bool RowButton(const char* label, const char* button, const char* help = nullptr)
        {
            Row(label, help);
            ImGui::PushID(label);
            const float w = std::max(U(170), Measure(PlainFont(), U(22) * kLine, button).x + U(48)), y = RowMiddle();
            const bool pressed = ImGui::InvisibleButton("##v", ImVec2(w, ImGui::GetFrameHeight()));
            RowItem();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (InkTextures* art = Ink())
                Picture(dl, art->value, ImVec2(s_valueX, y - U(kBoxH / 2)), ImVec2(s_valueX + w, y + U(kBoxH / 2)), s_rowLit ? kInk : kChalk);
            Write(dl, PlainFont(), U(22), s_valueX + w * 0.5f, y, s_rowLit ? kWhite : kInk, button, 1);
            ImGui::PopID();
            return pressed;
        }

        static void Note(const char* text)
        {
            const float size = U(21);
            const ImVec2 at(s_rowAt.x + U(kTextX), s_rowAt.y);
            const float wrap = s_rowWidth - U(kTextX + 20);
            ImGui::GetWindowDrawList()->AddText(PlainFont(), size, at, kYellow, text, nullptr, wrap);   // needs attention
            s_rowAt.y += Measure(PlainFont(), size, text, wrap).y + U(8);
        }

        // A question over the menu, its title on a brush stroke. End with EndQuestion if it is open.
        static bool BeginQuestion(const char* id)
        {
            const float em = ImGui::GetFontSize();
            ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(em * 1.6f, em * 1.3f));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, std::max(1.0f, em / 10));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1.0f, 0.816f, 0.047f, 1.0f));
            const bool open = ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar |
                                                                      ImGuiWindowFlags_NoMove);
            ImGui::PopStyleColor();
            ImGui::PopStyleVar(2);
            if (!open)
                return false;
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float size = U(32), w = Measure(PlainFont(), size * kLine, id).x, y = at.y + U(30);
            if (InkTextures* art = Ink())
                Picture(dl, art->row, ImVec2(at.x, y - U(34)), ImVec2(at.x + w + U(170), y + U(34)), kYellow);
            Write(dl, PlainFont(), size, at.x + U(64), y, kInk, id);
            ImGui::Dummy(ImVec2(w + U(170), U(74)));
            return true;
        }
        // Its buttons. The controller starts on Cancel, and B is Cancel (ImGui's own
        // "back" leaves these open).
        static bool EndQuestion(const char* yes)
        {
            ImGui::Dummy(ImVec2(1, ImGui::GetFontSize() * 0.4f));
            const bool agreed = PaintButton(yes);
            ImGui::SameLine();
            const bool cancel = PaintButton("Cancel") || s_padBack;
            ImGui::SetItemDefaultFocus();
            if (agreed || cancel)
            {
                ImGui::CloseCurrentPopup();
                s_stopWant = s_stopCount - 1, s_colWant = s_questionFrom;   // the cursor back to the button that asked
            }
            ImGui::EndPopup();
            return agreed;
        }

#if GAME_FR
        // Jet's look (outfit.cpp): his armour's panels and plates, his skin.
        void TabCharacter()
        {
            ImGui::TextDisabled("Jet Brody's look - changes straight away.");
            ImGui::Spacing();
            if (!BeginRows("character"))
                return;
            {
                static const char* kColours[] = { "Original", "Red", "Blue", "Black", "White", "Green", "Purple", "Pink", "Fire" };
                int suit = nd::options::OutfitColour();
                if (RowCombo("Suit colour", &suit, kColours, 9, "Recolours the red panels on Jet's armour."))
                {
                    nd::options::SetOutfitColour(suit);
                    nd::renderer::RecheckTextures();
                }
                static const char* kShades[] = { "Original", "Darker", "Lighter" };
                int shade = std::min(nd::options::HairColour(), 2);
                if (RowCombo("Plate shade", &shade, kShades, 3, "Darkens or lightens the grey plates of Jet's armour."))
                {
                    nd::options::SetHairColour(shade);
                    nd::renderer::RecheckTextures();
                }
                static const char* kSkin[] = { "Original", "Pale", "Tan", "Brown", "Dark", "Alien green", "Alien blue",
                                               "Alien grey", "Alien purple", "Alien red", "Gold", "Inferno" };
                int skin = nd::options::SkinColour();
                if (RowCombo("Skin colour", &skin, kSkin, 12, "Jet's skin tone (face and head). Inferno: charred, glowing like embers - pairs with the Fire suit."))
                {
                    nd::options::SetSkinColour(skin);
                    nd::renderer::RecheckTextures();
                }
            }
            EndRows();
        }
#endif

        void TabGeneral()
        {
            if (!BeginRows("general"))
                return;
            {
                static const int kIds[] = { 0, 1, 3, 4, 5, 6 };
                static const char* kNames[] = { "Automatic (Windows)", "English", "Deutsch", "Fran\xC3\xA7" "ais",
                                                "Espa\xC3\xB1" "ol", "Italiano" };
                int setting = nd::options::LanguageSetting(), pick = 0;
                for (int i = 0; i < 6; i++)
                    if (kIds[i] == setting)
                        pick = i;
                if (RowCombo("Language", &pick, kNames, 6, "Text and speech. Takes effect at the next start."))
                    nd::options::SetLanguage(kIds[pick]);
            }
#if !GAME_FNC
            {
                static const char* kNames[] = { "Automatic", "Xbox", "PlayStation", "Keyboard / mouse" };
                int pick = nd::options::ButtonPrompts();
                if (RowCombo("Button prompts", &pick, kNames, 4,
#if GAME_FR
                             "Automatic: keyboard and mouse keys with no controller connected, PlayStation symbols "
                             "with a PlayStation controller, Xbox otherwise. Changes straight away."))
#else
                             "Automatic: keyboard and mouse with no controller connected at startup, PlayStation "
                             "symbols with a PlayStation controller, Xbox otherwise. Takes effect at the next start."))
#endif
                    nd::options::SetButtonPrompts(pick);
            }
#endif
            bool showFps = nd::options::ShowFps();
            if (RowCheck("FPS counter", &showFps, "Shows the frame rate while you play."))
                nd::options::SetShowFps(showFps);
#if GAME_WET
            EndRows();
            TabMusic();
            if (!BeginRows("general2"))
                return;
#endif
            bool skip = nd::options::SkipIntro();
            if (RowCheck("Skip intro movies", &skip, "Straight to the title screen at startup (no logo and legal movies)."))
                nd::options::SetSkipIntro(skip);
            bool backups = nd::options::SaveBackups();
            if (RowCheck("Back up saves at start", &backups,
                         "Each start copies the saves and achievements to game\\hdd\\save-backups; the last 10 are kept."))
                nd::options::SetSaveBackups(backups);
            EndRows();
        }

        // Your music (music.cpp), in the General tab.
        void TabMusic()
        {
            ImGui::Spacing();
            ImGui::TextDisabled("Your music");
            if (!BeginRows("music"))
                return;
            static const char* kModes[] = { "Off (the game's music)", "When the game plays music", "All the time" };
            int mode = nd::options::MusicMode();
            if (RowCombo("Play your songs", &mode, kModes, 3,
                         "Songs from your music folder instead of the game's: a new one each time the game's music "
                         "starts (fading out when it stops), or one after another all the time. Turn the game's own "
                         "music volume down in its Options menu."))
            {
                nd::options::SetMusicMode(mode);
                if (mode)
                    nd::music::Start();
            }
            if (mode)
            {
                int volume = nd::options::MusicVolume(), pick = volume;
                Row("Volume");
                Slider("##musicvol", &pick, 0, 100, "%d%%");
                if (pick != volume)
                    nd::options::SetMusicVolume(pick);
                bool shuffle = nd::options::MusicShuffle();
                if (RowCheck("Shuffle", &shuffle))
                {
                    nd::options::SetMusicShuffle(shuffle);
                    nd::music::Rescan();
                }
                auto st = nd::music::GetStatus();
                Row("Now playing", "Media keys work too: next, previous, play / pause.");
                if (st.tracks == 0)
                    ImGui::TextDisabled("No songs yet - add MP3, M4A, FLAC, WAV or WMA files to the folder");
                else
                    ImGui::TextUnformatted(st.playing ? (st.paused ? ("(paused) " + st.title).c_str() : st.title.c_str())
                                                      : "(waiting for the game's music)");
                Row("");
                if (ImGui::Button("Previous"))
                    nd::music::Previous();
                ImGui::SameLine();
                if (ImGui::Button(st.paused ? "Play" : "Pause"))
                    nd::music::TogglePause();
                ImGui::SameLine();
                if (ImGui::Button("Next"))
                    nd::music::Next();
                Row("Folder", "Change it in the launcher or neverdead.ini music_folder.");
                ImGui::TextDisabled("%s (%d songs)", st.folder.c_str(), st.tracks);
                Row("");
                if (ImGui::Button("Open the folder"))
                {
#if XE_PLATFORM_WIN32
                    std::error_code ec;
                    std::filesystem::path folder = std::filesystem::u8path(st.folder);
                    std::filesystem::create_directories(folder, ec);
                    ShellExecuteW(nullptr, L"open", folder.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
                }
                ImGui::SameLine();
                if (ImGui::Button("Look for new songs"))
                    nd::music::Rescan();
            }
            EndRows();
        }

        void TabDisplay()
        {
            if (!BeginRows("display"))
                return;
            bool fullscreen = s_window && s_window->window && s_window->window->IsFullscreen();
            if (RowCheck("Borderless fullscreen", &fullscreen, "Fills the screen. F11 does the same."))
            {
                // Not while painting: switching resizes the swap chain the
                // presenter is drawing into (that crashed in the driver).
                s_window->app->CallInUIThreadDeferred([fullscreen] { s_window->window->SetFullscreen(fullscreen); });
                nd::options::SetFullscreen(fullscreen);
            }
            {
                bool remember = nd::options::RememberWindow();
                if (RowCheck("Remember window", &remember, "The window reopens at the size and position you left it."))
                    nd::options::SetRememberWindow(remember);
            }
            {
                static const char* kNames[] = { "720p (original)", "1440p", "2160p (4K)" };
                int pick = nd::options::ResolutionScale() - 1;
                if (RowCombo("Resolution", &pick, kNames, 3, "The game renders at this resolution; takes effect at the next start."))
                    nd::options::SetResolutionScale(pick + 1);
                if (nd::options::ResolutionScale() != nd::options::RunningResolutionScale())
                    Note("Restart the game to change the resolution.");
            }
#if GAME_ND
            {
                static const char* const kNames[] = { "16:9 (original)", "Automatic", "21:9", "32:9" };
                int pick = nd::options::Ultrawide();
                if (RowCombo("Picture shape", &pick, kNames, 4, "Wider screens see more at the sides. Menus stay in the middle. Sharpest after a restart."))
                    nd::options::SetUltrawide(pick);
            }
#endif
#if GAME_DS || GAME_FR
            {
                bool wide = nd::options::Widescreen();
                if (RowCheck("Widescreen / ultrawide", &wide, "Fills 21:9 and 32:9 screens with a wider view in play. Sharpest after a restart."))
                    nd::options::SetWidescreen(wide);
                if (wide)
                {
                    bool hud = nd::options::WidescreenHud();
                    if (RowCheck("HUD in the middle", &hud, "Keeps the HUD and menus 16:9 in the middle of a wider screen."))
                        nd::options::SetWidescreenHud(hud);
                }
            }
#endif
#if GAME_SH
            {
                bool wide = nd::options::Widescreen();
                if (RowCheck("Widescreen / ultrawide", &wide, "Fills 21:9 and 32:9 screens with a wider view. The game is told the screen's shape when it starts."))
                    nd::options::SetWidescreen(wide);
                if (wide != nd::options::RunningWidescreen())
                    Note("Restart the game to change this.");
            }
#endif
#if GAME_WET
            bool wide = nd::options::Widescreen();
            if (RowCheck("Widescreen / ultrawide", &wide, "Fills 21:9 and 32:9 screens with a wider view. Sharpest after a restart."))
                nd::options::SetWidescreen(wide);
            if (wide)
            {
                bool hud = nd::options::WidescreenHud();
                if (RowCheck("HUD in the middle", &hud, "Keeps the HUD and menus 16:9 in the middle of a wider screen."))
                    nd::options::SetWidescreenHud(hud);
            }
            {
                int fov = nd::options::Fov(), pick = fov;
                Row("Field of view", "Horizontal, at 16:9. 90 is the game's own.");
                Slider("##fov", &pick, 60, 130, "%d\xC2\xB0");
                if (pick != fov)
                    nd::options::SetFov(pick);
            }
#endif
#if GAME_SH
            {
                int fov = nd::options::CameraFov(), pick = fov;
                Row("Field of view", "The camera's view, in percent of the game's own (100%). Wider shows more around Rick.");
                Slider("##camfov", &pick, 50, 250, "%d%%");
                if (pick != fov)
                    nd::options::SetCameraFov(pick);
            }
            {
                static const int kCamPresets[] = { 100, 300, 600, 1200, 2400 };
                static const char* kCamNames[] = { "Off (normal)", "Lowest (300%)", "Low (600%)", "Medium (1200%)", "High (2400%)" };
                int speed = nd::options::CameraSpeed(), cur = 0;
                for (int i = 0; i < 5; i++)
                    if (speed >= kCamPresets[i])
                        cur = i;
                int pick = cur;
                if (RowCombo("Camera left / right", &pick, kCamNames, IM_ARRAYSIZE(kCamNames),
                             "Experimental: how fast the right stick turns the camera left and right. Off is the game's own speed."))
                    nd::options::SetCameraSpeed(kCamPresets[pick]);
            }
            {
                int speed = nd::options::CameraSpeedVertical(), pick = speed;
                Row("Camera up / down", "Experimental: how fast the right stick turns the camera up and down, in percent of the game's own (100% = off).");
                Slider("##camspeedv", &pick, 25, 200, "%d%%");
                if (pick != speed)
                    nd::options::SetCameraSpeedVertical(pick);
            }
#endif
#if GAME_DS || GAME_FR || GAME_ND
            {
                int fov = nd::options::CameraFov(), pick = fov;
#if GAME_ND
                Row("Field of view", "Horizontal, in degrees at 16:9 (wider screens see more at the sides). 77 is the game's own.");
#elif GAME_FR
                Row("Field of view", "Horizontal, in degrees at 16:9 (wider screens see more at the sides). 52 is the game's own.");
#else
                Row("Field of view", "The game's camera field of view. 65 is the game's own.");
#endif
                Slider("##camfov", &pick, 50, GAME_ND ? 170 : 110, "%d\xC2\xB0");
                if (pick != fov)
                    nd::options::SetCameraFov(pick);
            }
#endif

            bool vsync = nd::options::Vsync();
            if (RowCheck("V-Sync", &vsync, "No tearing. Turn off for G-Sync / FreeSync. Takes effect at the next start."))
                nd::options::SetVsync(vsync);
            EndRows();
        }

#if GAME_DS
        // Fracture's own settings (ds_cvars.cpp), applied at startup.
        void TabGame()
        {
            if (!BeginRows("game"))
                return;
            bool fx30 = nd::options::Effects30();
            if (RowCheck("Effects at 30 FPS", &fx30,
                         "Above 30 FPS: sparks and other particle effects (the glaive hitting walls) update 30 times a second, "
                         "as the game was made for. Off: every frame (can flash on screen at high frame rates)."))
                nd::options::SetEffects30(fx30);
            for (int i = 0; i < nd::gamesettings::SwitchCount(); i++)
            {
                bool on = nd::gamesettings::SwitchOn(i);
                if (RowCheck(nd::gamesettings::SwitchLabel(i), &on, nd::gamesettings::SwitchHelp(i)))
                    nd::gamesettings::SetSwitch(i, on);
            }
            if (nd::gamesettings::SwitchesNeedRestart())
                Note("Restart the game to apply these changes.");
            EndRows();
        }
#endif

        void TabGraphics()
        {
            if (!BeginRows("graphics"))
                return;
            int aa = nd::options::Antialiasing(), aaPick = aa;
            int filter = nd::options::Filter(), filterPick = filter;
            int sharp = nd::options::Sharpness(), sharpPick = sharp;
            {
                static const char* kNames[] = { "Off", "FXAA", "FXAA (extreme)", "SMAA (sharper)" };
                RowCombo("Anti-aliasing", &aaPick, kNames, 4, "Smooths jagged edges. SMAA keeps the picture sharpest.");
            }
            {
                static const char* kNames[] = { "Bilinear", "AMD CAS (sharpen)", "AMD FSR (upscale)", "NVIDIA NIS (upscale)" };
                RowCombo("Scaling", &filterPick, kNames, 4, "How the image is scaled to the window or screen.");
            }
            if (filterPick == 3)
            {
                Row("NIS sharpness", "How much NVIDIA NIS sharpens the picture.");
                Slider("##nis", &sharpPick, 0, 100, "%d%%");
                if (s_nisUnsupported)
                    Note("NIS needs the Direct3D 12 renderer; AMD FSR is used instead.");
            }
            if (aaPick != aa || filterPick != filter || sharpPick != sharp)
            {
                nd::options::SetAntialiasing(aaPick);
                nd::options::SetFilter(filterPick);
                nd::options::SetSharpness(sharpPick);
                ApplyPostProcessing();
            }
            {
                int b = nd::options::Brightness(), c = nd::options::Contrast(), g = nd::options::Gamma(),
                    sat = nd::options::Saturation();
                int nb = b, nc = c, ng = g, ns = sat;
                Row("Brightness", "0 is the game's own.");
                Slider("##brightness", &nb, -50, 50, "%d");
                Row("Contrast", "100% is the game's own.");
                Slider("##contrast", &nc, 50, 150, "%d%%");
                Row("Gamma", "100% is the game's own.");
                Slider("##gamma", &ng, 50, 150, "%d%%");
                Row("Colour", "100% is the game's own. 0% is black and white.");
                Slider("##saturation", &ns, 0, 200, "%d%%");
                if (nb != b || nc != c || ng != g || ns != sat)
                {
                    nd::options::SetColour(nb, nc, ng, ns);
                    ApplyPostProcessing();
                }
                int sf = nd::options::ScreenFilter(), sfs = nd::options::ScreenFilterStrength();
                int nsf = sf, nsfs = sfs;
                static const char* kFilters[] = { "Off", "Grindhouse (film grain)", "Immortal (drained, blood red kept)",
                                                  "Demon Hunter (comic ink)", "Archive Reel (old film)", "Arcade (CRT)",
                                                  "Night Vision", "Blood Rage (red pulse)", "Noir (black and white)", "Vivid (rich colour)" };
                RowCombo("Screen filter", &nsf, kFilters, 10, "A look laid over the final picture. The menus here are not affected.");
                if (nsf != 0)
                {
                    Row("Filter strength", "How strong the screen filter is. 100% is normal.");
                    Slider("##filterstrength", &nsfs, 0, 200, "%d%%", 5);
                }
                if (nsf != sf || nsfs != sfs)
                {
                    nd::options::SetScreenFilter(nsf, nsfs);
                    ApplyPostProcessing();
                }
                if (nb != 0 || nc != 100 || ng != 100 || ns != 100)
                {
                    if (RowButton("Picture", "Reset", "Brightness, contrast, gamma and colour back to the game's own."))
                    {
                        nd::options::SetColour(0, 100, 100, 100);
                        ApplyPostProcessing();
                    }
                }
            }
#if GAME_WET
            {
                int grain = nd::options::FilmGrain(), pick = grain;
                Row("Film grain");
                Slider("##grain", &pick, 0, 100, "%d%%");
                if (pick != grain)
                {
                    nd::options::SetFilmGrain(pick);
                    ApplyPostProcessing();
                }
            }
            {
                int outfit = nd::options::OutfitColour();
                static const char* kOutfits[] = { "Original", "Red", "Blue", "Black", "White", "Green", "Purple", "Pink" };
                if (RowCombo("Rubi's outfit", &outfit, kOutfits, 8, "Recolours her top and leather trousers (her skin, tattoos and hair stay as they are)."))
                {
                    nd::options::SetOutfitColour(outfit);
                    nd::renderer::RecheckTextures();
                }
                int hair = nd::options::HairColour();
                static const char* kHair[] = { "Original", "Blonde", "Platinum", "Red", "Pink", "Blue", "Purple", "Green", "Brown" };
                if (RowCombo("Rubi's hair", &hair, kHair, 9, "Recolours her hair."))
                {
                    nd::options::SetHairColour(hair);
                    nd::renderer::RecheckTextures();
                }
            }
#endif
            bool aniso = nd::options::AnisotropicFiltering();
            if (RowCheck("16x texture filtering", &aniso, "Sharper floors and walls seen at an angle; costs very little."))
            {
                nd::options::SetAnisotropicFiltering(aniso);
                ApplyPostProcessing();
            }
#if GAME_WET
            bool blur = nd::options::MotionBlur(), dof = nd::options::DepthOfField(), shake = nd::options::CameraShake();
            if (RowCheck("Motion blur", &blur, "Off is also a little faster on slower graphics cards."))
                nd::options::SetMotionBlur(blur);
            if (RowCheck("Depth of field", &dof, "Off is also a little faster on slower graphics cards."))
                nd::options::SetDepthOfField(dof);
            if (RowCheck("Camera shake", &shake, "Including the shaky film effect that goes with it."))
                nd::options::SetCameraShake(shake);
            bool borders = nd::options::HideBorders();
            if (RowCheck("Hide screen-edge frame", &borders, "The dark vignette / cinematic frame at the edges of the screen."))
                nd::options::SetHideBorders(borders);
#endif
            EndRows();
        }

#if GAME_ND
        // The game's own picture effects, 0 to 200% (effects.h).
        void TabEffects()
        {
            if (!BeginRows("effects"))
                return;
            bool changed = false, ours = false;
            for (int i = 0; i < nd::effects::kCount; i++)
            {
                const nd::effects::Effect& e = nd::effects::kEffects[i];
                int now = nd::options::Effect(i), pick = now;
                Row(e.name, e.help);
                Slider(e.key, &pick, 0, nd::effects::kMax, "%d%%", nd::effects::kStep);
                pick = (pick + nd::effects::kStep / 2) / nd::effects::kStep * nd::effects::kStep;
                if (pick != now)
                    nd::options::SetEffect(i, pick), changed = true;
                ours |= pick != 100;
            }
            if (ours && RowButton("Effects", "Reset", "All of them back to the game's own."))
                nd::options::ResetEffects(), changed = true;
            if (changed)
                ApplyPostProcessing();
            EndRows();
        }

        // The game's own development cheats and toughness (nd_cheats.cpp).
        void TabCheats()
        {
            if (!BeginRows("cheats"))
                return;
            bool limbs = nd::options::NoLimbLoss();
            if (RowCheck("No limb loss", &limbs, "The game's own Indismemberable cheat: Bryce's arms, legs and head stay on."))
                nd::options::SetNoLimbLoss(limbs);
            int tough = nd::options::Toughness(), pick = tough;
            Row("Toughness", "Bryce takes less damage, so limbs come off less often: 100% is the game's own, "
                             "200% half the damage, 400% a quarter.");
            Slider("##tough", &pick, 100, 400, "%d%%", 25);
            pick = (pick + 12) / 25 * 25;
            if (pick != tough)
                nd::options::SetToughness(pick);
            bool health = nd::options::InfiniteHealth();
            if (RowCheck("Infinite health", &health, "The game's own InfiniteHealth cheat: Bryce's health stays full."))
                nd::options::SetInfiniteHealth(health);
            bool god = nd::options::GodMode();
            if (RowCheck("No damage", &god, "The game's own ImunityToDamage cheat: nothing hurts Bryce."))
                nd::options::SetGodMode(god);
            bool ammo = nd::options::InfiniteAmmo();
            if (RowCheck("Infinite ammo", &ammo, "The game's own InfiniteAmmo cheat."))
                nd::options::SetInfiniteAmmo(ammo);
            if (RowButton("All enemies", "Kill", "Kills every enemy around you, once: the game's own KillAllAI cheat."))
                nd::cheats::KillAllEnemies();
            EndRows();
        }
#endif

        void TabPerformance()
        {
            if (!BeginRows("performance"))
                return;
            {
                // Choices, then "Custom" with a slider for any other rate.
                static const int kRates[] = { 30, 40, 60, 120, 144, 165, 240, 360 };
                int fps = nd::options::ConfiguredFps();
                char monitor[40];
                std::snprintf(monitor, sizeof(monitor), "Match monitor (%d Hz)", nd::options::MonitorRefreshRate());
                const char* names[] = { monitor, "30 (original)", "40 (handheld)", "60", "120", "144", "165", "240", "360", "Custom" };
                static bool custom = false;
                int index = 9;
                if (fps == 0)
                    index = 0;
                for (int i = 0; i < 8; i++)
                    if (fps == kRates[i])
                        index = i + 1;
                if (custom)
                    index = 9;
                if (RowCombo("Frame rate", &index, names, 10, "The game's own speed is 30 FPS; higher rates keep game time correct."))
                {
                    custom = index == 9;
                    if (index == 0)
                        nd::options::SetFps(0);
                    else if (index <= 8)
                        nd::options::SetFps(kRates[index - 1]);
                }
                if (index == 9)
                {
                    int rate = fps ? fps : nd::options::MonitorRefreshRate(), pick = rate;
                    Row("Custom rate", "Any frame rate from 30 to 360 FPS.");
                    Slider("##rate", &pick, 30, 360, "%d FPS");
                    if (pick != rate)
                        nd::options::SetFps(pick);
                }
                int running = nd::options::Fps(), wanted = fps ? fps : nd::options::MonitorRefreshRate();
                if (running != wanted)
                {
                    char text[80];
                    std::snprintf(text, sizeof(text), "A video or cutscene is playing: %d FPS until it ends.", running);
                    Note(text);
                }
            }
#if !GAME_ND   // NeverDead: videos always run at 30 FPS
            bool videoMode = nd::options::VideoMode();
            if (RowCheck("Videos at 30 FPS", &videoMode, "Avoids flicker in the game's videos."))
                nd::options::SetVideoMode(videoMode);
#endif
#if GAME_WET
            bool cutsceneFps = nd::options::CutsceneFps30();
            if (RowCheck("Cutscenes at 30 FPS", &cutsceneFps, "In-game cutscenes as on the console, which keeps speech in sync."))
                nd::options::SetCutsceneFps30(cutsceneFps);
#endif
            bool asyncShaders = nd::options::AsyncShaders();
            if (RowCheck("Don't wait for shaders", &asyncShaders,
                         "Less stutter the first time something is drawn; an object may appear a moment late instead."))
            {
                nd::options::SetAsyncShaders(asyncShaders);
                ApplyPostProcessing();
            }
#if GAME_WET
            bool refresh = nd::options::RefreshGpuMemory();
            if (RowCheck("Refresh GPU memory every frame", &refresh, "Uploads buffers to the GPU again every frame. Only for testing graphics glitches; costs speed."))
            {
                nd::options::SetRefreshGpuMemory(refresh);
                xe::gpu::d3d12::nd_refresh_memory_every_frame = refresh;
            }
#endif
#if GAME_WET || GAME_ND
            bool rov = nd::options::Rov();
            if (RowCheck("ROV render path (restart)", &rov,
                         "Emulates the console's video memory without render target copies. Can be faster or slower: compare FPS. Needs a restart."))
                nd::options::SetRov(rov);
#endif
#if !(GAME_FNC || GAME_DS || GAME_FR || GAME_ND)
            // Fracture: always off (options.cpp - fighter flicker).
            bool adaptive = nd::options::AdaptiveWatch();
            if (RowCheck("Fast memory tracking", &adaptive, "Turn off if textures or models glitch."))
                nd::options::SetAdaptiveWatchOption(adaptive);
#endif
#if GAME_WET
            bool gpuWait = nd::options::GpuWait();
            if (RowCheck("Low-CPU GPU wait", &gpuWait, "The render thread sleeps while it waits for the GPU instead of spinning."))
                nd::options::SetGpuWait(gpuWait);
#endif
            EndRows();
        }

        void TabControls()
        {
            auto pads = nd::ConnectedControllers();
            bool any = false;
            for (size_t i = 0; i < pads.size(); i++)
                if (!pads[i].empty())
                {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + U(kTextX));
                    ImGui::TextDisabled("Player %zu", i + 1);
                    ImGui::SameLine();
                    ImGui::TextUnformatted(pads[i].c_str());
                    any = true;
                }
            if (!any)
                ImGui::TextDisabled("No controller connected - keyboard and mouse");
            ImGui::Spacing();
            if (BeginRows("controls"))
            {
                bool vibration = nd::options::Vibration();
                if (RowCheck("Vibration", &vibration, "Controller rumble."))
                    nd::options::SetVibration(vibration);
#if GAME_DS
                bool god = nd::options::GodMode();
                if (RowCheck("God mode", &god, "For testing: the game's own cheat - you take no damage."))
                    nd::options::SetGodMode(god);
                bool ammo = nd::options::InfiniteAmmo();
                if (RowCheck("Infinite ammo", &ammo, "For testing: the game's own cheat."))
                    nd::options::SetInfiniteAmmo(ammo);
#endif
                bool aim = nd::options::MouseAim();
                if (RowCheck("Mouse aim", &aim, "The mouse turns the camera and aims. F1 or Alt+Tab frees the cursor."))
                    nd::options::SetMouseAim(aim);
                int sens = nd::options::MouseSensitivity(), pick = sens;
                Row("Mouse sensitivity", "How far the camera turns when the mouse moves.");
                Slider("##sens", &pick, 1, 200);
                if (pick != sens)
                    nd::options::SetMouseSensitivity(pick);
                bool invert = nd::options::MouseInvertY();
                if (RowCheck("Invert mouse Y", &invert, "Moving the mouse up looks down."))
                    nd::options::SetMouseInvertY(invert);
#if GAME_ND
                bool native = nd::options::MouseNative();
                if (RowCheck("Native mouse look", &native,
                             "The mouse turns the camera directly, always by the same angle. Off: it acts as the right stick."))
                    nd::options::SetMouseNative(native);
#endif
#if GAME_DS || GAME_FR
                bool native = nd::options::MouseNative();
                if (RowCheck("Native mouse look", &native,
                             "The mouse turns the camera directly by an angle (no stick dead zone, acceleration or "
                             "turn speed limit). Off: the mouse acts as the right stick."))
                    nd::options::SetMouseNative(native);
#endif
#if GAME_WET
                bool native = nd::options::MouseNative();
                if (RowCheck("Native mouse look", &native,
                             "The mouse turns the third-person camera directly by an angle (no stick dead zone, curve "
                             "or speed limit). Off: the mouse goes through the right stick, as the game's own "
                             "camera expects."))
                    nd::options::SetMouseNative(native);
                bool direct = nd::options::MouseDirect();
                if (RowCheck("Direct mouse aim", &direct, "Outside the normal third-person camera (turrets, vehicles, menus): turns by how far the mouse moves, with no stick speed limit. Off: the mouse acts as a stick there."))
                    nd::options::SetMouseDirect(direct);
#endif
                EndRows();
            }
            ImGui::Spacing();
            DrawKeyboard();
        }

        void DrawSettings(ImGuiIO& io, float scale)
        {
            // After the game's own Options pages, and as the launcher: the section's name on a
            // torn band of paint, the sections down the left, the open one's options beside
            // them, and at the right the game itself through a hole torn in the paper, with
            // the chosen option's help under it. Laid out for 1920 x 1080, scaled to fit.
            const float k = std::min(io.DisplaySize.x / 1920, io.DisplaySize.y / 1080), em = kEm * k;
            const ImVec2 origin((io.DisplaySize.x - 1920 * k) * 0.5f, (io.DisplaySize.y - 1080 * k) * 0.5f);
            auto at = [&](float x, float y) { return ImVec2(origin.x + x * k, origin.y + y * k); };
            ApplyStyle(em / 11);
            const float before = io.FontGlobalScale;
            io.FontGlobalScale = s_fontRegular ? em / kOverlayFontPx : em / 10;
            ImGui::PushFont(s_fontRegular ? s_fontRegular : ImGui::GetFont());
            InkTextures* art = Ink();

            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(io.DisplaySize);
            // Focus on opening, and after a controller press only if nothing has focus
            // (taking it every press closed an open drop-down list).
            if (!s_settingsShown || (s_padFocus && !ImGui::IsWindowFocused(ImGuiFocusedFlags_AnyWindow)))
                ImGui::SetNextWindowFocus();   // so the controller drives this window
            s_padFocus = false;
            if (!s_settingsShown)
            {
                s_focusRow = 0;
                s_focusSection = io.BackendFlags & ImGuiBackendFlags_HasGamepad ? 3 : 0;
            }
            s_settingsShown = true;
            s_menuClose = false;
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            bool visible = ImGui::Begin("NeverDead Recompiled###settings", nullptr,
                                        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoBackground |
                                            ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings);
            ImGui::PopStyleVar();
            if (!visible)
            {
                ImGui::End();
                ImGui::PopFont();
                io.FontGlobalScale = before;
                return;
            }

            struct Section { const char* name; const char* hint; std::function<void()> draw; };
            const Section sections[] = {
                { "General", "Language, button prompts and saves.", [&] { TabGeneral(); } },
                { "Display", "Window, resolution, field of view and camera.", [&] { TabDisplay(); } },
                { "Graphics", "Anti-aliasing, scaling and the look of the picture.", [&] { TabGraphics(); } },
#if GAME_ND
                { "Effects", "The game's own effects, from 0 to 200%.", [&] { TabEffects(); } },
#endif
#if GAME_FR
                { "Character", "Jet Brody's look.", [&] { TabCharacter(); } },
#endif
#if GAME_DS
                { "Game", "The game's own settings.", [&] { TabGame(); } },
#endif
                { "Performance", "Frame rate and shader loading.", [&] { TabPerformance(); } },
                { "Controls", "Controller, mouse and keyboard.", [&] { TabControls(); } },
#if GAME_ND
                { "Cheats", "The game's own cheats, and how tough Bryce is.", [&] { TabCheats(); } },
#endif
                { "Achievements", "What you have unlocked so far.", [&] { DrawAchievements(k * 1.6f); } },
            };
            constexpr int count = int(std::size(sections));
            s_tabCount = count;
            if (s_tabRequest >= 0)   // LB / RB
                s_tabCurrent = s_tabRequest;
            s_tabRequest = -1;
            s_tabCurrent = std::clamp(s_tabCurrent, 0, count - 1);
            s_hint.clear();
            s_rowFocus = s_rowFocusNext;
            s_rowFocusNext = 0;
            s_rowSeen = false;
            s_stopNow = -1;
            s_stopOn = -1;

            // The buttons of what is being used: the Button prompts option, or on
            // automatic the connected controller's own, or the keyboard's.
            const int prompts = nd::options::ButtonPrompts();   // 0 automatic, 1 Xbox, 2 PlayStation, 3 keyboard
            nd::HostPadState held;
            const bool pad = prompts != 3 && nd::OverlayPadState(held);
            bool ps = prompts == 2;
            if (prompts == 0)
                for (auto& name : nd::ConnectedControllers())
                    ps |= name.find("PS") != std::string::npos || name.find("Dual") != std::string::npos;

            // ---- The paper, the paint and the words on them ----
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (auto* page = Page(int(io.DisplaySize.x), int(io.DisplaySize.y)))
                dl->AddImage(reinterpret_cast<ImTextureID>(page), ImVec2(0, 0), io.DisplaySize);
            else
                dl->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(12, 10, 4, 240));
            ImFont* const worn = s_fontWorn ? s_fontWorn : PlainFont();
            auto write = [&](ImFont* font, float size, float x, float y, ImU32 col, const char* text, int align = 0) {
                const ImVec2 p = at(x, y);
                Write(dl, font, size * k, p.x, p.y, col, text, align);
            };
            std::string title = sections[s_tabCurrent].name;
            for (auto& c : title)
                c = char(std::toupper(static_cast<unsigned char>(c)));
            write(worn, 22, 112, 40, kInk, "NEVERDEAD RECOMPILED");
            write(worn, 62, 108, 99, kInk, title.c_str());
            write(PlainFont(), 22, 112, 221, kInk, sections[s_tabCurrent].hint);
            if (nd::options::ShowFps())   // over the game, at its corner
            {
                char fps[24];
                std::snprintf(fps, sizeof(fps), "%.0f FPS", fps_);
                write(PlainFont(), 26, 1892, 38, kInk, fps, 2);
                write(PlainFont(), 26, 1890, 36, kYellow, fps, 2);
            }

            // ---- The sections ----
            s_sectionLit = -1;
            for (int i = 0; i < count; i++)
            {
                const float y = 292 + 64.0f * i;
                const ImVec2 lo = at(32, y - 32), hi = at(330, y + 32);
                ImGui::SetCursorScreenPos(lo);
                ImGui::PushID(i);
                if (ImGui::InvisibleButton("section", ImVec2(hi.x - lo.x, hi.y - lo.y)))
                {
                    s_tabRequest = i;
                    if (io.NavVisible)   // picked with a controller: on to its options
                        s_focusRow = 2;
                }
                if (s_focusSection > 0 && i == s_tabCurrent)
                {
                    s_focusSection--;
                    FocusItem();
                }
                const bool focus = ImGui::IsItemFocused() && io.NavVisible, hot = ImGui::IsItemHovered() || focus;
                if (focus)
                    s_sectionLit = i;
                ImGui::PopID();
                if (art && (hot || i == s_tabCurrent))
                    Picture(dl, art->tab, at(32, y - 28), at(330, y + 28), hot ? kYellow : kPurple);
                const ImVec2 p = at(96, y);
                Write(dl, PlainFont(), 27 * k, p.x, p.y, hot ? kInk : kWhite, sections[i].name, 0, 226 * k);
            }
            auto badge = [&](const char* text, float x, float y) {
                dl->AddRectFilled(at(x - 23, y - 15), at(x + 23, y + 15), IM_COL32(64, 58, 44, 255), 7 * k);
                write(PlainFont(), 16, x, y, kWhite, text, 1);
            };
            if (pad)
            {
                const float y = 292 + 64.0f * count + 6;
                badge(ps ? "L1" : "LB", 119, y);
                badge(ps ? "R1" : "RB", 173, y);
                write(PlainFont(), 18, 208, y, kGrey, "Section");
            }

            // ---- The options ----
            ImGui::SetCursorScreenPos(at(344, 256));
            ImGui::PushID(s_tabCurrent);   // each section keeps its own scroll position
            if (ImGui::BeginChild("options", ImVec2(936 * k, 692 * k), false, ImGuiWindowFlags_NavFlattened))
            {
                Scroll();
                ImGui::Dummy(ImVec2(1, 1));
                sections[s_tabCurrent].draw();
            }
            s_focusRow = s_rowSeen ? s_focusRow : 0;
            ImGui::EndChild();
            ImGui::PopID();

            // ---- What the chosen option does ----
            {
                const char* hint = s_hint.empty() ? "Changes are saved as you make them." : s_hint.c_str();
                const ImVec2 lo = at(1320, 690);
                const float wrap = 534 * k, room = 130 * k;
                float size = 28 * k;
                while (size > 10 * k && Measure(PlainFont(), size, hint, wrap).y > room)
                    size -= k * 0.5f;
                dl->AddText(PlainFont(), size, lo, kYellow, hint, nullptr, wrap);
            }

            // ---- The foot ----
            ImGui::SetCursorScreenPos(at(96, 968));
            if (PaintButton("Reset to defaults", 286 * k))
                ImGui::OpenPopup("Reset all options?"), s_questionFrom = 0;
            Stop(0);
            ImGui::SameLine(0, 18 * k);
            if (PaintButton("Handheld preset", 286 * k))
                ImGui::OpenPopup("Use the handheld preset?"), s_questionFrom = 1;
            Stop(1);
            ImGui::SameLine(0, 18 * k);
            if (PaintButton("Quit to desktop", 286 * k))
                ImGui::OpenPopup("Quit NeverDead?"), s_questionFrom = 2;
            Stop(2);
            s_stopCount = s_stopNow + 1;
            s_stopWant = -1;
            write(s_fontRegular ? s_fontRegular : PlainFont(), 17, 100, 1046, kGrey, ND_VERSION);
            {
                const float size = 25 * k, r = 18 * k, middle = at(0, 991).y;
                float px = at(1870, 0).x;
                enum Shape { Letter, Circle, Cross };
                // Right to left: the word, then its button. Returns true if it was clicked.
                auto prompt = [&](const char* id, const char* letter, const char* word, ImU32 col, Shape shape) {
                    const float ww = Measure(PlainFont(), size * kLine, word).x, kw = shape == Letter && std::strlen(letter) > 1 ? 46 * k : r * 2;
                    const ImVec2 lo(px - ww - kw - 10 * k, middle - 22 * k);
                    ImGui::SetCursorScreenPos(lo);
                    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                    const bool clicked = ImGui::InvisibleButton(id, ImVec2(px - lo.x, 44 * k));
                    ImGui::PopItemFlag();
                    Write(dl, PlainFont(), size, px - ww, middle, ImGui::IsItemHovered() ? kYellow : kWhite, word);
                    const ImVec2 c(lo.x + kw * 0.5f, middle);
                    const float line = std::max(1.5f, 3 * k), s = 7 * k;
                    if (kw > r * 2)
                        dl->AddRectFilled(ImVec2(lo.x, middle - 15 * k), ImVec2(lo.x + kw, middle + 15 * k), IM_COL32(64, 58, 44, 255), 7 * k);
                    else
                    {
                        dl->AddCircleFilled(c, r, IM_COL32(48, 46, 50, 255), 32);
                        dl->AddCircle(c, r - line * 0.5f, IM_COL32(128, 124, 128, 255), 32, line);
                    }
                    if (shape == Circle)
                        dl->AddCircle(c, 8 * k, col, 24, line);
                    else if (shape == Cross)
                    {
                        dl->AddLine(ImVec2(c.x - s, c.y - s), ImVec2(c.x + s, c.y + s), col, line);
                        dl->AddLine(ImVec2(c.x + s, c.y - s), ImVec2(c.x - s, c.y + s), col, line);
                    }
                    else
                        Write(dl, PlainFont(), 18 * k, c.x, middle, kw > r * 2 ? kWhite : col, letter, 1);
                    px = lo.x - 34 * k;
                    return clicked;
                };
                if (pad)
                {
                    s_menuClose |= prompt("back", "B", "Back", ps ? IM_COL32(246, 112, 108, 255) : IM_COL32(240, 84, 72, 255), ps ? Circle : Letter);
                    prompt("select", "A", "Select", ps ? IM_COL32(142, 184, 246, 255) : IM_COL32(112, 214, 92, 255), ps ? Cross : Letter);
                }
                else
                    s_menuClose |= prompt("back", "F1", "Close", kWhite, Letter);
            }

            if (BeginQuestion("Reset all options?"))
            {
                ImGui::TextUnformatted("Every option goes back to its default.");
                ImGui::TextDisabled("Kept: key and mouse bindings, fullscreen and monitor,\nresolution, anti-aliasing and scaling.");
                if (EndQuestion("Reset"))
                {
                    nd::options::ResetDefaults();
                    ApplyPostProcessing();
                }
            }
            if (BeginQuestion("Use the handheld preset?"))
            {
                ImGui::TextUnformatted("For handheld PCs (Ryzen Z1 Extreme and similar):");
                ImGui::TextDisabled("720p upscaled with AMD FSR, FXAA, 40 FPS, render target path,\nshaders built before play.");
                ImGui::TextDisabled("The resolution and render path change at the next start.");
                if (EndQuestion("Apply"))
                {
                    nd::options::ApplyHandheldPreset();
                    ApplyPostProcessing();
                }
            }
            if (BeginQuestion("Quit NeverDead?"))
            {
                ImGui::TextUnformatted("Progress since the last checkpoint will be lost.");
                if (EndQuestion("Quit"))
                {
                    nd::renderer_host::Log("Quit to desktop (settings)");
                    nd::renderer_host::ExitProcess();
                }
            }
            // ND_MENU_TRACE=1: log where the cursor is whenever it moves (tests).
            static const bool trace = std::getenv("ND_MENU_TRACE") != nullptr;
            if (trace)
            {
                static std::string last;
                std::string now = std::string(sections[s_tabCurrent].name) + " / " +
                                  (s_rowFocusNext ? "option " + s_cursorOn : s_sectionLit >= 0 ? std::string("sections")
                                   : s_stopOn >= 0 && s_stopOn == s_stopCount - 1 ? "foot " + std::to_string(s_colOn)
                                   : s_stopOn >= 0 ? "line " + std::to_string(s_stopOn) + "." + std::to_string(s_colOn)
                                   : ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) ? std::string("pop-up") : std::string("elsewhere"));
                if (now != last)
                    nd::renderer_host::Log(("F1 cursor: " + now).c_str());
                last = now;
            }
            ImGui::End();
            ImGui::PopFont();
            io.FontGlobalScale = before;
            if (s_menuClose)
                s_overlayOpen = false;
        }

        double fps_ = 0;
        uint32_t fpsFrames_ = 0;
        std::chrono::steady_clock::time_point fpsStart_ = std::chrono::steady_clock::now();
    };

    // UI thread: make sure the overlay dialog exists if anything needs drawing.
    void UpdateOverlay()
    {
        if (!s_imgui)
            return;
        if (!s_overlay && (s_overlayOpen || nd::options::ShowFps() || s_splash || PopupPending() || s_quitHold >= 0 ||
                           nd::photo::Active() || !nd::photo::Toast().empty()))
            s_overlay = new OverlayDialog(s_imgui.get());
    }

    // UI thread, after the presenter is attached.
    void SetUpOverlay()
    {
        auto* presenter = s_graphics->presenter();
        s_immediateDrawer = s_graphics->provider()->CreateImmediateDrawer();
        if (!s_immediateDrawer)
        {
            nd::renderer_host::Log("Renderer: no immediate drawer - settings overlay unavailable");
            return;
        }
        s_immediateDrawer->SetPresenter(presenter);
        s_imgui = std::make_unique<xe::ui::ImGuiDrawer>(s_window->window.get(), 64);
        PaintInk();
        LoadOverlayFonts(s_imgui->GetIO());   // before the font texture is built
        s_imgui->SetPresenterAndImmediateDrawer(presenter, s_immediateDrawer.get());
        ApplyPostProcessing();
        s_splash = !std::getenv("ND_NO_SPLASH");
        if (nd::options::Fullscreen())
            s_window->app->CallInUIThreadDeferred([] { s_window->window->SetFullscreen(true); });
        UpdateOverlay();
    }
#endif

    // F8 burst capture: every newly presented frame for the next 48 frames, kept in
    // memory while capturing (so saving doesn't slow the capture), then written as

    // ND_PASS_PROBE_AT=<seconds>: at that time, switch off each drawing pass
    // (by shader) in turn for a few frames and measure the centre column of the
    // picture - for the dark line down the middle at 1440p / 4K. One line per
    // pass in neverdead.log ("PASS PROBE: ..."); the pass whose removal takes the
    // line away is the one that makes it. Stand still while it runs (~20 s).
    struct ProbeMetric { double centre = 0, control = 0, mean = 0; bool ok = false; };

    ProbeMetric MeasureCentre()
    {
        ProbeMetric m;
        xe::ui::Presenter* presenter = s_graphics ? s_graphics->presenter() : nullptr;
        xe::ui::RawImage img;
        if (!presenter || !presenter->CaptureGuestOutput(img) || img.width < 64 || img.height < 8)
            return m;
        auto lum = [&](uint32_t x, uint32_t y) {
            const uint8_t* p = img.data.data() + y * img.stride + x * 4;
            return (p[0] + p[1] + p[2]) / 3.0;
        };
        uint32_t c = img.width / 2 - 1, k = img.width / 2 - 41;
        double sc = 0, sk = 0, sm = 0;
        for (uint32_t y = 0; y < img.height; y++)
        {
            sc += lum(c, y) - (lum(c - 1, y) + lum(c + 1, y)) / 2;
            sk += lum(k, y) - (lum(k - 1, y) + lum(k + 1, y)) / 2;
            sm += lum(c + 20, y);
        }
        m.centre = sc / img.height;
        m.control = sk / img.height;
        m.mean = sm / img.height;
        m.ok = true;
        return m;
    }

    void WaitSwaps(uint32_t n)
    {
        auto* cp = s_graphics ? s_graphics->command_processor() : nullptr;
        if (!cp)
            return;
        uint32_t start = cp->nd_swap_count();
        auto t0 = std::chrono::steady_clock::now();
        while (cp->nd_swap_count() - start < n && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    void PassProbeThread(void*)
    {
        char text[256];
        {
            std::lock_guard lock(xe::gpu::nd_shaders_lock);
            xe::gpu::nd_shaders_seen.clear();
        }
        xe::gpu::nd_collect_shaders = true;
        WaitSwaps(3);
        xe::gpu::nd_collect_shaders = false;
        std::vector<std::pair<uint64_t, uint32_t>> shaders;
        {
            std::lock_guard lock(xe::gpu::nd_shaders_lock);
            shaders.assign(xe::gpu::nd_shaders_seen.begin(), xe::gpu::nd_shaders_seen.end());
        }
        std::snprintf(text, sizeof(text), "PASS PROBE: %zu shaders in use", shaders.size());
        nd::renderer_host::Log(text);
        for (int i = 0; i < 3; i++)
        {
            WaitSwaps(2);
            ProbeMetric m = MeasureCentre();
            std::snprintf(text, sizeof(text), "PASS PROBE: nothing skipped: centre %.2f (control %.2f, brightness %.0f)",
                          m.centre, m.control, m.mean);
            nd::renderer_host::Log(text);
        }
        for (auto& [hash, count] : shaders)
        {
            xe::gpu::nd_skip_shader = hash;
            WaitSwaps(4);
            ProbeMetric m = MeasureCentre();
            xe::gpu::nd_skip_shader = 0;
            std::snprintf(text, sizeof(text),
                          "PASS PROBE: skip %016llX (%u draws in 3 frames): centre %.2f (control %.2f, brightness %.0f)",
                          (unsigned long long)hash, count, m.centre, m.control, m.mean);
            nd::renderer_host::Log(text);
            WaitSwaps(2);
        }
        nd::renderer_host::Log("PASS PROBE: done");
    }

    // frames/burst_<run>_<index>_swap<count>.png.
    std::atomic<bool> s_burstRunning{ false };

    void BurstThread(void*)
    {
        static int run = 0;
        run++;
        struct Shot { uint32_t swap; xe::ui::RawImage image; };
        nd::renderer_host::StartWatchTrace();
        std::vector<Shot> shots;
        uint32_t last = 0xFFFFFFFF;
        // ND_BURST_FRAMES=<n> (default 48) and ND_BURST_SCALE=<1..4> (each
        // frame shrunk by that factor, so a long burst at 4K fits in memory:
        // 360 frames at 2 = 1920x1080, about 3 GB while capturing).
        size_t wantFrames = 48;
        if (const char* v = std::getenv("ND_BURST_FRAMES"))
            wantFrames = std::clamp<size_t>(size_t(std::atoi(v)), 1, 2000);
        uint32_t scale = 1;
        if (const char* v = std::getenv("ND_BURST_SCALE"))
            scale = std::clamp<uint32_t>(uint32_t(std::atoi(v)), 1, 4);
        auto start = std::chrono::steady_clock::now();
        auto limit = std::chrono::seconds(10 + wantFrames / 15);
        while (shots.size() < wantFrames && std::chrono::steady_clock::now() - start < limit)
        {
            auto* cp = s_graphics ? s_graphics->command_processor() : nullptr;
            xe::ui::Presenter* presenter = s_graphics ? s_graphics->presenter() : nullptr;
            uint32_t swap = cp ? cp->nd_swap_count() : 0;
            if (!presenter || swap == last)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(500));
                continue;
            }
            last = swap;
            nd::renderer_host::TraceEvent('C', swap, uint32_t(shots.size()));
            Shot shot{ swap, {} };
            if (presenter->CaptureGuestOutput(shot.image) && shot.image.width)
            {
                if (scale > 1)
                {
                    // Box filter down to width/scale x height/scale, still RGBA.
                    xe::ui::RawImage& src = shot.image;
                    uint32_t w = src.width / scale, h = src.height / scale;
                    std::vector<uint8_t> out(size_t(w) * h * 4);
                    uint32_t n = scale * scale;
                    for (uint32_t y = 0; y < h; y++)
                        for (uint32_t x = 0; x < w; x++)
                            for (uint32_t c = 0; c < 3; c++)
                            {
                                uint32_t sum = 0;
                                for (uint32_t dy = 0; dy < scale; dy++)
                                {
                                    const uint8_t* row = src.data.data() + size_t(y * scale + dy) * src.stride;
                                    for (uint32_t dx = 0; dx < scale; dx++)
                                        sum += row[(x * scale + dx) * 4 + c];
                                }
                                out[(size_t(y) * w + x) * 4 + c] = uint8_t(sum / n);
                            }
                    src.data = std::move(out);
                    src.width = w;
                    src.height = h;
                    src.stride = w * 4;
                }
                shots.push_back(std::move(shot));
            }
        }
        std::error_code ec;
        std::filesystem::create_directories("frames", ec);
        {
            char traceName[64];
            std::snprintf(traceName, sizeof(traceName), "frames/burst_%d_trace.txt", run);
            nd::renderer_host::StopWatchTrace(traceName);
        }
        for (size_t i = 0; i < shots.size(); i++)
        {
            auto& img = shots[i].image;
            // RawImage is RGBA (alpha ignored); stb wants tightly packed RGB.
            std::vector<uint8_t> rgb(size_t(img.width) * img.height * 3);
            for (uint32_t y = 0; y < img.height; y++)
                for (uint32_t x = 0; x < img.width; x++)
                    std::memcpy(&rgb[(size_t(y) * img.width + x) * 3], img.data.data() + y * img.stride + x * 4, 3);
            char name[96];
            std::snprintf(name, sizeof(name), "frames/burst_%d_%02zu_swap%u.png", run, i, shots[i].swap);
            stbi_write_png(name, int(img.width), int(img.height), 3, rgb.data(), int(img.width) * 3);
        }
        char text[128];
        std::snprintf(text, sizeof(text), "Renderer: F8 burst %d: saved %zu frames to frames\\burst_%d_*.png", run, shots.size(), run);
        nd::renderer_host::Log(text);
        s_burstRunning = false;
    }

    // Snapshots of the guest output (what the GPU produced, before the window):
    // with ND_SNAPSHOTS=1, one every 5 s for the first 2 minutes into "frames/", each logged
    // with its average brightness, to tell rendering problems from presentation
    // problems. ND_DUMP_FRAMES=<folder> / ND_DUMP_INTERVAL=<ms> dump continuously.
    void DumpThread(void*)
    {
        const char* env = std::getenv("ND_DUMP_FRAMES");
        std::filesystem::path dir = env ? env : "frames";
        int interval = std::getenv("ND_DUMP_INTERVAL") ? std::atoi(std::getenv("ND_DUMP_INTERVAL")) : (env ? 1000 : 5000);
        int limit = env ? 1 << 30 : 24;
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        for (int n = 0; n < limit; n++)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(interval));
            xe::ui::Presenter* presenter = s_graphics ? s_graphics->presenter() : nullptr;
            xe::ui::RawImage image;
            if (!presenter || !presenter->CaptureGuestOutput(image) || !image.width)
            {
                char text[96];
                std::snprintf(text, sizeof(text), "Renderer: snapshot %d: no guest output yet", n);
                nd::renderer_host::Log(text);
                continue;
            }
            char name[64];
            std::snprintf(name, sizeof(name), "frame_%05d.ppm", n);
            FILE* f = std::fopen((dir / name).string().c_str(), "wb");
            uint64_t sum = 0;
            std::vector<uint8_t> row(size_t(image.width) * 3);
            if (f)
                std::fprintf(f, "P6\n%u %u\n255\n", image.width, image.height);
            for (uint32_t y = 0; y < image.height; y++)
            {
                const uint8_t* src = image.data.data() + y * image.stride;
                for (uint32_t x = 0; x < image.width; x++)
                {
                    std::memcpy(&row[x * 3], src + x * 4, 3);
                    sum += src[x * 4] + src[x * 4 + 1] + src[x * 4 + 2];
                }
                if (f)
                    std::fwrite(row.data(), 1, row.size(), f);
            }
            if (f)
                std::fclose(f);
            if (const char* probe = std::getenv("ND_PROBE_PHYS"))  // "addr:len,addr:len" (hex)
            {
                std::string spec(probe);
                for (size_t p = 0; p < spec.size();)
                {
                    size_t e = spec.find(',', p);
                    if (e == std::string::npos) e = spec.size();
                    unsigned a = 0, l = 0;
                    std::sscanf(spec.substr(p, e - p).c_str(), "%x:%x", &a, &l);
                    uint64_t t = 0; unsigned nz = 0;
                    for (unsigned i = 0; i < l; i++) { uint8_t b = s_memory->TranslatePhysical(a)[i]; t += b; nz += b != 0; }
                    if (std::getenv("ND_PROBE_SAVE"))
                    {
                        char fn[64];
                        std::snprintf(fn, sizeof(fn), "probe_%08X_%d.bin", a, n);
                        if (FILE* pf = std::fopen((dir / fn).string().c_str(), "wb"))
                        {
                            std::fwrite(s_memory->TranslatePhysical(a), 1, l, pf);
                            std::fclose(pf);
                        }
                    }
                    char line[160];
                    std::snprintf(line, sizeof(line), "Renderer: probe %08X+%X: sum %llu, nonzero bytes %u", a, l, (unsigned long long)t, nz);
                    nd::renderer_host::Log(line);
                    p = e + 1;
                }
            }
            if (std::getenv("ND_PROBE_FETCH"))
            {
                auto& r = s_graphics->register_file()->values;
                char line[200];
                std::snprintf(line, sizeof(line), "Renderer: RB_COLOR_MASK %08X RB_COLOR_INFO %08X RB_BLENDCONTROL0 %08X RB_COLORCONTROL %08X RB_MODECONTROL %08X SQ_PS_CONST %08X",
                              r[0x2104], r[0x2001], r[0x2201], r[0x2202], r[0x2208], r[0x2181]);
                nd::renderer_host::Log(line);
            }
            if (std::getenv("ND_PROBE_FETCH"))
                for (uint32_t c : { 0u, 1u, 2u, 3u, 254u, 255u })
                {
                    const float* v = reinterpret_cast<const float*>(&s_graphics->register_file()->values[0x4000 + (256 + c) * 4]);
                    char line[160];
                    std::snprintf(line, sizeof(line), "Renderer: ps c%u = %g %g %g %g", c, v[0], v[1], v[2], v[3]);
                    nd::renderer_host::Log(line);
                }
            if (std::getenv("ND_PROBE_FETCH"))
                for (uint32_t t = 0; t < 4; t++)
                {
                    const uint32_t* v = &s_graphics->register_file()->values[0x4800 + t * 6];
                    char line[160];
                    std::snprintf(line, sizeof(line), "Renderer: tf%u = %08X %08X %08X %08X %08X %08X", t, v[0], v[1], v[2], v[3], v[4], v[5]);
                    nd::renderer_host::Log(line);
                }
            char text[160];
            std::snprintf(text, sizeof(text), "Renderer: snapshot %d: %ux%u guest output, average brightness %.1f/255 (%s)", n,
                          image.width, image.height, double(sum) / (3.0 * image.width * image.height),
                          (dir / name).string().c_str());
            nd::renderer_host::Log(text);
        }
    }
}

namespace nd::renderer
{
    bool Enabled()
    {
        const char* e = std::getenv("ND_RENDERER");
        return !(e && e[0] == '0');
    }

    bool Running() { return s_running.load(); }

    std::string s_shaderCacheRoot;
    void SetShaderCacheRoot(const std::string& path) { s_shaderCacheRoot = path; }

    bool Start(uint8_t* membase, uint32_t titleId)
    {
        // In-world button prompts (prompts.cpp) are redrawn as draws first read them.
        // (WET and Fracture - its button icons are textures in memory too, see
        // prompts.cpp. Not Conan: nothing to redraw there, and the check costs a
        // few percent of the GPU thread's time on every draw.)
        if (GAME_WET || GAME_FR || GAME_SH)
        xe::gpu::nd_texture_seen = [](uint32_t phys, uint8_t* data, uint32_t format, uint32_t w, uint32_t h,
                                       bool tiled, uint32_t endian, uint32_t pitch, uint32_t mipPhys,
                                       uint8_t* mipData, uint32_t mipSize, uint32_t baseSize) {
            nd::renderer_host::WorldTextureSeen(phys, data, format, w, h, tiled, endian, pitch, mipPhys, mipData,
                                                 mipSize, baseSize);
        };
        if (s_running)
            return true;
        cvars::log_to_stdout = false;
        {
            // The last run's GPU log is kept as xenia_gpu_prev.log (as neverdead.log).
            std::error_code ec;
            if (std::filesystem::exists("xenia_gpu.log", ec))
                std::filesystem::rename("xenia_gpu.log", "xenia_gpu_prev.log", ec);
        }
        cvars::log_file = "xenia_gpu.log";
        // Present from the window's thread on WM_PAINT (Xenia's most conservative mode).
        cvars::host_present_from_non_ui_thread = false;
        if (const char* dir = std::getenv("ND_DUMP_SHADERS"))
            cvars::dump_shaders = dir;
        // Warnings and errors only by default: at the info level Xenia logs every
        // texture upload and shader, megabytes a minute.
        cvars::log_level = 1;
        // Rendering resolution: the game's 1280x720 times the option's scale.
        cvars::draw_resolution_scale_x = int32_t(s_resolutionScale);
        cvars::draw_resolution_scale_y = int32_t(s_resolutionScale);
        cvars::texture_cache_memory_limit_render_to_texture = 64;
        // Fracture binds textures whose fetch constants have the "invalid"
        // type: Xenia skipped them (and logged a warning per draw, hundreds of
        // thousands a session). Xenia Canary now uses them by default.
        cvars::gpu_allow_invalid_fetch_constants = (GAME_FNC || GAME_DS || GAME_FR);
        // EDRAM emulation: render targets (Xenia's default on NVIDIA/AMD) or
        // rasterizer-ordered views, which need no render target copies.
#if ND_HAVE_D3D12
        cvars::render_target_path_d3d12 = nd::options::Rov() ? "rov" : "";
        if (const char* path = std::getenv("ND_RENDER_PATH"))
            cvars::render_target_path_d3d12 = path;
        // Render target path: NeverDead lights its scene in a -32..32 fixed-point
        // target with multiplicative (destination alpha) blending. Xenia's SNorm
        // stand-in divides by 32 and comes out too dark; 16-bit floats keep both
        // the range and the blending right.
        cvars::fixed16_render_target_as_float = GAME_ND;
        if (const char* v = std::getenv("ND_FIXED16_FLOAT"))
            cvars::fixed16_render_target_as_float = std::atoi(v) != 0;
#endif
        // V-Sync option: no tearing (otherwise frames are shown at once, for VRR).
#if ND_HAVE_D3D12
        cvars::d3d12_allow_variable_refresh_rate_and_tearing = !nd::options::Vsync();
#endif
        cvars::vulkan_allow_present_mode_immediate = !nd::options::Vsync();
        // Widescreen: the 16:9 frame is shown stretched across the wider screen
        // (with the game's view widened to match), so render more columns to keep
        // it sharp: X scale = Y scale x how much wider than 16:9 the screen is.
        if (float wide = ScreenAspect() / (16.0f / 9.0f); nd::options::Widescreen() && wide > 1.01f)
        {
            int x = int(std::ceil(float(s_resolutionScale) * wide - 0.1f));
            cvars::draw_resolution_scale_x = std::clamp(x, int(s_resolutionScale), 6);
            char text[128];
            std::snprintf(text, sizeof(text), "Renderer: widescreen %.2f:1 - rendering at %dx%d", ScreenAspect(),
                          1280 * cvars::draw_resolution_scale_x, 720 * cvars::draw_resolution_scale_y);
            nd::renderer_host::Log(text);
        }
        // Texture memory: Xenia's defaults (384 MB soft, 768 MB hard) are for 720p;
        // at 1440p / 4K the render-to-texture targets grow with the scale squared
        // and textures got destroyed while still being drawn (surfaces flashing
        // black). Up to 2 GB soft / 4 GB hard, but within about half of the
        // card's video memory, so a 4 GB card doesn't spill into system memory
        // (which shows up as stutter).
        {
            gpu_info::Info gpu = gpu_info::Query();
            uint32_t soft, hard;
            gpu_info::TextureCacheLimits(gpu, cvars::draw_resolution_scale_x, cvars::draw_resolution_scale_y,
                                         uint32_t(cvars::texture_cache_memory_limit_render_to_texture), soft, hard);
            cvars::texture_cache_memory_limit_soft = soft;
            cvars::texture_cache_memory_limit_hard = hard;
            char text[256];
            std::snprintf(text, sizeof(text),
                          "Renderer: %s, %llu MB video memory (%llu MB available to the game); texture cache %u / %u MB",
                          gpu.found ? gpu.name.c_str() : "graphics card unknown", (unsigned long long)gpu.dedicatedMB,
                          (unsigned long long)gpu.budgetMB, soft, hard);
            nd::renderer_host::Log(text);
        }
        if (const char* level = std::getenv("ND_GPU_LOG_LEVEL"))
            cvars::log_level = std::atoi(level);
        xe::InitializeLogging("xenia_gpu");
        // ND_CVARS="name=value;name=value": any of Xenia's settings, for testing
        // (values as in a Xenia config file: true, 2, "text").
        if (const char* list = std::getenv("ND_CVARS"))
        {
            std::string toml(list);
            for (auto& ch : toml)
                if (ch == ';')
                    ch = '\n';
            try
            {
                std::istringstream in(toml);
                auto table = cpptoml::parser(in).parse();
                for (auto& [name, value] : *table)
                {
                    auto it = cvar::ConfigVars ? cvar::ConfigVars->find(name) : decltype(cvar::ConfigVars->end()){};
                    if (cvar::ConfigVars && it != cvar::ConfigVars->end())
                    {
                        it->second->LoadConfigValue(value);
                        nd::renderer_host::Log(("ND_CVARS: " + name + " = " + it->second->config_value()).c_str());
                    }
                    else
                        nd::renderer_host::Log(("ND_CVARS: no setting called " + name).c_str());
                }
            }
            catch (const std::exception& e)
            {
                nd::renderer_host::Log((std::string("ND_CVARS: couldn't read it: ") + e.what()).c_str());
            }
        }

        uint8_t* physical = renderer_host::PhysicalHostView();
        if (!physical)
            return false;
        s_memory = std::make_unique<xe::Memory>(membase, physical);
        renderer_host::SetPhysicalWriteCallback(OnPhysicalWrite);
#if GAME_DS
        // Fracture's final scene pass (MultiGradeFinalScenePass: the 1280x720
        // scene, bloom and colour grading drawn to the frame, from an F9 trace);
        // the draws after it in a frame are the HUD and menus, kept 16:9 in the
        // middle of a wider screen. No border rectangles here. Film grain stays
        // at 100% (the film_grain option is off for Fracture), so its
        // constant isn't touched.
        xe::gpu::nd_grain_ps_hash = 0x029708117BD45251ull;
        xe::gpu::nd_border_ps_hash = 1;   // (none)
#endif
#if GAME_FR
        // Fracture's final composite (F9 trace in play, 2026-12-05): the opaque
        // full-screen pass that combines the 1280x720 scene, the bloom and the
        // colour-grading lookup into the frame. The draws after it in a frame
        // are the HUD (the reload reticle first), kept 16:9 in the middle of a
        // wider screen by "HUD in the middle". No border rectangles. ND_GRAIN_PS
        // below still overrides it for testing.
        xe::gpu::nd_grain_ps_hash = 0x06E3D217F7E3183Cull;
        xe::gpu::nd_border_ps_hash = 1;
#endif
        // Diagnostics: ND_SKIP_SHADER=<hash> never draws that shader (as the
        // Shift+F9 pass probe does one at a time), e.g. to see behind a layer.
        if (const char* v = std::getenv("ND_SKIP_SHADER"))
            xe::gpu::nd_skip_shader = std::strtoull(v, nullptr, 16);
        // Diagnostics: which shader / constant the film grain slider scales.
        if (const char* v = std::getenv("ND_GRAIN_PS"))
            xe::gpu::nd_grain_ps_hash = std::strtoull(v, nullptr, 16);
        if (const char* v = std::getenv("ND_GRAIN_CONST"))   // "<constant><component>", e.g. 14x
        {
            uint32_t c = uint32_t(std::atoi(v));
            const char* comp = v;
            while (*comp >= '0' && *comp <= '9')
                comp++;
            uint32_t k = *comp == 'y' ? 1 : *comp == 'z' ? 2 : *comp == 'w' ? 3 : 0;
            xe::gpu::nd_grain_const = (256 + c) * 4 + k;
        }
        xe::gpu::nd_film_grain = float(options::FilmGrain()) / 100.0f;
        xe::gpu::nd_force_aniso = options::AnisotropicFiltering();
#if GAME_ND
        for (int i = 0; i < nd::effects::kCount; i++)
            xe::gpu::nd_effect_strength[i] = float(options::Effect(i)) / 100.0f;
#endif
#if ND_HAVE_D3D12
        xe::gpu::d3d12::nd_async_pipelines = options::AsyncShaders();
        xe::gpu::d3d12::nd_refresh_memory_every_frame = options::RefreshGpuMemory();
        // Render-to-texture results the CPU reads (Fracture recolours
        // fighters' clothing on the GPU, then reads it): read back into guest
        // memory. ND_READBACK_RESOLVE=0/1 overrides.
        {
            // Fracture turns it on only while it recolours kit (fnc_game.cpp):
            // reading every resolve back corrupted game memory now and then.
            int readback = 0;
            if (const char* v = std::getenv("ND_READBACK_RESOLVE"))
                readback = std::atoi(v);
            xe::gpu::d3d12::nd_readback_resolve = readback;
        }
        // Occlusion queries: Xenia answers them with a fixed sample count.
        // ND_OCCLUSION_SAMPLES=<n> sets it (diagnostics: the Fracture camera).
        if (const char* v = std::getenv("ND_OCCLUSION_SAMPLES"))
            cvars::query_occlusion_fake_sample_count = std::atoi(v);
        // Fracture's camera decides where to go from occlusion queries (how
        // much of each fighter it can see): with a fixed answer it swung out to
        // the crowd near the ropes. They're measured on the host GPU instead
        // (D3D12; ND_REAL_OCCLUSION=0/1 overrides).
        // Fracture's shadow maps are 24-bit float depth: converted from the
        // host's 32-bit depth only at resolve time, characters' self-shadowing
        // flickered (worse with resolution scaling). Rounded to the guest's
        // precision in the pixel shaders instead. ND_DEPTH24_PS=0/1 overrides.
        {
            // (Fight Night and Dark Sector; Fracture uses Xenia's default - these
            // settings were copied over from Fight Night.)
            bool ps = GAME_FNC || GAME_DS;
            if (const char* v = std::getenv("ND_DEPTH24_PS"))
                ps = std::atoi(v) != 0;
            cvars::depth_float24_convert_in_pixel_shader = ps;
            // Rounding to nearest (ND_DEPTH24_ROUND=1) eased the last flicker
            // on necks at 4K but broke the camera again (its visibility checks
            // came back 0 more often): truncated, as Xenia does by default.
            bool round = false;
            if (const char* v = std::getenv("ND_DEPTH24_ROUND"))
                round = std::atoi(v) != 0;
            cvars::depth_float24_round = round;
        }
        // As FNC Reborn (another Fracture port) sets it: Fracture's 2x MSAA
        // emulated with 4x samples rather than the host's own 2x pattern.
        // ND_NATIVE_2X_MSAA=0/1 overrides.
        if (GAME_FNC || GAME_DS)   // Fracture: Xenia's default
            cvars::native_2x_msaa = false;
        xe::gpu::nd_rt_no_edram_wrap = GAME_FNC || GAME_DS;   // Fracture: Xenia's default
        if (const char* v = std::getenv("ND_RT_NO_EDRAM_WRAP"))
            xe::gpu::nd_rt_no_edram_wrap = std::atoi(v) != 0;
        if (const char* v = std::getenv("ND_NATIVE_2X_MSAA"))
            cvars::native_2x_msaa = std::atoi(v) != 0;        // Not Fracture: it uses Xenia's fixed answer, as Xenia does (the setting
        // had been copied from Fight Night, whose camera needs it).
        xe::gpu::nd_real_occlusion = GAME_FNC || GAME_DS;
        if (const char* v = std::getenv("ND_REAL_OCCLUSION"))
            xe::gpu::nd_real_occlusion = std::atoi(v);
        // Skipping render target copies back to an unchanged target: right for
        // WET, but in Conan, with resolution scaling, it now and then shows a
        // stale (black) frame - about once a second.
        xe::gpu::nd_rt_copy_skip = GAME_WET;
        xe::gpu::d3d12::nd_brightness = options::Brightness();
        xe::gpu::d3d12::nd_contrast = options::Contrast();
        xe::gpu::d3d12::nd_gamma = options::Gamma();
        xe::gpu::d3d12::nd_saturation = options::Saturation();
        xe::gpu::d3d12::nd_screen_filter = options::ScreenFilter();
        xe::gpu::d3d12::nd_screen_filter_strength = options::ScreenFilterStrength();
        xe::gpu::d3d12::nd_preload_pipelines = options::ShaderPreload();
#endif
        xe::gpu::nd_gpu_progress = renderer_host::GpuProgress;
        xe::gpu::nd_log_hook = [](const char* text) { renderer_host::Log(text); };
        xe::gpu::nd_register_sync_hook = [] { renderer_host::RequestRegisterSync(); };
        s_processor = std::make_unique<xe::cpu::Processor>(s_memory.get());
        s_kernel = std::make_unique<xe::kernel::KernelState>(titleId);
        xe::ui::WindowedAppContext* appContext = nullptr;
#if XE_PLATFORM_WIN32
        if (!std::getenv("ND_HEADLESS"))
        {
            s_window = new GameWindow();
            if (s_window->Open())
                appContext = s_window->app.get();
            else
                renderer_host::Log("Renderer: could not open the game window; running without one");
        }
#endif
        // ND_GPU=d3d12 | vulkan. Direct3D 12 is Xenia's most complete backend and
        // the default on Windows; Vulkan is the fallback (and the only one on Linux).
        std::string want = std::getenv("ND_GPU") ? std::getenv("ND_GPU") : "";
        for (auto& ch : want) ch = char(std::tolower((unsigned char)ch));
        xe::X_STATUS status = xe::X_STATUS(0xC0000001);
#if ND_HAVE_D3D12
        if (want != "vulkan")
        {
            s_backend = "Direct3D 12";
            s_graphics = std::make_unique<xe::gpu::d3d12::D3D12GraphicsSystem>();
            status = s_graphics->Setup(s_processor.get(), s_kernel.get(), appContext, true);
            if (XFAILED(status))
            {
                renderer_host::Log("Renderer: Direct3D 12 initialisation failed (see xenia_gpu.log); trying Vulkan");
                s_graphics.reset();
            }
        }
#endif
        if (!s_graphics)
        {
            s_backend = "Vulkan";
            s_graphics = std::make_unique<xe::gpu::vulkan::VulkanGraphicsSystem>();
            status = s_graphics->Setup(s_processor.get(), s_kernel.get(), appContext, true);
        }
        if (XFAILED(status))
        {
            renderer_host::Log("Renderer: Vulkan initialisation failed (see xenia_gpu.log); using the stand-in GPU");
            s_graphics.reset();
            return false;
        }
#if XE_PLATFORM_WIN32
        if (appContext && s_graphics->presenter())
        {
            appContext->CallInUIThreadSynchronous([] {
                s_window->window->SetPresenter(s_graphics->presenter());
                SetUpOverlay();
            });
            renderer_host::StartThread(&GameWindow::RepaintThread, s_window, "Repaint");
        }
#endif
        s_running = true;
        char text[160];
        std::snprintf(text, sizeof(text), "Renderer: Xenia GPU emulation on %s started (%s)", s_backend, s_graphics->name().c_str());
        renderer_host::Log(text);
        // Shader / pipeline cache: everything the game has used is saved and, on
        // later runs, rebuilt before the first frame instead of when first drawn.
        if (!s_shaderCacheRoot.empty())
        {
            auto started = std::chrono::steady_clock::now();
            s_graphics->InitializeShaderStorage(std::filesystem::path(s_shaderCacheRoot), titleId, true);
            double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
            bool background = false;
#if ND_HAVE_D3D12
            background = xe::gpu::d3d12::nd_async_pipelines && !xe::gpu::d3d12::nd_preload_pipelines;
#endif
            std::snprintf(text, sizeof(text), "Renderer: shader cache in %s loaded in %.1f s%s", s_shaderCacheRoot.c_str(), seconds,
                          background ? " (pipelines finish building in the background: see xenia_gpu.log)" : "");
            renderer_host::Log(text);
        }
        // Guest output snapshots are for testing only: one every 5 s, written next to
        // the exe, filled players' drives (several GB). ND_SNAPSHOTS=1 turns on the
        // first 2 minutes' worth, ND_DUMP_FRAMES=<folder> dumps continuously.
        if (std::getenv("ND_SNAPSHOTS") || std::getenv("ND_DUMP_FRAMES"))
            renderer_host::StartThread(DumpThread, nullptr, "Frame dump");
        return true;
    }

    void SetInterruptCallback(uint32_t callback, uint32_t userData)
    {
        if (s_graphics)
            s_graphics->SetInterruptCallback(callback, userData);
    }

    void InitializeRingBuffer(uint32_t physicalAddress, uint32_t sizeLog2)
    {
        if (s_graphics)
            s_graphics->InitializeRingBuffer(physicalAddress, sizeLog2);
    }

    void EnableReadPointerWriteBack(uint32_t physicalAddress, uint32_t blockSizeLog2)
    {
        if (s_graphics)
            s_graphics->EnableReadPointerWriteBack(physicalAddress, blockSizeLog2);
    }

    void UpdateWritePointer(uint32_t value)
    {
        if (s_graphics)
        {
            if (std::getenv("ND_GPU_INVALIDATE_ALL"))   // diagnostic: bypass write watches
                OnPhysicalWrite(0, 0x20000000);
            // ND_DRAW_TRACE_AT=<seconds>: trace two frames' draws at that time.
            static const double traceAt = [] {
                const char* v = std::getenv("ND_DRAW_TRACE_AT");
                return v ? std::atof(v) : -1.0;
            }();
            static const auto t0 = std::chrono::steady_clock::now();
            static bool traced = false;
            if (traceAt >= 0 && !traced &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= traceAt)
            {
                traced = true;
                RequestDrawTrace(2);
            }
            static const double probeAt = [] {
                const char* v = std::getenv("ND_PASS_PROBE_AT");
                return v ? std::atof(v) : -1.0;
            }();
            static bool probed = false;
            if (probeAt >= 0 && !probed &&
                std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= probeAt)
            {
                probed = true;
                os::StartThread(PassProbeThread, nullptr, 1 << 20);
            }
            s_graphics->command_processor()->UpdateWritePointer(value);
        }
    }

    void WriteRegister(uint32_t index, uint32_t value)
    {
        if (!s_graphics || index >= xe::gpu::RegisterFile::kRegisterCount)
            return;
        auto& regs = *s_graphics->register_file();
        regs.values[index] = value;
        // Scratch registers written by the CPU are written back like the CP's own.
        if (index >= xe::gpu::XE_GPU_REG_SCRATCH_REG0 && index <= xe::gpu::XE_GPU_REG_SCRATCH_REG7)
        {
            uint32_t n = index - xe::gpu::XE_GPU_REG_SCRATCH_REG0;
            if ((1u << n) & regs.values[xe::gpu::XE_GPU_REG_SCRATCH_UMSK])
                xe::store_and_swap<uint32_t>(
                    s_memory->TranslatePhysical(regs.values[xe::gpu::XE_GPU_REG_SCRATCH_ADDR] + n * 4), value);
        }
    }

    void SetVsyncRate(uint32_t hz)
    {
        xe::gpu::nd_vsync_hz = hz;
        // One present per vblank (above 30 FPS): a late frame goes out at once
        // instead of waiting a whole extra vblank. ND_NO_ADAPTIVE_VBLANK=1 turns it off.
        static const bool off = std::getenv("ND_NO_ADAPTIVE_VBLANK") != nullptr;
        // WET only: tuned for one vblank per frame (Conan waits for two).
        xe::gpu::nd_adaptive_vblank = GAME_WET && !off && nd::options::Fps() > 30;
    }

    void SetResolveReadback(bool on)
    {
#if ND_HAVE_D3D12
        static const bool forced = std::getenv("ND_READBACK_RESOLVE") != nullptr;
        if (!forced)
            xe::gpu::d3d12::nd_readback_resolve = on ? 1 : 0;
#endif
    }

    uint32_t EarlyVblanks() { return xe::gpu::nd_early_vblanks.load(std::memory_order_relaxed); }

    void SetPresentInterval(uint32_t n)
    {
        if (xe::ui::nd_present_interval.exchange(n) == n)
            return;
        char text[128];
        if (n)
            std::snprintf(text, sizeof(text), "Frame pacing: each frame shown for exactly %u refreshes of the display", n);
        else
            std::snprintf(text, sizeof(text), "Frame pacing: frames presented as soon as they are ready");
        nd::renderer_host::Log(text);
    }

    bool PacingBins(int what, uint32_t bins[64])
    {
        auto& src = what ? xe::gpu::nd_flip_interval_ms : xe::gpu::nd_swap_interval_ms;
        for (int i = 0; i < 64; i++)
            bins[i] = src[i].load(std::memory_order_relaxed);
        return true;
    }

    bool VideoMemory(uint64_t& usedMB, uint64_t& budgetMB)
    {
#ifdef _WIN32
        static IDXGIAdapter3* adapter = [] {
            IDXGIAdapter3* a3 = nullptr;
            if (IDXGIAdapter1* a = gpu_info::HighPerformanceAdapter())
            {
                a->QueryInterface(IID_PPV_ARGS(&a3));
                a->Release();
            }
            return a3;
        }();
        DXGI_QUERY_VIDEO_MEMORY_INFO memory;
        if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)))
        {
            usedMB = memory.CurrentUsage >> 20;
            budgetMB = memory.Budget >> 20;
            return true;
        }
#endif
        return false;
    }

    bool GpuTimes(uint64_t us[8], uint64_t& frames)
    {
        frames = xe::gpu::nd_gpu_frames.load(std::memory_order_relaxed);
        for (int i = 0; i < 8; i++)
            us[i] = xe::gpu::nd_gpu_time_us[i].load(std::memory_order_relaxed);
        return frames != 0;
    }

    void SetResolutionScale(uint32_t scale) { s_resolutionScale = std::clamp<uint32_t>(scale, 1, 3); }

    static std::atomic<uint64_t> s_gameplayViewNs{ 0 };
    void NoteGameplayView() { s_gameplayViewNs.store(nd::os::MonotonicNs(), std::memory_order_relaxed); }

#if GAME_ND
    // The time step of the game's world (nd_mouselook.cpp): 0 exactly while paused.
    static bool WorldPaused()
    {
        uint32_t step = 1;
        if (uint8_t* base = s_memory ? s_memory->virtual_membase() : nullptr)
            std::memcpy(&step, base + 0x828DF87C, 4);
        return step == 0;
    }
#endif

    float DisplayAspect()
    {
        constexpr float k169 = 16.0f / 9.0f;
        uint32_t w = 1280, h = 720;
#if GAME_CONAN || GAME_DS || GAME_FR
        // Only gameplay (frames where the game's 3D camera was set up) fills the
        // wider screen; menus and movies stay 16:9.
        bool gameplay = nd::os::MonotonicNs() - s_gameplayViewNs.load(std::memory_order_relaxed) < 300000000ull;
        {
            // Diagnostics (sprint warp): when the wider view turns on and off.
            static std::atomic<int> s_last{ -1 }, s_changes{ 0 };
            if (s_last.exchange(gameplay) != int(gameplay) && s_changes.fetch_add(1) < 60)
                nd::renderer_host::Log(gameplay ? "Widescreen: gameplay view on" : "Widescreen: gameplay view off");
        }
#else
#if GAME_ND
        // Films, loading screens and the title have no 3D scene: they stay 16:9.
        const bool gameplay = xe::gpu::nd_scene_shown.load(std::memory_order_relaxed);
#else
        constexpr bool gameplay = true;
#endif
#endif
#if GAME_SH
        // NeverDead: the shape of the frame the game drew (its 1024x576 is
        // 16:9; wider when it takes up the wider video mode of the widescreen
        // option) - never a 16:9 frame stretched.
        (void)gameplay;
        {
            uint32_t fw, fh;
            if (nd::FrontBufferSize(fw, fh) && fw * 9 > fh * 16)
            {
                w = fw;
                h = fh;
            }
        }
#elif XE_PLATFORM_WIN32
        if (gameplay && nd::options::Widescreen() && s_window && s_window->window)
        {
            uint32_t ww = s_window->window->GetActualPhysicalWidth(), wh = s_window->window->GetActualPhysicalHeight();
            if (ww && wh && float(ww) / float(wh) > k169 + 0.01f)
            {
                w = ww;
                h = wh;
                if (float(w) / float(h) > 4.0f)
                    w = h * 4;   // wider than 36:9 isn't worth it
            }
#if GAME_ND
            if (const float chosen = ChosenAspect(); chosen != 0)
                w = uint32_t(1080 * chosen + 0.5f), h = 1080;   // with bars where the screen has another shape
#endif
        }
#endif
#if GAME_ND
        // The pause menu covers the scene with its own 16:9 picture: shown 16:9. The
        // camera behind it keeps its wide view (its field of view is put back afterwards).
        const float camera = float(w) / float(h);
        if (WorldPaused() && xe::gpu::nd_backdrop_shown.load(std::memory_order_relaxed))
            w = 1280, h = 720;
#endif
        xe::gpu::nd_display_aspect_x.store(w, std::memory_order_relaxed);
        xe::gpu::nd_display_aspect_y.store(h, std::memory_order_relaxed);
#if GAME_ND
        xe::gpu::nd_picture_wide.store(float(w) / float(h) / k169, std::memory_order_relaxed);
        return camera;
#endif
        // The HUD (drawn after the final composite) stays 16:9 in the middle.
        // (NeverDead lays its Scaleform HUD out for the wider video mode itself.)
        xe::gpu::nd_hud_squeeze.store(!GAME_SH && nd::options::WidescreenHud() ? (16.0f / 9.0f) * float(h) / float(w) : 1.0f,
                                       std::memory_order_relaxed);
        xe::gpu::nd_hide_borders.store(nd::options::HideBorders(), std::memory_order_relaxed);
        return float(w) / float(h);
    }

    void RefreshOptions()
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app)
            s_window->app->CallInUIThreadDeferred([] { ApplyPostProcessing(); });
#endif
    }

    void ToggleFullscreen()
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_window->window)
            s_window->app->CallInUIThreadDeferred([] {
                bool on = !s_window->window->IsFullscreen();
                s_window->window->SetFullscreen(on);
                options::SetFullscreen(on);
            });
#endif
    }

    void SetCursorHidden(bool hidden)
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_window->window)
            s_window->app->CallInUIThread([hidden] {
                s_window->window->SetCursorVisibility(hidden ? xe::ui::Window::CursorVisibility::kHidden
                                                             : xe::ui::Window::CursorVisibility::kVisible);
            });
#endif
    }

    void RequestPassProbe()
    {
        static std::atomic<bool> s_probing{ false };
        if (!s_graphics || s_probing.exchange(true))
            return;
        nd::renderer_host::Log("Renderer: Shift+F9 - pass probe (skipping each shader in turn)");
        os::StartThread([](void*) {
            PassProbeThread(nullptr);
            s_probing = false;
        }, nullptr, 1 << 20);
    }

    void RequestBurstCapture()
    {
        if (!s_graphics || s_burstRunning.exchange(true))
            return;
        nd::renderer_host::Log("Renderer: F8 - capturing frames (ND_BURST_FRAMES, default 48)");
        nd::renderer_host::StartThread(BurstThread, nullptr, "Burst capture");
    }

    void RefreshOverlay()
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_imgui)
            s_window->app->CallInUIThread([] { UpdateOverlay(); });
#endif
    }

    // F12 / photo mode: the next presented frame as a PNG in screenshots\.
    std::atomic<bool> s_screenshotRunning{ false };

    void ScreenshotThread(void*)
    {
        auto* cp = s_graphics ? s_graphics->command_processor() : nullptr;
        xe::ui::Presenter* presenter = s_graphics ? s_graphics->presenter() : nullptr;
        xe::ui::RawImage img;
        bool ok = false;
        if (cp && presenter)
        {
            // A frame presented after the key press (the overlay isn't in it).
            uint32_t swap = cp->nd_swap_count();
            auto start = std::chrono::steady_clock::now();
            while (cp->nd_swap_count() == swap && std::chrono::steady_clock::now() - start < std::chrono::seconds(1))
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ok = presenter->CaptureGuestOutput(img) && img.width;
        }
        if (ok)
        {
            std::error_code ec;
            std::filesystem::create_directories("screenshots", ec);
            std::time_t t = std::time(nullptr);
            std::tm tm{};
#ifdef _WIN32
            localtime_s(&tm, &t);
#else
            localtime_r(&t, &tm);
#endif
            char name[96];
            std::strftime(name, sizeof(name), "screenshots/ND_%Y-%m-%d_%H-%M-%S", &tm);
            std::string path = name;
            for (int n = 2; std::filesystem::exists(path + ".png", ec); n++)
                path = std::string(name) + "_" + std::to_string(n);
            path += ".png";
            std::vector<uint8_t> rgb(size_t(img.width) * img.height * 3);
            for (uint32_t y = 0; y < img.height; y++)
                for (uint32_t x = 0; x < img.width; x++)
                    std::memcpy(&rgb[(size_t(y) * img.width + x) * 3], img.data.data() + y * img.stride + x * 4, 3);
            ok = stbi_write_png(path.c_str(), int(img.width), int(img.height), 3, rgb.data(), int(img.width) * 3) != 0;
            std::string shown = path;
            std::replace(shown.begin(), shown.end(), '/', '\\');
            nd::renderer_host::Log(((ok ? "Screenshot saved: " : "Screenshot failed: ") + shown).c_str());
            nd::photo::SetToast(ok ? "Screenshot saved: " + shown + " (" + std::to_string(img.width) + "x" +
                                          std::to_string(img.height) + ")"
                                    : "Couldn't save the screenshot");
        }
        else
            nd::photo::SetToast("Couldn't capture the screenshot");
        s_screenshotRunning = false;
    }

    void SaveScreenshot()
    {
        if (!s_graphics || s_screenshotRunning.exchange(true))
            return;
        nd::renderer_host::StartThread(ScreenshotThread, nullptr, "Screenshot");
    }

    void SetQuitHold(float progress)
    {
#if XE_PLATFORM_WIN32
        float was = s_quitHold.exchange(progress);
        if (was < 0 && progress >= 0 && s_window && s_window->app && s_imgui)
            s_window->app->CallInUIThread([] { UpdateOverlay(); });
#else
        (void)progress;
#endif
    }

    void AchievementUnlocked()
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_imgui)
            s_window->app->CallInUIThread([] { UpdateOverlay(); });
#endif
    }

    void ToggleOverlay()
    {
#if XE_PLATFORM_WIN32
        if (s_window && s_window->app && s_imgui)
        {
            s_overlayOpen = !s_overlayOpen;
            s_window->app->CallInUIThread([] { UpdateOverlay(); });
        }
#endif
    }

    bool OverlayOpen()
    {
#if XE_PLATFORM_WIN32
        return s_overlayOpen;
#else
        return false;
#endif
    }

    void RequestDrawTrace(int frames)
    {
        xe::gpu::nd_draw_trace_frames = frames;
    }

    void RecheckTextures()
    {
        xe::gpu::nd_texture_recheck = true;
    }

    void RequestTextureDump()
    {
        xe::gpu::nd_texture_dump_frames = 2;
    }

    uint32_t ReadRegister(uint32_t index)
    {
        if (!s_graphics || index >= xe::gpu::RegisterFile::kRegisterCount)
            return 0;
        return s_graphics->register_file()->values[index];
    }
}
