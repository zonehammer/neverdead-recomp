// Interface between the kernel's Vd* imports (kernel/gpu.cpp) and the renderer
// (gpu/xenia_bridge.cpp, Xenia's GPU emulation on Vulkan). Kept free of both the
// kernel's and Xenia's headers so neither leaks into the other.
#pragma once
#include <string>
#include <cstddef>
#include <cstdint>

namespace nd::renderer
{
    // True if the renderer was built in and not disabled (ND_RENDERER=0).
    bool Enabled();

    // Creates the Vulkan device, Xenia's graphics system and its command processor.
    // Returns false (after logging why) if no usable Vulkan device exists; the
    // kernel then falls back to its stand-in command processor.
    bool Start(uint8_t* membase, uint32_t titleId);
    // Folder for the shader / pipeline cache (before Start); empty = no cache.
    void SetShaderCacheRoot(const std::string& path);
    bool Running();

    void SetInterruptCallback(uint32_t callback, uint32_t userData);
    void InitializeRingBuffer(uint32_t physicalAddress, uint32_t sizeLog2);
    void EnableReadPointerWriteBack(uint32_t physicalAddress, uint32_t blockSizeLog2);
    // The title wrote CP_RB_WPTR (MMIO is plain memory; the kernel polls it).
    void UpdateWritePointer(uint32_t value);
    // The title wrote a GPU register through MMIO.
    void WriteRegister(uint32_t index, uint32_t value);
    uint32_t ReadRegister(uint32_t index);
    // Logs every draw of the next `frames` frames (diagnostics, F9).
    void RequestDrawTrace(int frames);
    // Ctrl+F9: saves the textures the next frame's draws read to texdump\ (diagnostics).
    void RequestTextureDump();
    // An achievement pop-up is waiting (achievements.cpp); any thread.
    void AchievementUnlocked();
    // F8: saves the next 48 presented frames to frames/burst_*.png (diagnostics).
    void RequestBurstCapture();
    // Shift+F9: skip each shader in use in turn and log the screen's brightness
    // each time (PASS PROBE lines in xenia_gpu.log), to find what draws a black
    // or wrong layer.
    void RequestPassProbe();
    // Hides the cursor over the game window while the mouse aims (any thread).
    void SetCursorHidden(bool hidden);
    // Guest vblank rate (60 Hz normally).
    void SetVsyncRate(uint32_t hz);
    // Vblanks released early for a late frame so far (adaptive vblank).
    uint32_t EarlyVblanks();
    // The GPU emulation's command thread, total ns: waiting for the title's
    // commands, executing them, flip waits, other waits, waiting for the GPU.
    bool CommandThreadTimes(uint64_t ns[5]);
    // The presenter's UI vblank thread: waits, failed waits, ns waiting, loops (cumulative).
    bool UiVblankStats(uint64_t& waits, uint64_t& fails, uint64_t& waitNs, uint64_t& loops);
    // A/B test (F1): the UI vblank thread sleeps on a 60 Hz timer instead of
    // the driver's vblank wait. The test alternates the two every 20 s.
    // Texture loads vs resolves (totals since start): loads, loads over memory
    // resolved in the same frame, repeat loads of memory already loaded that
    // frame, bytes, bytes after resolves, resolves, resolve bytes, resolves
    // read back in the same frame, frames. report = top textures (multi-line).
    bool TextureStats(uint64_t v[9], std::string& report);
    void SetUiVblankTest(bool on);
    bool UiVblankTest();
    void SetUiVblankSleep(bool on);
    uint32_t UiVblankThreadId();
    // The translation time split into 20 parts (ms, cumulative; see NdCpPart in
    // xenia/gpu/nd_cp_profile.h), draws, submissions and packets so far.
    bool CommandThreadParts(double ms[20], uint64_t& draws, uint64_t& submissions, uint64_t& packets);
    // Copy render-to-texture results back into guest memory (Fracture kit recolouring).
    void SetResolveReadback(bool on);
    // GPU time so far in microseconds per kind of work (draws, render target
    // copies, resolves, texture loads, uploads, output, idle between
    // submissions, resolves' render target reads) and the number of frames measured; false if not measured.
    bool GpuTimes(uint64_t us[8], uint64_t& frames);
    // Video memory this process uses on the card and the system's budget for it.
    bool VideoMemory(uint64_t& usedMB, uint64_t& budgetMB);
    // Rendering resolution scale (1 = 720p, 2 = 1440p, 3 = 2160p); before Start.
    void SetResolutionScale(uint32_t scale);
    void ToggleFullscreen();
    // Width / height the game is shown at: 16:9, or the window's shape with the
    // widescreen option (never narrower than 16:9). Passes it on to the presenter.
    float DisplayAspect();
    // The game set up its 3D camera this frame (gameplay): only then does a wider
    // screen get the wide view (Conan, Fracture); menus and movies stay 16:9.
    void NoteGameplayView();
    // F1 settings overlay; while it's open the keyboard doesn't drive the game.
    void ToggleOverlay();
    // Looks at every texture again (the outfit colour changed).
    void RecheckTextures();
    bool OverlayOpen();
    // Pause menu "hold Back to quit" hint: < 0 hidden (not paused), else how far
    // the hold has got (0..1). Any thread.
    void SetQuitHold(float progress);
    // Saves the game's next frame (without the overlay) to screenshots\ND_<date>_<time>.png (F12).
    void SaveScreenshot();
    // Makes sure the overlay exists to draw something new (photo mode, a message); any thread.
    void RefreshOverlay();
}

// Provided by the kernel for the renderer's threads.
namespace nd::renderer_host
{
    // The GPU wrote a fence or similar (gpu_wait.cpp wakes the render thread).
    void GpuProgress();
    // Write-watch trace around an F8 burst capture (memory.h).
    void StartWatchTrace();
    void StopWatchTrace(const char* path);
    void TraceEvent(char type, uint32_t a, uint32_t b);
    // Starts a host thread that can call guest code.
    void StartThread(void (*entry)(void*), void* arg, const char* name);
    // Gives the calling host thread a guest context (stack, PCR); returns it (PPCContext*).
    void* AdoptThread(const char* name);
    // Runs a guest function as an interrupt on `ctx`'s thread (registers preserved).
    uint64_t CallInterrupt(void* ctx, uint32_t address, const uint64_t* args, size_t count);
    // PCR "current processor" byte, which interrupt handlers read.
    void SetActiveCpu(void* ctx, uint32_t cpu);
    void Log(const char* text);
    [[noreturn]] void ExitProcess();
    // Physical memory: an unwatched mapping, and write watches on guest views.
    uint8_t* PhysicalHostView();
    void WatchPhysical(uint32_t physStart, uint32_t length);
    // Routes write-watch hits to `callback` (the renderer's invalidation).
    void SetPhysicalWriteCallback(void (*callback)(uint32_t physStart, uint32_t length));
    void UnwatchPhysical(uint32_t physStart, uint32_t length);
    // Asks the GPU thread to mirror the title's register writes into the renderer now.
    void RequestRegisterSync();
    // A small texture a draw is about to read (prompts.cpp may redraw an in-world button).
    void WorldTextureSeen(uint32_t phys, uint8_t* data, uint32_t format, uint32_t w, uint32_t h, bool tiled,
                          uint32_t endian, uint32_t pitch, uint32_t mipPhys, uint8_t* mipData, uint32_t mipSize,
                          uint32_t baseSize);
}
