// Built instead of the renderer when ND_RENDERER is OFF.
#include "gpu/renderer.h"

namespace nd::renderer
{
    bool Enabled() { return false; }
    bool Start(uint8_t*, uint32_t) { return false; }
    bool Running() { return false; }
    void SetInterruptCallback(uint32_t, uint32_t) {}
    void InitializeRingBuffer(uint32_t, uint32_t) {}
    void EnableReadPointerWriteBack(uint32_t, uint32_t) {}
    void UpdateWritePointer(uint32_t) {}
    void WriteRegister(uint32_t, uint32_t) {}
    void RequestDrawTrace(int) {}
    void AchievementUnlocked() {}
    void RequestBurstCapture() {}
    void SetShaderCacheRoot(const std::string&) {}
    void SetCursorHidden(bool) {}
    void SetVsyncRate(uint32_t) {}
    void SetResolveReadback(bool) {}
    uint32_t EarlyVblanks() { return 0; }
    bool CommandThreadTimes(uint64_t ns[5]) { for (int i = 0; i < 5; i++) ns[i] = 0; return false; }
    bool TextureStats(uint64_t v[9], std::string& report) { for (int i = 0; i < 9; i++) v[i] = 0; report.clear(); return false; }
    void SetUiVblankTest(bool) {}
    bool UiVblankTest() { return false; }
    void SetUiVblankSleep(bool) {}
    uint32_t UiVblankThreadId() { return 0; }
    bool UiVblankStats(uint64_t& w, uint64_t& f, uint64_t& n, uint64_t& l) { w = f = n = l = 0; return false; }
    bool CommandThreadParts(double ms[20], uint64_t& draws, uint64_t& submissions, uint64_t& packets) { draws = submissions = packets = 0; for (int i = 0; i < 20; i++) ms[i] = 0; return false; }
    bool GpuTimes(uint64_t*, uint64_t& frames) { frames = 0; return false; }
    bool VideoMemory(uint64_t&, uint64_t&) { return false; }
    void SetResolutionScale(uint32_t) {}
    void ToggleFullscreen() {}
    void ToggleOverlay() {}
    bool OverlayOpen() { return false; }
    uint32_t ReadRegister(uint32_t) { return 0; }
    float DisplayAspect() { return 16.0f / 9.0f; }
    void NoteGameplayView() {}
    void SaveScreenshot() {}
    void RefreshOverlay() {}
}
