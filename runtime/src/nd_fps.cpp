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

#include <cstring>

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
        uint32_t cur = nd::Ld32(kMaxFps);
        if (cur == 0)
            return;   // not set up yet (startup writes 30.0)
        uint32_t w;
        std::memcpy(&w, &want, 4);
        if (cur == w)
            return;
        nd::St32(kMaxFps, w);
        nd::Log("Frame rate: game's frame limiter now %d FPS", int(want));
    }
}
#endif
