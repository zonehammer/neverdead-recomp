// NeverDead: true mouse aim. One mouse count always turns the camera by the same
// angle; the mouse is not turned into a right-stick value.
//
// The game's own path from the stick to the camera:
//  - sub_8262F1F8 is the player's control update (Bryce whole); sub_826339E0 is
//    the other controller's, for the head on its own. Each asks its controls for
//    21 (look up / down) and 20 (left / right) - sub_82630798 / sub_82633C30,
//    which apply the game's invert options - and hands them to sub_8262DDF8.
//  - sub_8262DDF8 (r4 controls, f1 pitch, f2 yaw) runs the stick through its
//    curve, acceleration and sensitivity, times the frame time, then the aim
//    assist (sub_82631608: slows down near enemies and pulls towards them), adds
//    the result to the view's pitch (+12) and yaw (+16, both radians), keeps the
//    pitch inside the game's limits and wraps the yaw.
//
// The mouse's angle is added to the view's pitch and yaw as sub_8262DDF8 starts,
// so the game's limits, wrap and everything worked out from the angles still
// apply, and the stick's own turn is left as it was.
//
// With the sword out and the swing button held the right stick swings the sword:
// sub_8262F1F8 then doesn't read controls 20 and 21 at all. The same goes for
// scripted cameras. So the mouse is only taken when both were read just before
// (their return addresses below); otherwise it goes straight back to being the
// right stick (EndLook), and swings work as they did.
//
// Zoomed in, the angle is scaled by the game's own field of view compared with
// its normal 48 degrees (fov.cpp, NdZoomScale), so the picture moves as far per
// count as it does unzoomed.
//
// ND_NO_NATIVE_LOOK=1 turns it off. ND_LOOK_LOG=1 writes every update to
// looklog.csv, to measure it.
#include "game.h"

#if GAME_ND
#include "input.h"
#include "kernel/kernel.h"
#include "log.h"
#include "options.h"

#include "ppc_context.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace nd::game
{
    double ZoomScale();   // fov.cpp
}

namespace
{
    constexpr uint32_t kFrameTime = 0x828DF880;       // float, seconds
    constexpr uint32_t kWorldTime = 0x828DF87C;       // the same for the game's world: 0 while paused
    constexpr uint32_t kViewPitch = 12, kViewYaw = 16, kViewOwner = 8;
    constexpr uint32_t kYaw = 20, kPitch = 21;        // the game's control numbers
    // No single update turns more than this (a stalled frame).
    constexpr double kMaxRadians = 1.5;
    constexpr double kDegToRad = 3.14159265358979 / 180.0;

    thread_local uint32_t t_readPitch = 0, t_readYaw = 0;   // the controls just asked for the look stick
    thread_local bool t_readHead = false;                   // by the head's update
    std::atomic<bool> s_mouseLast{ false };                 // the mouse, not the stick, turned the camera last

    float LoadF(uint32_t a)
    {
        uint32_t u = nd::Ld32(a);
        float f;
        std::memcpy(&f, &u, 4);
        return f;
    }

    void StoreF(uint32_t a, float f)
    {
        uint32_t u;
        std::memcpy(&u, &f, 4);
        nd::St32(a, u);
    }

    bool Off()
    {
        static bool off = [] {
            const char* v = std::getenv("ND_NO_NATIVE_LOOK");
            bool o = v && *v && *v != '0';
            if (o)
                nd::Log("Mouse: native camera look off (ND_NO_NATIVE_LOOK)");
            return o;
        }();
        return off;
    }

    bool Wanted() { return !Off() && nd::options::MouseAim() && nd::options::MouseNative(); }

    // The checks sub_82630798 / sub_8262D028 / sub_8262C420 make before they
    // answer a control: input off (scenes, loading) or that one control disabled.
    bool ControlOff(uint8_t* base, uint32_t controls, uint32_t id)
    {
        if (PPC_LOAD_U8(0x82B334EE) || nd::Ld32(0x82801600) == 9)
            return true;
        if (nd::Ld32(0x82B3482C) == 1 && !PPC_LOAD_U8(0x82B34828))
            return true;
        return id < nd::Ld32(controls + 56) && PPC_LOAD_U8(nd::Ld32(controls + 60) + id);
    }

    using GuestFn = void (*)(PPCContext&, uint8_t*);
    // A guest function on a scratch frame well below the caller's stack.
    uint32_t Call(GuestFn fn, const PPCContext& ctx, uint8_t* base, uint32_t r3)
    {
        PPCContext c = ctx;
        c.r1.u64 = (ctx.r1.u32 - 4096) & ~15u;
        c.r3.u64 = r3;
        fn(c, base);
        return c.r3.u32;
    }

    void LookLog(uint32_t view, double dx, double dy, double stickPitch, double stickYaw, bool taken)
    {
        static std::FILE* f = [] {
            const char* v = std::getenv("ND_LOOK_LOG");
            std::FILE* o = v && *v && *v != '0' ? std::fopen("looklog.csv", "w") : nullptr;
            if (o)
                std::fprintf(o, "t,dt,pitch,yaw,dx,dy,stick_pitch,stick_yaw,taken,zoom,world_dt\n");
            return o;
        }();
        if (!f)
            return;
        static const auto start = std::chrono::steady_clock::now();
        std::fprintf(f, "%.4f,%.5f,%.7f,%.7f,%.0f,%.0f,%.4f,%.4f,%d,%.4f,%.5f\n",
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), LoadF(kFrameTime),
                     view ? LoadF(view + kViewPitch) : 0.0f, view ? LoadF(view + kViewYaw) : 0.0f, dx, dy, stickPitch,
                     stickYaw, int(taken), nd::game::ZoomScale(), LoadF(kWorldTime));
        std::fflush(f);
    }
}

extern "C" void __imp__sub_82630798(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_82633C30(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_82631608(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_8262DDF8(PPCContext& ctx, uint8_t* base);
extern "C" void __imp__sub_824554C8(PPCContext& ctx, uint8_t* base);   // the view a creature owns, or 0
extern "C" void __imp__sub_82445660(PPCContext& ctx, uint8_t* base);   // the creature with this handle, or 0
extern "C" void __imp__sub_82510B50(PPCContext& ctx, uint8_t* base);   // its view is held still

// Bryce's controls: value of control r4.
PPC_FUNC(sub_82630798)
{
    uint32_t lr = uint32_t(ctx.lr);
    if (lr == 0x8262F580)
        t_readPitch = ctx.r3.u32;
    else if (lr == 0x8262F59C)
        t_readYaw = ctx.r3.u32;
    __imp__sub_82630798(ctx, base);
}

// The head's controls.
PPC_FUNC(sub_82633C30)
{
    uint32_t lr = uint32_t(ctx.lr);
    if (lr == 0x82633A34)
        t_readPitch = ctx.r3.u32;
    else if (lr == 0x82633A50)
    {
        t_readYaw = ctx.r3.u32;
        t_readHead = true;
    }
    __imp__sub_82633C30(ctx, base);
}

// Aim assist: changes this frame's turn (r4 pitch, r5 yaw). It follows and slows
// the stick; under the mouse it would pull the aim off the player's hand.
PPC_FUNC(sub_82631608)
{
    uint32_t pitch = ctx.r4.u32, yaw = ctx.r5.u32;
    uint32_t pitchWas = nd::Ld32(pitch), yawWas = nd::Ld32(yaw);
    __imp__sub_82631608(ctx, base);
    if (s_mouseLast.load(std::memory_order_relaxed) && Wanted())
    {
        nd::St32(pitch, pitchWas);
        nd::St32(yaw, yawWas);
    }
}

PPC_FUNC(sub_8262DDF8)
{
    uint32_t controls = ctx.r4.u32;
    bool reads = t_readPitch == controls && t_readYaw == controls;
    bool headReads = t_readHead;
    t_readPitch = t_readYaw = 0;
    t_readHead = false;
    uint32_t view = Call(__imp__sub_824554C8, ctx, base, nd::Ld32(nd::Ld32(controls + 84) + 84));
    if (!Wanted())
    {
        double p = ctx.f1.f64, y = ctx.f2.f64;
        __imp__sub_8262DDF8(ctx, base);
        LookLog(view, 0, 0, p, y, false);
        return;
    }
    bool pitchOff = ControlOff(base, controls, kPitch), yawOff = ControlOff(base, controls, kYaw);
    // Behind the pause screen this update keeps running with the world stopped.
    // A stop of a few frames in play only holds the mouse's movement back.
    static std::atomic<double> s_stopped{ 0 };
    double stopped = LoadF(kWorldTime) > 0 ? 0 : s_stopped.load() + LoadF(kFrameTime);
    s_stopped = stopped;
    if (stopped > 0 && stopped < 0.1)
    {
        __imp__sub_8262DDF8(ctx, base);
        return;
    }
    bool take = reads && view && stopped == 0 && !(pitchOff && yawOff);
    if (take)
    {
        uint32_t owner = Call(__imp__sub_82445660, ctx, base, nd::Ld32(view + kViewOwner));
        take = !(owner && uint8_t(Call(__imp__sub_82510B50, ctx, base, owner)));
    }
    static std::atomic<int> s_state{ -1 };
    if (int was = s_state.exchange(take); was != int(take))
    {
        static std::atomic<int> s_logged{ 0 };
        if (s_logged.fetch_add(1) < 40)
            nd::Log("Mouse: %s", take ? "turns the camera directly" : "is the right stick (the camera isn't taking it)");
    }
    double dx = 0, dy = 0;
    if (take)
    {
        static std::atomic<int> s_paths{ 0 };
        int path = headReads ? 2 : 1;
        if (!(s_paths.fetch_or(path) & path))
            nd::Log("Mouse: look path of %s", headReads ? "the head on its own" : "Bryce whole");
        // What the mouse left on the stick before the camera took it over.
        if (nd::MouseOnStick())
            ctx.f1.f64 = ctx.f2.f64 = 0;
        bool got = nd::TakeLookDelta(dx, dy);
        if (got && (dx != 0 || dy != 0))
        {
            static std::atomic<bool> s_first{ false };
            if (!s_first.exchange(true))
                nd::Log("Mouse: native camera look in use (sub_8262DDF8, view %08X, sensitivity %d)", view,
                        nd::options::MouseSensitivity());
            s_mouseLast = true;
            // Sensitivity 50 = 0.066 degrees per count, as in the other recomps.
            double perCount = 0.066 * nd::options::MouseSensitivity() / 50.0 * kDegToRad * nd::game::ZoomScale();
            double yaw = std::clamp(dx * perCount, -kMaxRadians, kMaxRadians);
            double pitch = std::clamp(-dy * perCount, -kMaxRadians, kMaxRadians);   // mouse y grows downwards
            if (nd::options::MouseInvertY())
                pitch = -pitch;
            if (!yawOff)
                StoreF(view + kViewYaw, float(LoadF(view + kViewYaw) + yaw));
            if (!pitchOff)
                StoreF(view + kViewPitch, float(LoadF(view + kViewPitch) + pitch));
        }
        else if (ctx.f1.f64 != 0 || ctx.f2.f64 != 0)
            s_mouseLast = false;
    }
    else
        nd::EndLook();
    double stickPitch = ctx.f1.f64, stickYaw = ctx.f2.f64;
    __imp__sub_8262DDF8(ctx, base);
    LookLog(view, dx, dy, stickPitch, stickYaw, take);
}
#endif
