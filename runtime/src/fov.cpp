// Field of view (fov option, horizontal degrees at 16:9; the game's own is 90).
//
// sub_82C7E590 is the game's "set camera": it copies the view (r4) and projection
// (r5) matrices into the camera/render state and derives the inverse and
// view-projection from them (found with Ctrl+F7, projscan.txt). When the FOV
// isn't the default, it gets a copy of the projection with the x and y scale
// multiplied by tan(45 deg) / tan(fov / 2), so everything derived from it (culling
// included) agrees. Scaling keeps the game's own changes (zoom while aiming)
// relative to the new FOV. Only wide perspective projections are touched: the
// square 90-degree ones are shadow and reflection cameras.
//
// Widescreen (Hor+): on a screen wider than 16:9 the frame is shown stretched, so
// the x scale is also divided by how much wider it is - the vertical view stays
// and the sides open up.
#include "game.h"
#include "gpu/renderer.h"
#include "options.h"
#include "photo.h"
#include "ppc_context.h"

#include <cmath>
#include <cstring>

namespace
{
    float LoadF(uint8_t* base, uint32_t a)
    {
        uint32_t u = PPC_LOAD_U32(a);
        float f;
        std::memcpy(&f, &u, 4);
        return f;
    }

    void StoreF(uint8_t* base, uint32_t a, float f)
    {
        uint32_t u;
        std::memcpy(&u, &f, 4);
        PPC_STORE_U32(a, u);
    }

    bool WidePerspective(uint8_t* base, uint32_t m)
    {
        static constexpr int kZero[] = { 1, 2, 3, 4, 6, 7, 12, 13, 15 };
        for (int z : kZero)
            if (LoadF(base, m + z * 4) != 0.0f)
                return false;
        float x = LoadF(base, m), y = LoadF(base, m + 20);
        float w1 = LoadF(base, m + 44), w2 = LoadF(base, m + 56);
        return x > 0.0f && y > 0.0f && y / x > 1.2f && (std::fabs(w1) == 1.0f || std::fabs(w2) == 1.0f);
    }
}

#if GAME_WET
extern "C" void __imp__sub_82C7E590(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82C7E590)
{
    bool photo = nd::photo::Active();
    double fov = photo ? nd::photo::Fov() : nd::options::Fov();
    float wide = nd::renderer::DisplayAspect() / (16.0f / 9.0f);
    uint32_t proj = ctx.r5.u32;
    if ((fov == 90 && wide < 1.001f && !photo) || !proj || !WidePerspective(base, proj))
    {
        __imp__sub_82C7E590(ctx, base);
        return;
    }
    // Photo mode: the free camera's view instead of the game's (photo.cpp).
    uint32_t viewCopy = (ctx.r1.u32 - 1536) & ~15u;
    if (photo && ctx.r4.u32 && nd::photo::OverrideView(base, ctx.r4.u32, proj, viewCopy))
        ctx.r4.u64 = viewCopy;
    // The matrices are only read by the copy at the start, so scratch copies well
    // below the stack pointer are safe.
    uint32_t copy = (ctx.r1.u32 - 1024) & ~15u;
    for (uint32_t i = 0; i < 64; i += 4)
        PPC_STORE_U32(copy + i, PPC_LOAD_U32(proj + i));
    float scale = float(1.0 / std::tan(fov * 3.14159265358979 / 360.0));
    StoreF(base, copy, LoadF(base, copy) * scale / wide);
    StoreF(base, copy + 20, LoadF(base, copy + 20) * scale);
    ctx.r5.u64 = copy;
    __imp__sub_82C7E590(ctx, base);
}
#endif

#if GAME_FR
// Fracture: the camera builders (sub_82ADD6A0, sub_82ADABD0 and others) all
// finish with sub_82C52DF0, "set a matrix from 16 floats" (f1-f13, then three
// from the caller's stack; r3 the matrix). Ctrl+F7 (projscan.txt) showed the
// game camera's 52.5-degree matrices written there. A perspective projection
// passed through it - x and y scale only on the diagonal, 1 or -1 in the w
// column, aspect between 1.2 and 2.6 (the 16:9 game camera, not square shadow /
// cube-map cameras) - gets its x and y scale multiplied by
// tan(52.5 / 2) / tan(fov / 2), so the game's own zoom (aiming) stays relative.
// Widescreen (Hor+): with the option on and a window wider than 16:9, the x
// scale is also divided by how much wider it is, so the vertical view stays and
// the sides open up. Seeing the game camera marks the frame as gameplay
// (menus and movies stay 16:9; renderer DisplayAspect).
#include "log.h"
#include <atomic>
extern "C" void __imp__sub_82C52DF0(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_82C52DF0)
{
    int fov = nd::options::CameraFov();
    double x = ctx.f1.f64, y = ctx.f6.f64;
    if (x > 0 && y > 0 && y / x > 1.2 && y / x < 2.6 && ctx.f2.f64 == 0 && ctx.f3.f64 == 0 &&
        ctx.f4.f64 == 0 && ctx.f5.f64 == 0 && ctx.f7.f64 == 0 && ctx.f8.f64 == 0 && std::fabs(ctx.f12.f64) == 1.0 &&
        ctx.f13.f64 == 0)
    {
        nd::renderer::NoteGameplayView();
        double wide = nd::renderer::DisplayAspect() / (16.0 / 9.0);
        if (fov == 52 && wide < 1.001)
        {
            __imp__sub_82C52DF0(ctx, base);
            return;
        }
        constexpr double kDegToHalfRad = 3.14159265358979 / 360.0;
        double scale = std::tan(52.5 * kDegToHalfRad) / std::tan(fov * kDegToHalfRad);
        // Diagnostics (sprint warp): each new projection seen, up to 40.
        static std::atomic<int> s_logged{ 0 };
        static std::atomic<uint64_t> s_lastX{ 0 };
        uint64_t xbits;
        std::memcpy(&xbits, &x, 8);
        if (s_lastX.exchange(xbits) != xbits && s_logged.fetch_add(1) < 40)
            nd::Log("FOV: camera projection %.4f x %.4f (horizontal %.1f degrees) scaled for %d degrees, %.2fx wider, from lr 0x%08X", x, y,
                    2 * std::atan(1 / x) * 180 / 3.14159265358979, fov, wide, uint32_t(ctx.lr));
        ctx.f1.f64 = x * scale / wide;
        ctx.f6.f64 = y * scale;
    }
    __imp__sub_82C52DF0(ctx, base);
}
#endif

#if GAME_ND
// NeverDead: sub_826E6D70 builds a perspective projection from a vertical FOV
// (f1, radians), aspect (f2), near (f3) and far (f4) into r3 (Ctrl+F7,
// projscan.txt: the 16:9 game camera, vertical 48 / horizontal 76.7 degrees, is
// written by it). camera_fov is the horizontal FOV at 16:9; the game's own is 77.
// The vertical FOV is scaled by tan ratio so the game's own changes (aiming) stay
// relative. Only 16:9-ish projections (aspect 1.2-2.6) are touched, not square
// shadow / cube-map ones. Widescreen (Hor+): a window wider than 16:9 widens the
// aspect so the sides open up.
#include "log.h"
#include <atomic>
// The game camera's FOV setters, sub_821E6938 (f1 vertical FOV) and
// sub_821E6840 (f1 horizontal FOV); gameplay calls sub_821E6938 every frame, store the FOV in the camera
// (*0x8287CC38, vertical at +268, aspect at +244) and work out the values the
// game culls, picks detail and streams textures with (+248 to +280). Widening
// only the projection left those at 77 degrees, so the sides of a wider view
// popped in. Widening the setters' inputs keeps all of it in step; the
// projection built from the widened camera is then left alone.
namespace
{
    constexpr uint32_t kCameraPtr = 0x8287CC38;
    float s_widenedVfov = -1;   // camera +268 after our last widened set
    constexpr double kNormalVfov = 0.8378;            // 48 degrees, radians
    std::atomic<double> s_gameVfov{ kNormalVfov };

    // f1 is the full FOV in radians (the setter stores half of it); f2 is a
    // fraction the setter multiplies by the screen aspect (*0x8287CC44).
    bool WidenSetter(PPCContext& ctx, uint8_t* base)
    {
        int fov = nd::options::CameraFov();
        double wide = nd::renderer::DisplayAspect() / (16.0 / 9.0);
        if (fov == 77 && wide <= 1.001)
            return false;
        double rad = ctx.f1.f64;
        if (!(rad > 0 && rad < 3.0))
            return false;
        constexpr double kDegToHalfRad = 3.14159265358979 / 360.0;
        double scale = std::tan(fov * kDegToHalfRad) / std::tan(76.72 * kDegToHalfRad);
        ctx.f1.f64 = 2 * std::atan(std::tan(rad / 2) * scale);
        if (wide > 1.001)
            ctx.f2.f64 *= wide;
        return true;
    }

    void NoteSet(uint8_t* base, bool widened)
    {
        uint32_t cam = PPC_LOAD_U32(kCameraPtr);
        s_widenedVfov = widened && cam ? LoadF(base, cam + 268) : -1;
    }
}

namespace nd::game
{
    // How much smaller the view is while zoomed in: 1 normally, never above 1.
    double ZoomScale()
    {
        double s = std::tan(s_gameVfov.load(std::memory_order_relaxed) / 2) / std::tan(kNormalVfov / 2);
        return s < 0.05 ? 0.05 : s > 0.999 ? 1.0 : s;
    }
}

extern "C" void __imp__sub_821E6938(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_821E6938)
{
    // The gameplay camera's own field of view, before ours widens it (nd_mouselook.cpp).
    if (uint32_t(ctx.lr) == 0x825E8DB8 && ctx.f1.f64 > 0.01 && ctx.f1.f64 < 3.0)
        s_gameVfov.store(ctx.f1.f64, std::memory_order_relaxed);
    bool widened = WidenSetter(ctx, base);
    __imp__sub_821E6938(ctx, base);
    NoteSet(base, widened);
}

extern "C" void __imp__sub_821E6840(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_821E6840)
{
    // sub_82386C40 (pause screen and other short camera changes) reads the
    // camera's horizontal FOV back (+252), already widened, and later puts it
    // back through this setter: widening it again made the FOV grow with every
    // pause until the picture broke up. That value goes in as it is.
    if (uint32_t(ctx.lr) == 0x82386F38)
    {
        bool wideNow = nd::options::CameraFov() != 77 || nd::renderer::DisplayAspect() / (16.0 / 9.0) > 1.001;
        __imp__sub_821E6840(ctx, base);
        NoteSet(base, wideNow);
        return;
    }
    bool widened = WidenSetter(ctx, base);
    __imp__sub_821E6840(ctx, base);
    NoteSet(base, widened);
}

extern "C" void __imp__sub_826E6D70(PPCContext& ctx, uint8_t* base);
PPC_FUNC(sub_826E6D70)
{
    double aspect = ctx.f2.f64;
    // The game camera (called from sub_823D7200 with the camera in r11) already
    // widened by its setter: build it as it is.
    if (uint32_t(ctx.lr) == 0x823D7450 && ctx.r11.u32 && s_widenedVfov >= 0 &&
        LoadF(base, ctx.r11.u32 + 268) == s_widenedVfov)
    {
        nd::renderer::NoteGameplayView();
        __imp__sub_826E6D70(ctx, base);
        return;
    }
    if (aspect > 1.2 && aspect < 2.6 && ctx.f1.f64 > 0 && ctx.f1.f64 < 3.0)
    {
        nd::renderer::NoteGameplayView();
        int fov = nd::options::CameraFov();
        double wide = nd::renderer::DisplayAspect() / (16.0 / 9.0);
        static std::atomic<int> s_logged{ 0 };
        if (s_logged.fetch_add(1) < 20)
            nd::Log("FOV: projection vfov %.2f aspect %.4f near %.3f far %.1f -> camera_fov %d, %.2fx wider, lr 0x%08X",
                    ctx.f1.f64 * 180 / 3.14159265358979, aspect, ctx.f3.f64, ctx.f4.f64, fov, wide, uint32_t(ctx.lr));
        if (fov != 77 || wide > 1.001)
        {
            constexpr double kDegToHalfRad = 3.14159265358979 / 360.0;
            double scale = std::tan(fov * kDegToHalfRad) / std::tan(76.72 * kDegToHalfRad);
            ctx.f1.f64 = 2 * std::atan(std::tan(ctx.f1.f64 / 2) * scale);
            if (wide > 1.001)
                ctx.f2.f64 = aspect * wide;
        }
    }
    __imp__sub_826E6D70(ctx, base);
}
#endif
