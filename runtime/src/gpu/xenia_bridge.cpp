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
#include "keybinds.h"
#include "gpu_info.h"
#include "photo.h"
#include "music.h"
#include "profiler.h"
namespace nd { void SetAdaptiveWatch(bool enabled); }
#include <map>
#include <ctime>
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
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
#include "xenia/gpu/d3d12/d3d12_command_processor.h"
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

    // Width / height of the main monitor (16:9 if unknown).
    float ScreenAspect()
    {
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
        auto load = [&](const char* const* list, size_t n) -> ImFont* {
            for (size_t i = 0; i < n; i++)
                if (std::filesystem::exists(list[i]))
                {
                    ImFontConfig cfg;
                    cfg.OversampleH = 2;
                    cfg.OversampleV = 1;
                    if (ImFont* f = io.Fonts->AddFontFromFileTTF(list[i], kOverlayFontPx, &cfg, kRanges))
                        return f;
                }
            return nullptr;
        };
        s_fontRegular = load(kRegular, sizeof(kRegular) / sizeof(kRegular[0]));
        s_fontBold = load(kBold, sizeof(kBold) / sizeof(kBold[0]));
        if (!s_fontBold)
            s_fontBold = s_fontRegular;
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

    bool PopupPending()
    {
        return s_popupActive || (nd::options::AchievementPopups() && nd::achievements::HasPopup());
    }

    // Post-processing from the options (UI thread).
    void ApplyPostProcessing()
    {
        xe::gpu::nd_film_grain = float(nd::options::FilmGrain()) / 100.0f;
        xe::gpu::nd_force_aniso = nd::options::AnisotropicFiltering();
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
            if (nd::options::ShowFps())
            {
                ImGui::SetNextWindowPos(ImVec2(8 * scale, 8 * scale));
                ImGui::SetNextWindowBgAlpha(0.45f);
                ImGui::Begin("##fps", nullptr,
                             ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoFocusOnAppearing |
                                 ImGuiWindowFlags_NoNav);
                ImGui::TextColored(ImVec4(0.92f, 0.16f, 0.13f, 1.0f), "%.0f FPS", fps_);   // blood, as the launcher
                ImGui::End();
            }

            DrawPopup(io, scale);

            if (s_overlayOpen)
                DrawSettings(io, scale);
            else
            {
                DrawQuitHint(io, scale);
                DrawPhoto(io, scale);
            }

            if (!s_overlayOpen && !nd::options::ShowFps() && !PopupPending() && s_quitHold < 0 &&
                !nd::photo::Active() && nd::photo::Toast().empty())
                Close();
        }

    private:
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
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2 * scale);   // a blood edge (as the launcher)
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.72f, 0.06f, 0.06f, 0.9f));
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
            ImGui::TextColored(ImVec4(0.92f, 0.22f, 0.22f, 1.0f), "Achievement unlocked - %uG", s_popup.gamerscore);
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
            ImGui::Text("%u of %zu unlocked, %u / %uG", unlocked, list.size(), score, total);
            bool popups = nd::options::AchievementPopups();
            if (ImGui::Checkbox("Show pop-ups", &popups))
                nd::options::SetAchievementPopups(popups);
            if (!ImGui::CollapsingHeader("Achievement list", ImGuiTreeNodeFlags_DefaultOpen))
                return;
            ImGui::BeginChild("##achievements", ImVec2(560 * scale / 1.5f, 220 * scale / 1.5f), true);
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

        // Keyboard bindings: click an action, press a key. Right click clears it.
        static void DrawKeyboard()
        {
            namespace kb = nd::keybinds;
            static int capture = -1;
            static bool held[kb::kKeyCount];
            if (!ImGui::CollapsingHeader("Keyboard and mouse bindings"))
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
                        nd::options::SetKeyBinding(capture, kb::kKeys[k].name);
                        capture = -1;
                    }
                    held[k] = down;
                }
            }
#endif
            if (ImGui::BeginTable("keys", 4, ImGuiTableFlags_SizingFixedFit))
            {
                for (int i = 0; i < kb::kActionCount; i++)
                {
                    if (i % 2 == 0)
                        ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(kb::kActions[i].label);
                    ImGui::TableNextColumn();
                    std::string keys = nd::options::KeyBinding(i);
                    std::string text = capture == i ? "Press a key..." : keys.empty() ? "NONE" : keys;
                    text += "##key" + std::to_string(i);
                    if (ImGui::Button(text.c_str(), ImVec2(ImGui::GetFontSize() * 9, 0)))
                    {
                        capture = capture == i ? -1 : i;
#if XE_PLATFORM_WIN32
                        for (int k = 0; k < kb::kKeyCount; k++)
                            held[k] = (GetAsyncKeyState(kb::kKeys[k].vk) & 0x8000) != 0;
#endif
                    }
                    if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                    {
                        nd::options::SetKeyBinding(i, "NONE");
                        capture = -1;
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
                    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9);
                    std::string id = "##mouse" + std::to_string(b);
                    if (ImGui::BeginCombo(id.c_str(), kb::kPadChoices[pick].label))
                    {
                        for (int c = 0; c < kb::kPadChoiceCount; c++)
                            if (ImGui::Selectable(kb::kPadChoices[c].label, c == pick))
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
            ImGui::SameLine();
            ImGui::TextDisabled("Click, then press a key; right click clears. Two keys: neverdead.ini key_* = Q, F");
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
            ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f), "PHOTO MODE");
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
            ImU32 col = ImGui::GetColorU32(progress > 0 ? ImVec4(0.95f, 0.35f, 0.35f, 1.0f) : ImVec4(0.92f, 0.92f, 0.93f, 1.0f));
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
                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, ImVec4(0.85f, 0.2f, 0.2f, 1.0f));
                ImGui::ProgressBar(std::min(progress, 1.0f), ImVec2(-FLT_MIN, em * 0.3f), "");
                ImGui::PopStyleColor();
            }
            ImGui::End();
        }

        // ---- Settings window (F1) ----
        // Tabs of label / control rows; longer explanations are in (?) tooltips.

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
            // Immortal Edition (launcher banner art): ink black, gold and purple; sharp corners.
            st.WindowRounding = 3;
            st.ChildRounding = 2;
            st.FrameRounding = 0;
            st.PopupRounding = 2;
            st.GrabRounding = 0;
            st.TabRounding = 0;
            st.ScrollbarRounding = 0;
            st.WindowBorderSize = 1;
            st.PopupBorderSize = 1;
            st.FrameBorderSize = 0;
            st.WindowPadding = ImVec2(16, 12);
            st.FramePadding = ImVec2(8, 4);
            st.ItemSpacing = ImVec2(10, 6);
            st.ItemInnerSpacing = ImVec2(6, 4);
            st.GrabMinSize = 10;
            st.WindowTitleAlign = ImVec2(0.0f, 0.5f);
            ImVec4* c = st.Colors;
            auto rgb = [](int r, int g, int b, float a = 1.0f) { return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a); };
            const ImVec4 bg = rgb(14, 11, 18, 0.97f), panel = rgb(35, 27, 46), panelHi = rgb(62, 34, 96),
                         gold = rgb(242, 183, 5), goldHi = rgb(255, 212, 64), purple = rgb(94, 43, 151),
                         text = rgb(238, 232, 242), dim = rgb(139, 127, 150);
            c[ImGuiCol_Text] = text;
            c[ImGuiCol_TextDisabled] = dim;
            c[ImGuiCol_WindowBg] = bg;
            c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
            c[ImGuiCol_PopupBg] = rgb(20, 15, 26, 0.98f);
            c[ImGuiCol_Border] = rgb(58, 35, 80);
            c[ImGuiCol_FrameBg] = panel;
            c[ImGuiCol_FrameBgHovered] = panelHi;
            c[ImGuiCol_FrameBgActive] = panelHi;
            c[ImGuiCol_TitleBg] = bg;
            c[ImGuiCol_TitleBgActive] = bg;
            c[ImGuiCol_TitleBgCollapsed] = bg;
            c[ImGuiCol_CheckMark] = gold;
            c[ImGuiCol_SliderGrab] = gold;
            c[ImGuiCol_SliderGrabActive] = goldHi;
            c[ImGuiCol_Button] = panel;
            c[ImGuiCol_ButtonHovered] = panelHi;
            c[ImGuiCol_ButtonActive] = purple;
            c[ImGuiCol_Header] = panelHi;
            c[ImGuiCol_HeaderHovered] = purple;
            c[ImGuiCol_HeaderActive] = purple;
            c[ImGuiCol_Separator] = rgb(46, 33, 64);
            c[ImGuiCol_Tab] = panel;
            c[ImGuiCol_TabHovered] = panelHi;
            c[ImGuiCol_TabActive] = purple;
            c[ImGuiCol_TabUnfocused] = panel;
            c[ImGuiCol_TabUnfocusedActive] = purple;
            c[ImGuiCol_PlotHistogram] = gold;
            c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
            c[ImGuiCol_ScrollbarGrab] = panel;
            c[ImGuiCol_ScrollbarGrabHovered] = panelHi;
            c[ImGuiCol_ScrollbarGrabActive] = purple;
            c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.55f);
            st.ScaleAllSizes(scale / 1.5f);
        }

        static bool BeginRows(const char* id)
        {
            if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp))
                return false;
            ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 15.0f);
            ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch);
            return true;
        }

        // A row: the label (with an optional (?) tooltip), then the control.
        static void Row(const char* label, const char* help = nullptr)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label);
            if (help)
            {
                ImGui::SameLine(0, 4);
                ImGui::TextDisabled("(?)");
                if (ImGui::IsItemHovered())
                {
                    ImGui::BeginTooltip();
                    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24);
                    ImGui::TextUnformatted(help);
                    ImGui::PopTextWrapPos();
                    ImGui::EndTooltip();
                }
            }
            ImGui::TableNextColumn();
            ImGui::SetNextItemWidth(-FLT_MIN);
        }

        static bool RowCheck(const char* label, bool* v, const char* help = nullptr)
        {
            Row(label, help);
            ImGui::PushID(label);
            bool changed = ImGui::Checkbox("##v", v);
            ImGui::PopID();
            return changed;
        }

        static bool RowCombo(const char* label, int* index, const char* const* items, int count, const char* help = nullptr)
        {
            Row(label, help);
            ImGui::PushID(label);
            bool changed = ImGui::Combo("##v", index, items, count);
            {
                // A purple edge on the left of each choice box (the Immortal Edition look).
                ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
                ImGui::GetWindowDrawList()->AddRectFilled(lo, ImVec2(lo.x + 2.0f, hi.y), IM_COL32(94, 43, 151, 255));
            }
            ImGui::PopID();
            return changed;
        }

        static void Note(const char* text)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TableNextColumn();
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(ImVec4(1.0f, 0.80f, 0.35f, 1.0f), "%s", text);   // pale gold
            ImGui::PopTextWrapPos();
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
            ImGui::EndTable();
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
            if (RowCheck("FPS counter", &showFps))
                nd::options::SetShowFps(showFps);
#if GAME_WET
            ImGui::EndTable();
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
            ImGui::EndTable();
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
                ImGui::SliderInt("##musicvol", &pick, 0, 100, "%d%%");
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
            ImGui::EndTable();
        }

        void TabDisplay()
        {
            if (!BeginRows("display"))
                return;
            bool fullscreen = s_window && s_window->window && s_window->window->IsFullscreen();
            if (RowCheck("Borderless fullscreen", &fullscreen, "Also F11."))
            {
                // Not while painting: switching resizes the swap chain the
                // presenter is drawing into (that crashed in the driver).
                s_window->app->CallInUIThreadDeferred([fullscreen] { s_window->window->SetFullscreen(fullscreen); });
                nd::options::SetFullscreen(fullscreen);
            }
            {
                bool remember = nd::options::RememberWindow();
                if (RowCheck("Remember window size and position", &remember, "The window reopens where you left it."))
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
                if (wide != (nd::GuestVideoWidth() > 1280))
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
                ImGui::SliderInt("##fov", &pick, 60, 130, "%d\xC2\xB0");
                if (pick != fov)
                    nd::options::SetFov(pick);
            }
#endif
#if GAME_SH
            {
                int fov = nd::options::CameraFov(), pick = fov;
                Row("Field of view", "The camera's view, in percent of the game's own (100%). Wider shows more around Rick.");
                ImGui::SliderInt("##camfov", &pick, 50, 250, "%d%%");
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
                Row("Camera left/right (experimental)", "How fast the right stick turns the camera left and right. Off = the game's own speed.");
                ImGui::Combo("##camspeed", &pick, kCamNames, IM_ARRAYSIZE(kCamNames));
                if (pick != cur)
                    nd::options::SetCameraSpeed(kCamPresets[pick]);
            }
            {
                int speed = nd::options::CameraSpeedVertical(), pick = speed;
                Row("Camera up/down (experimental)", "How fast the right stick turns the camera up and down, in percent of the game's own (100% = off).");
                ImGui::SliderInt("##camspeedv", &pick, 25, 200, "%d%%");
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
                ImGui::SliderInt("##camfov", &pick, 50, GAME_ND ? 170 : 110, "%d\xC2\xB0");
                if (pick != fov)
                    nd::options::SetCameraFov(pick);
            }
#endif

            bool vsync = nd::options::Vsync();
            if (RowCheck("V-Sync", &vsync, "No tearing. Turn off for G-Sync / FreeSync. Takes effect at the next start."))
                nd::options::SetVsync(vsync);
            ImGui::EndTable();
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
            ImGui::EndTable();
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
                RowCombo("Anti-aliasing", &aaPick, kNames, 4);
            }
            {
                static const char* kNames[] = { "Bilinear", "AMD CAS (sharpen)", "AMD FSR (upscale)", "NVIDIA NIS (upscale)" };
                RowCombo("Scaling", &filterPick, kNames, 4, "How the image is scaled to the window or screen.");
            }
            if (filterPick == 3)
            {
                Row("NIS sharpness");
                ImGui::SliderInt("##nis", &sharpPick, 0, 100, "%d%%");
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
                Row("Brightness");
                ImGui::SliderInt("##brightness", &nb, -50, 50, "%d");
                Row("Contrast");
                ImGui::SliderInt("##contrast", &nc, 50, 150, "%d%%");
                Row("Gamma");
                ImGui::SliderInt("##gamma", &ng, 50, 150, "%d%%");
                Row("Colour");
                ImGui::SliderInt("##saturation", &ns, 0, 200, "%d%%");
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
                    Row("Filter strength");
                    ImGui::SliderInt("##filterstrength", &nsfs, 0, 100, "%d%%");
                }
                if (nsf != sf || nsfs != sfs)
                {
                    nd::options::SetScreenFilter(nsf, nsfs);
                    ApplyPostProcessing();
                }
                if (nb != 0 || nc != 100 || ng != 100 || ns != 100)
                {
                    if (ImGui::SmallButton("Reset picture"))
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
                ImGui::SliderInt("##grain", &pick, 0, 100, "%d%%");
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
            ImGui::EndTable();
        }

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
                    Row("Custom rate");
                    ImGui::SliderInt("##rate", &pick, 30, 360, "%d FPS");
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
#if GAME_ND && ND_HAVE_D3D12
            // Diagnostic (off at every start): every 600 frames, xenia_gpu.log gets
            // what the GPU's emulation work is - texture loads, resolves and render
            // target copies by name - plus one frame's work in order.
            bool workLog = xe::gpu::d3d12::D3D12CommandProcessor::nd_work_logging_;
            if (RowCheck("Log GPU work (diagnostic)", &workLog,
                         "Writes what the GPU spends its time on (texture loads, resolves, render target copies) to "
                         "xenia_gpu.log every 10 s. Costs a little speed; off at every start."))
            {
                xe::gpu::d3d12::D3D12CommandProcessor::nd_work_logging_ = workLog;
                nd::renderer_host::Log(workLog ? "GPU work log: on (xenia_gpu.log)" : "GPU work log: off");
            }
            // Performance tests (not saved: back to normal at every start).
            bool shadows = !xe::gpu::nd_no_shadows.load(std::memory_order_relaxed);
            if (RowCheck("Shadows (test)", &shadows,
                         "Off skips drawing the shadow maps (about a third of the draws): shows how much shadows cost. "
                         "Objects may look flat or oddly shadowed while off. Back on at every start."))
            {
                xe::gpu::nd_no_shadows.store(!shadows, std::memory_order_relaxed);
                nd::renderer_host::Log(shadows ? "Performance test: shadows on" : "Performance test: shadows off");
            }
            static bool fewerTraps = false;
            if (RowCheck("Fewer write traps (test)", &fewerTraps,
                         "On stops trapping every write to memory the game rewrites each frame, and checks it once per "
                         "GPU kick instead. Traps are slow under Proton, so this shows what they cost on the handheld. "
                         "Models may glitch (stretch or turn see-through) while on. Off at every start."))
            {
                nd::SetAdaptiveWatch(fewerTraps);
                nd::renderer_host::Log(fewerTraps ? "Performance test: fewer write traps on"
                                                  : "Performance test: fewer write traps off");
            }
            bool uiTest = nd::renderer::UiVblankTest();
            if (RowCheck("UI vblank: sleep instead of polling (A/B test)", &uiTest,
                         "The emulator's UI tick thread waits for each vblank by polling under Proton (about 40% of a "
                         "core). On alternates every 20 s between that and a sleeping 60 Hz timer, and logs FPS and the "
                         "CPU use of the game's main thread and that thread for each phase. Check that this menu and "
                         "pop-ups still draw smoothly. Off at every start."))
            {
                nd::renderer::SetUiVblankTest(uiTest);
                nd::renderer_host::Log(uiTest ? "Performance test: UI vblank A/B test on"
                                              : "Performance test: UI vblank A/B test off");
            }
            static bool profiling = false;
            if (RowCheck("CPU profile, 20 s (test)", &profiling,
                         "Records where every thread spends its time for 20 seconds, then writes profile.txt next "
                         "to the game. Keep playing meanwhile."))
            {
                if (profiling)
                {
                    nd::profiler::Start(20.0);
                    nd::renderer_host::Log("Performance test: CPU profile started (20 s, profile.txt)");
                }
                profiling = false;
            }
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
            ImGui::EndTable();
        }

        void TabControls()
        {
            auto pads = nd::ConnectedControllers();
            bool any = false;
            for (size_t i = 0; i < pads.size(); i++)
                if (!pads[i].empty())
                {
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
                if (RowCheck("Vibration", &vibration))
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
                Row("Mouse sensitivity");
                ImGui::SliderInt("##sens", &pick, 1, 200);
                if (pick != sens)
                    nd::options::SetMouseSensitivity(pick);
                bool invert = nd::options::MouseInvertY();
                if (RowCheck("Invert mouse Y", &invert))
                    nd::options::SetMouseInvertY(invert);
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
                ImGui::EndTable();
            }
            ImGui::Spacing();
            DrawKeyboard();
        }

        void DrawSettings(ImGuiIO& io, float scale)
        {
            ApplyStyle(scale);
            float em = ImGui::GetFontSize();
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Appearing,
                                    ImVec2(0.5f, 0.5f));
            float width = std::min(em * 44, io.DisplaySize.x * 0.95f);
            ImGui::SetNextWindowSizeConstraints(ImVec2(width, 0), ImVec2(width, io.DisplaySize.y * 0.9f));
            bool open = true;
            if (!ImGui::Begin("NeverDead Recompiled###settings", &open,
                              ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar))
            {
                ImGui::End();
                return;
            }
            {
                // Header (Immortal Edition art): NEVERDEAD in gold with a black
                // drop shadow and ink spots, IMMORTAL EDITION in spaced purple, the
                // version, a close button, then a gold-to-purple rule.
                ImDrawList* dl = ImGui::GetWindowDrawList();
                {
                    // A gold-to-purple bar down the window's left edge.
                    ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
                    dl->AddRectFilledMultiColor(wp, ImVec2(wp.x + 4 * scale / 1.5f, wp.y + ws.y), IM_COL32(242, 183, 5, 255),
                                                IM_COL32(242, 183, 5, 255), IM_COL32(94, 43, 151, 255), IM_COL32(94, 43, 151, 255));
                }
                ImGui::PushFont(s_fontBold ? s_fontBold : ImGui::GetFont());
                ImGui::SetWindowFontScale(1.6f);
                {
                    ImVec2 at = ImGui::GetCursorScreenPos();
                    float sh = 2.0f * scale / 1.5f;
                    dl->AddText(ImVec2(at.x + sh, at.y + sh), IM_COL32(0, 0, 0, 255), "NEVERDEAD");
                }
                ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.02f, 1.0f), "NEVERDEAD");
                {
                    ImVec2 lo = ImGui::GetItemRectMin(), hi = ImGui::GetItemRectMax();
                    float w = hi.x - lo.x, h = hi.y - lo.y, u = scale / 1.5f;
                    dl->AddCircleFilled(ImVec2(lo.x + w * 0.88f, lo.y + h * 0.02f), 3.0f * u, IM_COL32(94, 43, 151, 255));
                    dl->AddCircleFilled(ImVec2(lo.x + w * 1.03f, lo.y + h * 0.85f), 2.0f * u, IM_COL32(242, 183, 5, 255));
                    dl->AddCircleFilled(ImVec2(lo.x + w * 0.04f, lo.y + h * 0.95f), 1.6f * u, IM_COL32(94, 43, 151, 255));
                    dl->AddCircleFilled(ImVec2(lo.x + w * 0.79f, lo.y + h * 1.0f), 2.5f * u, IM_COL32(0, 0, 0, 255));
                }
                ImGui::SetWindowFontScale(0.85f);
                ImGui::SameLine(0, em * 0.7f);
                {
                    // Spaced capitals: each letter placed by hand.
                    const char* sub = "IMMORTAL EDITION";
                    ImVec2 at = ImGui::GetCursorScreenPos();
                    float lineH = ImGui::GetTextLineHeight() / 0.85f * 1.6f;
                    at.y += lineH - ImGui::GetTextLineHeight() - 3.0f * scale / 1.5f;
                    float x = at.x, gap = em * 0.22f;
                    for (const char* p = sub; *p; p++)
                    {
                        char ch[2] = { *p, 0 };
                        dl->AddText(ImVec2(x, at.y), IM_COL32(165, 123, 214, 255), ch);
                        x += ImGui::CalcTextSize(ch).x + gap;
                    }
                    ImGui::Dummy(ImVec2(x - at.x, 1));
                }
                ImGui::SetWindowFontScale(1.0f);
                ImGui::PopFont();
                ImGui::SameLine(0, em * 0.6f);
                ImGui::TextDisabled("%s", ND_VERSION);
                float closeW = ImGui::GetFrameHeight();
                ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - closeW);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0, 0, 0, 0));
                if (ImGui::Button("X##close", ImVec2(closeW, closeW)))
                    open = false;
                ImGui::PopStyleColor();
                ImVec2 a = ImGui::GetCursorScreenPos();
                float w = ImGui::GetContentRegionAvail().x, t = 3 * scale / 1.5f;
                dl->AddRectFilled(a, ImVec2(a.x + w * 0.3f, a.y + t), IM_COL32(242, 183, 5, 255));
                dl->AddRectFilledMultiColor(ImVec2(a.x + w * 0.3f, a.y), ImVec2(a.x + w * 0.7f, a.y + t), IM_COL32(242, 183, 5, 255),
                                            IM_COL32(94, 43, 151, 255), IM_COL32(94, 43, 151, 255), IM_COL32(242, 183, 5, 255));
                dl->AddRectFilledMultiColor(ImVec2(a.x + w * 0.7f, a.y), ImVec2(a.x + w, a.y + t), IM_COL32(94, 43, 151, 255),
                                            IM_COL32(94, 43, 151, 0), IM_COL32(94, 43, 151, 0), IM_COL32(94, 43, 151, 255));
                ImGui::Dummy(ImVec2(w, 6 * scale / 1.5f));
            }
            {
                // Tabs: slanted panels, the chosen one gold with dark text.
                static int s_tab = 0;
                std::vector<const char*> tabs = { "General", "Display", "Graphics" };
#if GAME_FR
                tabs.push_back("Character");
#endif
#if GAME_DS
                tabs.push_back("Game");
#endif
                tabs.push_back("Performance");
                tabs.push_back("Controls");
                tabs.push_back("Achievements");
                if (s_tab >= int(tabs.size()))
                    s_tab = 0;
                ImDrawList* dl = ImGui::GetWindowDrawList();
                float h = ImGui::GetFrameHeight() * 1.15f, slant = h * 0.22f, padX = em * 0.75f;
                for (int i = 0; i < int(tabs.size()); i++)
                {
                    if (i)
                        ImGui::SameLine(0, em * 0.2f);
                    bool on = i == s_tab;
                    ImGui::PushFont(on && s_fontBold ? s_fontBold : ImGui::GetFont());
                    ImVec2 ts = ImGui::CalcTextSize(tabs[i]);
                    ImVec2 lo = ImGui::GetCursorScreenPos();
                    ImVec2 size(ts.x + padX * 2 + slant, h);
                    ImGui::PushID(i);
                    if (ImGui::InvisibleButton("tab", size))
                        s_tab = i;
                    ImGui::PopID();
                    bool hot = ImGui::IsItemHovered();
                    ImU32 fill = on ? IM_COL32(242, 183, 5, 255) : hot ? IM_COL32(62, 34, 96, 255) : IM_COL32(31, 24, 40, 255);
                    dl->AddQuadFilled(ImVec2(lo.x + slant, lo.y), ImVec2(lo.x + size.x, lo.y), ImVec2(lo.x + size.x - slant, lo.y + h),
                                      ImVec2(lo.x, lo.y + h), fill);
                    dl->AddText(ImVec2(lo.x + slant * 0.5f + padX, lo.y + (h - ts.y) * 0.5f),
                                on ? IM_COL32(18, 14, 22, 255) : IM_COL32(185, 174, 196, 255), tabs[i]);
                    ImGui::PopFont();
                }
                ImGui::Spacing();
                ImGui::Spacing();
                const char* cur = tabs[s_tab];
                if (!std::strcmp(cur, "General")) TabGeneral();
                else if (!std::strcmp(cur, "Display")) TabDisplay();
                else if (!std::strcmp(cur, "Graphics")) TabGraphics();
#if GAME_FR
                else if (!std::strcmp(cur, "Character")) TabCharacter();
#endif
#if GAME_DS
                else if (!std::strcmp(cur, "Game")) TabGame();
#endif
                else if (!std::strcmp(cur, "Performance")) TabPerformance();
                else if (!std::strcmp(cur, "Controls")) TabControls();
                else DrawAchievements(scale);
            }
            ImGui::Spacing();
            ImGui::Separator();
            ImGui::Spacing();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("Saved automatically  \xC2\xB7  F1 closes");
            ImGui::SameLine();
            if (ImGui::SmallButton("Reset to defaults"))
                ImGui::OpenPopup("Reset all options?");
            ImGui::SameLine();
            if (ImGui::SmallButton("Handheld preset"))
                ImGui::OpenPopup("Use the handheld preset?");
            if (ImGui::BeginPopupModal("Use the handheld preset?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            {
                ImGui::TextUnformatted("For handheld PCs (Ryzen Z1 Extreme and similar):");
                ImGui::TextDisabled("720p upscaled with AMD FSR, FXAA, 40 FPS, render target path,");
                ImGui::TextDisabled("shaders built before play.");
                ImGui::TextDisabled("The resolution and render path change at the next start.");
                ImGui::Spacing();
                if (ImGui::Button("Apply"))
                {
                    nd::options::ApplyHandheldPreset();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            if (ImGui::BeginPopupModal("Reset all options?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            {
                ImGui::TextUnformatted("Every option goes back to its default.");
                ImGui::TextDisabled("Kept: key bindings, window and display, resolution, anti-aliasing and filter.");
                ImGui::Spacing();
                if (ImGui::Button("Reset"))
                {
                    nd::options::ResetDefaults();
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel"))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            float quitWidth = ImGui::CalcTextSize("Quit to desktop").x + ImGui::GetStyle().FramePadding.x * 2;
            ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - quitWidth);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.37f, 0.17f, 0.59f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.50f, 0.25f, 0.76f, 1.0f));
            if (ImGui::Button("Quit to desktop"))
                ImGui::OpenPopup("Quit NeverDead?");
            ImGui::PopStyleColor(2);
            if (ImGui::BeginPopupModal("Quit NeverDead?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            {
                ImGui::TextUnformatted("Progress since the last checkpoint will be lost.");
                ImGui::Spacing();
                if (ImGui::Button("Quit", ImVec2(em * 7, 0)))
                {
                    nd::renderer_host::Log("Quit to desktop (settings)");
                    nd::renderer_host::ExitProcess();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", ImVec2(em * 7, 0)))
                    ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
            ImGui::End();
            if (!open)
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
        if (!s_overlay && (s_overlayOpen || nd::options::ShowFps() || PopupPending() || s_quitHold >= 0 ||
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
        LoadOverlayFonts(s_imgui->GetIO());   // before the font texture is built
        s_imgui->SetPresenterAndImmediateDrawer(presenter, s_immediateDrawer.get());
        ApplyPostProcessing();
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
    // by default one every 5 s for the first 2 minutes into "frames/", each logged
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

    bool TextureStats(uint64_t v[9], std::string& report)
    {
#if ND_HAVE_D3D12
        namespace g = xe::gpu;
        std::atomic<uint64_t>* a[9] = { &g::nd_tex_loads, &g::nd_tex_loads_resolved, &g::nd_tex_loads_repeat,
                                        &g::nd_tex_load_bytes, &g::nd_tex_load_bytes_resolved, &g::nd_resolves,
                                        &g::nd_resolve_bytes, &g::nd_resolves_read_back, &g::nd_tex_frames };
        for (int i = 0; i < 9; i++)
            v[i] = a[i]->load(std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g::nd_tex_report_mutex);
        report = g::nd_tex_report;
        return true;
#else
        for (int i = 0; i < 9; i++)
            v[i] = 0;
        report.clear();
        return false;
#endif
    }

    static std::atomic<bool> s_uiVblankTest{ false };
    void SetUiVblankTest(bool on) { s_uiVblankTest = on; }
    bool UiVblankTest() { return s_uiVblankTest.load(std::memory_order_relaxed); }
    void SetUiVblankSleep(bool on) { xe::ui::nd_ui_vblank_sleep = on; }
    uint32_t UiVblankThreadId() { return xe::ui::nd_ui_vblank_tid.load(std::memory_order_relaxed); }

    bool UiVblankStats(uint64_t& waits, uint64_t& fails, uint64_t& waitNs, uint64_t& loops)
    {
        waits = xe::ui::nd_ui_vblank_waits.load(std::memory_order_relaxed);
        fails = xe::ui::nd_ui_vblank_fails.load(std::memory_order_relaxed);
        waitNs = xe::ui::nd_ui_vblank_wait_ns.load(std::memory_order_relaxed);
        loops = xe::ui::nd_ui_vblank_loops.load(std::memory_order_relaxed);
        return true;
    }

    bool CommandThreadParts(double ms[20], uint64_t& draws, uint64_t& submissions, uint64_t& packets)
    {
#if ND_HAVE_D3D12
        namespace d = xe::gpu;
        static_assert(d::kNdCpPartCount == 20, "CommandThreadParts: 20 parts");
        double perMs = d::NdTscPerNs() * 1e6;
        for (int i = 0; i < 20; i++)
            ms[i] = double(d::nd_cp_part[i].load(std::memory_order_relaxed)) / perMs;
        draws = d::nd_cp_draw_calls.load(std::memory_order_relaxed);
        submissions = d::nd_cp_submissions.load(std::memory_order_relaxed);
        packets = d::nd_cp_packets.load(std::memory_order_relaxed);
        return true;
#else
        draws = submissions = packets = 0;
        for (int i = 0; i < 20; i++)
            ms[i] = 0;
        return false;
#endif
    }

    bool CommandThreadTimes(uint64_t ns[5])
    {
        for (int i = 0; i < 5; i++)
            ns[i] = xe::gpu::nd_cp_ns[i].load(std::memory_order_relaxed);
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
        constexpr bool gameplay = true;
#endif
#if GAME_SH
        // Splatterhouse: the shape of the frame the game drew (its 1024x576 is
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
        }
#endif
        xe::gpu::nd_display_aspect_x.store(w, std::memory_order_relaxed);
        xe::gpu::nd_display_aspect_y.store(h, std::memory_order_relaxed);
        // The HUD (drawn after the final composite) stays 16:9 in the middle.
        // (Splatterhouse lays its Scaleform HUD out for the wider video mode itself.)
        xe::gpu::nd_hud_squeeze.store(!GAME_SH && nd::options::WidescreenHud() ? (16.0f / 9.0f) * float(h) / float(w) : 1.0f,
                                       std::memory_order_relaxed);
        xe::gpu::nd_hide_borders.store(nd::options::HideBorders(), std::memory_order_relaxed);
        return float(w) / float(h);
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
