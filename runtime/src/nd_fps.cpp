// NeverDead: frame rates above the game's 30.
//
// Based on Sowa_95's "Unlock FPS" patch for 4B4E081F (xenia-canary/game-patches).
// The game caps itself with a frame limiter: the float at 0x82B31FBC is its
// maximum frame rate. sub_822219xx waits (mftb busy loop) until 1/that many
// seconds have passed since the last frame; 0 turns the wait off. Startup
// (0x824DAE70: stfs f0,8124(r9)) sets it to 30.0, and the patch NOPs that store.
// The game steps its world by the real time between frames, so a higher cap
// keeps game speed (to be confirmed in play at 60 and 120).
//
// Here the cap follows the fps option instead of being removed: it is rewritten
// whenever it differs, so a change in the F1 menu applies straight away and
// 30 (or a video holding 30) gives the game its own value back.
#include "game.h"

#if GAME_ND
#include "kernel/kernel.h"
#include "log.h"
#include "options.h"

#include "ppc_context.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace
{
    constexpr uint32_t kMaxFps = 0x82B31FBC;   // float, the game's frame limiter (30.0)
}

namespace nd::game
{
    void OnFramePresented()
    {
        int fps = nd::options::Fps();
        float want = fps > 30 ? float(fps) : 30.0f;
        // Paced to the display: its exact rate (39.96 rather than 40 at 119.88 Hz).
        if (float paced = nd::options::PacedFps(); paced > 0)
            want = paced;
        uint32_t cur = nd::Ld32(kMaxFps);
        if (cur == 0)
            return;   // not set up yet (startup writes 30.0)
        uint32_t w;
        std::memcpy(&w, &want, 4);
        if (cur == w)
            return;
        nd::St32(kMaxFps, w);
        nd::Log("Frame rate: game's frame limiter now %.3f FPS", want);
    }
}

// The limiter's wait (sub_82221988) is a loop: while less than 1 / max FPS has
// passed since the last frame, call sub_826C86E0 (Sleep(0)) and look again. On
// the console that yields to other threads; here it keeps a CPU core at 100%
// the whole time, which on a handheld takes power from the GPU. When called
// from that loop (f0 = seconds since the last frame, f31 = the frame time it
// waits for), the thread now really sleeps until about 1 ms before the end, and
// the loop's own last checks keep the pacing exact.
namespace
{
    void SleepSeconds(double s)
    {
#ifdef _WIN32
        static thread_local HANDLE timer = [] {
            HANDLE h = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                                              TIMER_ALL_ACCESS);
            return h ? h : CreateWaitableTimerW(nullptr, TRUE, nullptr);
        }();
        LARGE_INTEGER due;
        due.QuadPart = -int64_t(s * 1e7);   // relative, 100 ns units
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(timer, 100);
        else
            Sleep(DWORD(s * 1000));
#else
        std::this_thread::sleep_for(std::chrono::duration<double>(s));
#endif
    }

    // ND_LIMITER_AB=1 (test): sleeping turns off and on every 20 s and the
    // process's CPU time for each stretch is logged.
    bool LimiterSleeps()
    {
#ifdef _WIN32
        static const bool ab = std::getenv("ND_LIMITER_AB") != nullptr;
        if (ab)
        {
            static std::mutex m;
            static auto start = std::chrono::steady_clock::now();
            static int phase = -1;
            static double cpuAt = 0;
            std::lock_guard g(m);
            int now = int(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() / 20);
            if (now != phase)
            {
                FILETIME c, e, k, u;
                GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
                auto secs = [](FILETIME f) { return (double(f.dwHighDateTime) * 4294967296.0 + f.dwLowDateTime) / 1e7; };
                double cpu = secs(k) + secs(u);
                if (phase >= 0 && now == phase + 1)
                    nd::Log("Limiter A/B: %s, 20 s used %.1f CPU seconds (%.0f%% of one core)",
                            (phase & 1) ? "sleeping" : "spinning", cpu - cpuAt, (cpu - cpuAt) * 5);
                phase = now;
                cpuAt = cpu;
            }
            return (phase & 1) != 0;
        }
#endif
        return true;
    }
}

extern "C" void __imp__sub_826C86E0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_826C86E0)
{
    if (uint32_t(ctx.lr) == 0x82221A34 && LimiterSleeps())
    {
        double left = ctx.f31.f64 - ctx.f0.f64;
        if (left > 0.002 && left < 0.1)
            SleepSeconds(left - 0.0012);
    }
    __imp__sub_826C86E0(ctx, base);
}
#endif
