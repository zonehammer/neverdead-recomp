// XAM: users, input, notifications, loader, title/module info, console settings.
#include <cstdlib>
#include <cstdio>
#include <string>
#include <chrono>
#include <thread>
#include <vector>
#include <mutex>
#include "kernel.h"
#include "game.h"
#include "module.h"
#include "objects.h"
#include "input.h"
#include "os.h"

#include "options.h"
#include <algorithm>

using namespace nd;

// ---------------------------------------------------------------------------
// Console / title info
// ---------------------------------------------------------------------------
GUEST_IMPORT(XGetLanguage) { Ret(ctx, uint32_t(options::Language())); }   // neverdead.ini language
GUEST_IMPORT(XGetGameRegion) { Ret(ctx, 0xFFFF); } // region free

GUEST_IMPORT(XamGetExecutionId)
{
    St32(Arg(ctx, 0), g_module.executionId);
    Ret(ctx, STATUS_SUCCESS);
}

// ExGetXConfigSetting(category, setting, buffer*, buffer_size, required_size*)
GUEST_IMPORT(ExGetXConfigSetting)
{
    uint16_t category = uint16_t(Arg(ctx, 0)), setting = uint16_t(Arg(ctx, 1));
    uint32_t buffer = Arg(ctx, 2), bufferSize = Arg(ctx, 3), required = Arg(ctx, 4);
    uint8_t value[16] = {};
    uint32_t size = 4;
    auto be32 = [&](uint32_t v) { value[0] = uint8_t(v >> 24); value[1] = uint8_t(v >> 16); value[2] = uint8_t(v >> 8); value[3] = uint8_t(v); };

    if (category == 0x0002 && setting == 0x0002)       be32(0x00001000);  // SECURED: AV region (NTSC-M)
    else if (category == 0x0003 && setting == 0x0009)  be32(uint32_t(options::Language()));   // USER: language
    else if (category == 0x0003 && setting == 0x000A)  be32(0x00040000);  // USER: video flags (widescreen)
    else if (category == 0x0003 && setting == 0x000B)  be32(0x00010001);  // USER: audio flags
    else if (category == 0x0003 && setting == 0x000C)  be32(0x00000040);  // USER: retail flags
    else if (category == 0x0003 && setting == 0x000E) { value[0] = 103; size = 1; } // USER: country (US)
    else
        Log("ExGetXConfigSetting(%04X, %04X): unknown setting, returning zeros", category, setting);

    if (buffer)
    {
        if (bufferSize < size)
            return Ret(ctx, STATUS_BUFFER_TOO_SMALL);
        Zero(buffer, bufferSize);
        std::memcpy(HostPtr(buffer), value, size);
    }
    if (required)
        St16(required, uint16_t(size));
    Ret(ctx, STATUS_SUCCESS);
}

// ---------------------------------------------------------------------------
// Modules
// ---------------------------------------------------------------------------

// A handle for xam.xex: XexGetProcedureAddress gives our implementations of
// the exports titles look up (content "internal" functions).
constexpr uint32_t kXamModuleHandle = 0x8000DA00;
PPC_EXTERN_FUNC(XamContentCreateInternal);
PPC_EXTERN_FUNC(XamContentDeleteInternal);
PPC_EXTERN_FUNC(XamContentAggregateCreateEnumerator);

// XexGetModuleHandle(const char* name, HANDLE* out)
GUEST_IMPORT(XexGetModuleHandle)
{
    std::string name = ReadCString(Arg(ctx, 0));
    uint32_t h = 0;
    if (name.empty() || name == "default.xex")
        h = g_module.ldrEntry;
    else if (name == "xam.xex")
        h = kXamModuleHandle;
    else
        Log("XexGetModuleHandle(\"%s\"): not available", name.c_str());
    if (Arg(ctx, 1))
        St32(Arg(ctx, 1), h);
    Ret(ctx, h ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL);
}

// XexGetProcedureAddress(module, ordinal, void** out)
GUEST_IMPORT(XexGetProcedureAddress)
{
    if (Arg(ctx, 0) == kXamModuleHandle)
    {
        // Our own implementations of xam.xex exports, each given a guest
        // address the title can call: words in the data block at the end of
        // .text, which is never executed (the function table is separate).
        struct Export { uint32_t ordinal; PPCFunc* func; const char* name; };
        static const Export kExports[] = {
            { 0x270, XamContentDeleteInternal, "XamContentDeleteInternal" },
            { 0x271, XamContentCreateInternal, "XamContentCreateInternal" },
            { 0x279, XamContentAggregateCreateEnumerator, "XamContentAggregateCreateEnumerator" },
        };
        for (size_t i = 0; i < std::size(kExports); i++)
        {
            if (kExports[i].ordinal != Arg(ctx, 1))
                continue;
            uint32_t address = uint32_t(PPC_CODE_BASE + PPC_CODE_SIZE) - 0x10 - uint32_t(i) * 4;
            PPC_LOOKUP_FUNC(base, address) = kExports[i].func;
            static int logged = 0;
            if (logged++ < 10)
                Log("XexGetProcedureAddress(xam.xex, 0x%X): %s at 0x%08X", Arg(ctx, 1), kExports[i].name, address);
            if (Arg(ctx, 2))
                St32(Arg(ctx, 2), address);
            return Ret(ctx, STATUS_SUCCESS);
        }
    }
    Log("XexGetProcedureAddress(module 0x%08X, ordinal/name 0x%08X): not supported", Arg(ctx, 0), Arg(ctx, 1));
    if (Arg(ctx, 2))
        St32(Arg(ctx, 2), 0);
    Ret(ctx, STATUS_PROCEDURE_NOT_FOUND);
}

// XexCheckExecutablePrivilege(privilege) -> BOOL (privileges 0-31 are the system flags)
GUEST_IMPORT(XexCheckExecutablePrivilege)
{
    uint32_t p = Arg(ctx, 0);
    Ret(ctx, p < 32 ? (g_module.systemFlags >> p) & 1 : 0);
}

// ---------------------------------------------------------------------------
// Loader
// ---------------------------------------------------------------------------
GUEST_IMPORT(XamLoaderGetLaunchDataSize)
{
    if (Arg(ctx, 0))
        St32(Arg(ctx, 0), 0);
    Ret(ctx, ERROR_NOT_FOUND);
}

GUEST_IMPORT(XamLoaderGetLaunchData) { Ret(ctx, ERROR_NOT_FOUND); }
GUEST_IMPORT(XamLoaderSetLaunchData) { Ret(ctx, ERROR_SUCCESS); }

GUEST_IMPORT(XamLoaderTerminateTitle)
{
    Log("XamLoaderTerminateTitle: title exited");
    os::ExitProcess(0);
}

GUEST_IMPORT(XamLoaderLaunchTitle)
{
    Log("XamLoaderLaunchTitle(\"%s\", flags 0x%X): launching other titles is not supported; exiting",
        ReadCString(Arg(ctx, 0)).c_str(), Arg(ctx, 1));
    os::ExitProcess(0);
}

// ---------------------------------------------------------------------------
// Users: one local profile signed in on controller 0
// ---------------------------------------------------------------------------
constexpr uint64_t kXuid = 0xB13EBABEBABEBABEull;

GUEST_IMPORT(XamUserGetSigninState)
{
    // ND_SIGNIN_LIVE=1 (diagnostics): signed in to Xbox Live (2) instead of locally (1).
    static const uint32_t s_state = std::getenv("ND_SIGNIN_LIVE") ? 2 : 1;
    Ret(ctx, Arg(ctx, 0) == 0 ? s_state : 0);
}

// XamUserGetXUID(user, type_mask, u64* xuid)
GUEST_IMPORT(XamUserGetXUID)
{
    if (Arg(ctx, 0) != 0)
        return Ret(ctx, ERROR_NO_SUCH_USER);
    St64(Arg(ctx, 2), kXuid);
    Ret(ctx, ERROR_SUCCESS);
}

// XamUserGetSigninInfo(user, flags, X_USER_SIGNIN_INFO*): xuid, state, name[16]
GUEST_IMPORT(XamUserGetSigninInfo)
{
    uint32_t info = Arg(ctx, 2);
    if (!info)
        return Ret(ctx, 0x80070057); // E_INVALIDARG
    Zero(info, 0x28);
    if (Arg(ctx, 0) != 0)
        return Ret(ctx, 0x80070525); // X_E_NO_SUCH_USER
    St64(info, kXuid);
    St32(info + 0xC, 1); // signed in locally
    WriteCString(info + 0x18, "Player");
    Ret(ctx, 0);
}

// XamUserGetName(user, char* buffer, buffer_len)
GUEST_IMPORT(XamUserGetName)
{
    if (Arg(ctx, 0) != 0)
        return Ret(ctx, ERROR_NO_SUCH_USER);
    std::string name = "Player";
    uint32_t len = Arg(ctx, 2);
    if (len)
    {
        name.resize(std::min<size_t>(name.size(), len - 1));
        WriteCString(Arg(ctx, 1), name);
    }
    Ret(ctx, ERROR_SUCCESS);
}

// ---------------------------------------------------------------------------
// Input. X_INPUT_STATE { be32 packet; X_INPUT_GAMEPAD { be16 buttons; u8 lt, rt;
// be16 lx, ly, rx, ry; } } - the same as XINPUT_STATE but big-endian.
// ---------------------------------------------------------------------------
// XamInputGetCapabilities(user, flags, X_INPUT_CAPABILITIES*)
GUEST_IMPORT(XamInputGetCapabilities)
{
    uint32_t user = Arg(ctx, 0) == 0xFF ? 0 : Arg(ctx, 0), caps = Arg(ctx, 2);
    if (!HostPadConnected(user))
        return Ret(ctx, ERROR_DEVICE_NOT_CONNECTED);
    Zero(caps, 0x14);
    St8(caps + 0, 1);           // type: gamepad
    St8(caps + 1, 1);           // subtype: gamepad
    St16(caps + 4, 0xFFFF);     // buttons supported
    St8(caps + 6, 0xFF);
    St8(caps + 7, 0xFF);
    for (int i = 0; i < 4; i++)
        St16(caps + 8 + i * 2, 0xFFC0);
    St16(caps + 0x10, 0xFFFF);  // vibration motors
    St16(caps + 0x12, 0xFFFF);
    Ret(ctx, ERROR_SUCCESS);
}

// The buttons the game last read from controller 0 (kernel/gpu.cpp: pause
// menu quit). Keyboard keys are already mapped in.
namespace nd { std::atomic<uint16_t> g_guestPadButtons{ 0 }; }


// XamInputGetState(user, flags, X_INPUT_STATE*)
GUEST_IMPORT(XamInputGetState)
{
    uint32_t user = Arg(ctx, 0) == 0xFF ? 0 : Arg(ctx, 0), state = Arg(ctx, 2);
    {
        // Diagnostics for mouse aim: who reads the controller, into which buffer.
        static std::mutex lock;
        static std::vector<uint32_t> seen;
        // Calls per caller (lr) and host thread, logged every 10 s.
        struct Caller { uint32_t lr, tid; uint64_t n; };
        static std::vector<Caller> callers;
        static auto since = std::chrono::steady_clock::now();
        std::lock_guard g(lock);
        uint32_t lr = uint32_t(ctx.lr);
        if (seen.size() < 8 && std::find(seen.begin(), seen.end(), lr) == seen.end())
        {
            seen.push_back(lr);
            Log("Input: XamInputGetState(user %u) called from %08X into %08X", user, lr, state);
        }
        uint32_t tid = os::CurrentHostThreadId();
        auto c = std::find_if(callers.begin(), callers.end(),
                              [&](const Caller& x) { return x.lr == lr && x.tid == tid; });
        if (c != callers.end())
            c->n++;
        else if (callers.size() < 16)
            callers.push_back({ lr, tid, 1 });
        auto now = std::chrono::steady_clock::now();
        double secs = std::chrono::duration<double>(now - since).count();
        if (secs >= 10.0)
        {
            std::sort(callers.begin(), callers.end(), [](const Caller& a, const Caller& b) { return a.n > b.n; });
            std::string line;
            char b[96];
            for (size_t i = 0; i < callers.size() && i < 4; i++)
            {
                std::snprintf(b, sizeof(b), "%s%08X on host thread %u: %.0f/s", i ? ", " : "", callers[i].lr,
                              callers[i].tid, double(callers[i].n) / secs);
                line += b;
            }
            Log("Input: XamInputGetState callers: %s", line.c_str());
            callers.clear();
            since = now;
        }
    }
    HostPadState s;
    if (!HostPadGetState(user, s))
        return Ret(ctx, ERROR_DEVICE_NOT_CONNECTED);
    if (user == 0)
        g_guestPadButtons = s.buttons;
    St32(state + 0, s.packet);
    St16(state + 4, s.buttons);
    St8(state + 6, s.leftTrigger);
    St8(state + 7, s.rightTrigger);
    St16(state + 8, uint16_t(s.lx));
    St16(state + 10, uint16_t(s.ly));
    St16(state + 12, uint16_t(s.rx));
    St16(state + 14, uint16_t(s.ry));
    Ret(ctx, ERROR_SUCCESS);
}

// XamInputSetState(user, flags, X_INPUT_VIBRATION* { be16 left; be16 right; })
GUEST_IMPORT(XamInputSetState)
{
    uint32_t user = Arg(ctx, 0) == 0xFF ? 0 : Arg(ctx, 0);
    if (!HostPadSetVibration(user, Ld16(Arg(ctx, 2)), Ld16(Arg(ctx, 2) + 2)))
        return Ret(ctx, ERROR_DEVICE_NOT_CONNECTED);
    Ret(ctx, ERROR_SUCCESS);
}

GUEST_IMPORT(XamInputGetKeystrokeEx) { Ret(ctx, ERROR_EMPTY); }

// ---------------------------------------------------------------------------
// Notifications
// ---------------------------------------------------------------------------

static std::vector<std::weak_ptr<KNotifyListener>> s_listeners; // dispatcher lock

void nd::BroadcastNotification(uint32_t id, uint32_t param)
{
    uint64_t bit = 1ull << ((id >> 25) & 0x3F);
    // ND_NO_UI_NOTIFY=1 (diagnostics): never tell the game a system screen opened or closed.
    static const bool s_noUi = std::getenv("ND_NO_UI_NOTIFY") != nullptr;
    if (s_noUi && id == 0x09)
        return;
    {
        std::lock_guard lock(DispatchLock());
        for (auto& w : s_listeners)
            if (auto l = w.lock(); l && (l->mask & bit))
                l->queue.push_back({ id, param });
    }
    DispatchNotify();
}

// XamNotifyCreateListener(u64 mask, max_version) -> handle
GUEST_IMPORT(XamNotifyCreateListener)
{
    auto l = std::make_shared<KNotifyListener>(ctx.r3.u64);
    uint32_t h = CreateHandle(l);
    {
        std::lock_guard lock(DispatchLock());
        s_listeners.push_back(l);
#if GAME_FR
        // The console's startup notifications, for the first listener that takes
        // system ones (as Xenia does): system UI on and off, sign-in changed and
        // input devices changed, each twice. Fracture's front end waits for the
        // sign-in one before it leaves its first screen.
        static bool s_startupSent = false;
        // ND_NO_STARTUP_NOTIFY=1 leaves them out (diagnostics).
        if (!s_startupSent && (l->mask & 1) && !std::getenv("ND_NO_STARTUP_NOTIFY"))
        {
            s_startupSent = true;
            for (auto [id, param] : { std::pair{ 0x09u, 1u }, { 0x09u, 0u }, { 0x0Au, 1u }, { 0x0Au, 1u },
                                      { 0x12u, 0u }, { 0x12u, 0u }, { 0x13u, 0u }, { 0x13u, 0u } })
                if (!(id == 0x09 && std::getenv("ND_NO_UI_NOTIFY")))
                    l->queue.push_back({ id, param });
        }
#endif
    }
    // ND_NOTIFY_AT="<seconds>:<id hex>:<param>,..." (diagnostics): broadcast
    // notifications at set times after the first listener appears.
    static bool s_scheduled = false;
    if (!s_scheduled)
    {
        s_scheduled = true;
        if (const char* spec = std::getenv("ND_NOTIFY_AT"))
        {
            std::string all(spec);
            std::thread([all] {
                double done = 0;
                for (size_t p = 0; p < all.size();)
                {
                    size_t e = all.find(',', p);
                    if (e == std::string::npos) e = all.size();
                    double at = 0; unsigned id = 0, param = 0;
                    std::sscanf(all.substr(p, e - p).c_str(), "%lf:%x:%u", &at, &id, &param);
                    if (at > done)
                        std::this_thread::sleep_for(std::chrono::milliseconds(int64_t((at - done) * 1000)));
                    done = std::max(done, at);
                    Log("Notify (ND_NOTIFY_AT): id 0x%X param %u", id, param);
                    BroadcastNotification(id, param);
                    p = e + 1;
                }
            }).detach();
        }
    }
    Log("XamNotifyCreateListener(mask 0x%llX) -> 0x%X", (unsigned long long)ctx.r3.u64, h);
    Ret(ctx, h);
}

// XNotifyGetNext(handle, match_id, u32* id, u32* param) -> BOOL
GUEST_IMPORT(XNotifyGetNext)
{
    auto l = LookupHandleAs<KNotifyListener>(Arg(ctx, 0), ObjType::NotifyListener);
    if (!l)
        return Ret(ctx, 0);
    std::lock_guard lock(DispatchLock());
    uint32_t match = Arg(ctx, 1);
    for (auto it = l->queue.begin(); it != l->queue.end(); ++it)
    {
        if (match && it->id != match)
            continue;
        if (Arg(ctx, 2)) St32(Arg(ctx, 2), it->id);
        if (Arg(ctx, 3)) St32(Arg(ctx, 3), it->param);
        l->queue.erase(it);
        return Ret(ctx, 1);
    }
    Ret(ctx, 0);
}

GUEST_IMPORT(XNotifyPositionUI) {}

// XexGetModuleSection(module, const char* name, void** data, u32* size)
// Looks up an XEX resource (RESOURCE_INFO header: be32 size, then 16-byte entries
// { char name[8]; be32 address; be32 size; }).
GUEST_IMPORT(XexGetModuleSection)
{
    std::string want = ReadCString(Arg(ctx, 1), 8);
    uint32_t info = XexHeaderField(g_module.guestHeader, 0x000002FF);
    if (info)
    {
        uint32_t count = (Ld32(info) - 4) / 16;
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t e = info + 4 + i * 16;
            std::string name = ReadCString(e, 8);
            if (name == want)
            {
                if (Arg(ctx, 2)) St32(Arg(ctx, 2), Ld32(e + 8));
                if (Arg(ctx, 3)) St32(Arg(ctx, 3), Ld32(e + 12));
                Log("XexGetModuleSection(\"%s\") -> 0x%08X, 0x%X bytes", name.c_str(), Ld32(e + 8), Ld32(e + 12));
                return Ret(ctx, STATUS_SUCCESS);
            }
        }
    }
    Log("XexGetModuleSection(\"%s\"): no such resource", want.c_str());
    Ret(ctx, 0xC0000225); // STATUS_NOT_FOUND
}
