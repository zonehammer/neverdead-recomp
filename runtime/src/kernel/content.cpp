// XAM content (save games), the storage-device selector, enumerators, profile
// settings and other "system UI" calls that complete through an XOVERLAPPED.
//
// There is one storage device, the hard disk (id 1). Content lives in
//   <hdd>/content/<title id>/<content type>/<file name>/
// with the display name kept beside it in <file name>.name (UTF-16LE).
#include <cstdlib>
#include "kernel.h"
#include "game.h"
#include "fs.h"
#include "log.h"
#include "module.h"
#include "objects.h"
#include "../achievements.h"

#include <chrono>
#include <vector>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

using namespace nd;
namespace fs = std::filesystem;

namespace
{
    constexpr uint32_t kHddDeviceId = 1;
    constexpr uint32_t kContentDataSize = 0x134;    // XCONTENT_DATA
    constexpr uint32_t XN_SYS_UI = 0x00000009;
    constexpr uint32_t XN_SYS_SIGNINCHANGED = 0x0000000A;
    constexpr uint32_t ERROR_FILE_NOT_FOUND = 2;
    constexpr uint32_t ERROR_PATH_NOT_FOUND = 3;
    constexpr uint32_t ERROR_ALREADY_EXISTS = 183;
    constexpr uint32_t ERROR_INVALID_HANDLE = 6;

    // ---- XOVERLAPPED { be32 InternalLow (result), InternalHigh (length), InternalContext,
    //      hEvent, pCompletionRoutine, dwCompletionContext, dwExtendedError } ----
    void CompleteOverlapped(uint32_t ov, uint32_t result, uint32_t extendedError, uint32_t length)
    {
        St32(ov + 0x18, extendedError);
        St32(ov + 4, length);
        St32(ov + 0, result);
        if (uint32_t ev = Ld32(ov + 0xC))
            SignalEventHandle(ev);
        if (Ld32(ov + 0x10))
            Log("XOVERLAPPED 0x%08X has a completion routine 0x%08X: not supported", ov, Ld32(ov + 0x10));
    }

    // Finishes a call that may be overlapped: completes the XOVERLAPPED and returns
    // ERROR_IO_PENDING, or returns the result directly.
    uint32_t Finish(uint32_t ov, uint32_t result, uint32_t length = 0)
    {
        if (!ov)
            return result;
        CompleteOverlapped(ov, result, result, result ? 0xFFFFFFFF : length);
        return ERROR_IO_PENDING;
    }

    // A system dialog: XN_SYS_UI on, the answer a moment later, then XN_SYS_UI off,
    // as the dashboard does (titles often pause their own UI in between).
    // notify = false: no XN_SYS_UI at all, as for a dialog the console never shows.
    uint32_t RunDialog(const char* name, uint32_t ov, std::function<uint32_t()> answer, bool notify = true)
    {
        Log("%s: answered automatically (no system UI)", name);
        if (notify)
            BroadcastNotification(XN_SYS_UI, 1);
        if (!ov)
        {
            uint32_t r = answer();
            if (notify)
                BroadcastNotification(XN_SYS_UI, 0);
            return r;
        }
        St32(ov + 0, ERROR_IO_PENDING);
        std::thread([ov, answer, notify] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            uint32_t r = answer();
            CompleteOverlapped(ov, r, r, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (notify)
                BroadcastNotification(XN_SYS_UI, 0);
        }).detach();
        return ERROR_IO_PENDING;
    }

    // ---- Content ----
    struct ContentData
    {
        uint32_t deviceId = 0, type = 0;
        std::u16string displayName;
        std::string fileName;
    };

    ContentData ReadContentData(uint32_t p)
    {
        ContentData d;
        d.deviceId = Ld32(p);
        d.type = Ld32(p + 4);
        d.displayName = ReadWideCString(p + 8, 128);
        d.fileName = ReadCString(p + 8 + 256, 42);
        return d;
    }

    void WriteContentData(uint32_t p, const ContentData& d)
    {
        Zero(p, kContentDataSize);
        St32(p, d.deviceId);
        St32(p + 4, d.type);
        std::u16string name = d.displayName.substr(0, 127);
        WriteWideCString(p + 8, name);
        WriteCString(p + 8 + 256, d.fileName.substr(0, 41));
    }

    fs::path TypeDir(uint32_t type)
    {
        char t[16], tid[16];
        std::snprintf(t, sizeof(t), "%08X", type);
        std::snprintf(tid, sizeof(tid), "%08X", g_module.titleId);
        return HddRoot() / "content" / tid / t;
    }

    bool SafeFileName(const std::string& n)
    {
        return !n.empty() && n != "." && n != ".." && n.find_first_of("/\\:") == std::string::npos;
    }

    void SaveDisplayName(const ContentData& d)
    {
        std::ofstream f(TypeDir(d.type) / (d.fileName + ".name"), std::ios::binary);
        for (char16_t c : d.displayName)
        {
            f.put(char(c & 0xFF));
            f.put(char(c >> 8));
        }
    }

    std::u16string LoadDisplayName(const fs::path& p)
    {
        std::ifstream f(p, std::ios::binary);
        std::u16string s;
        int lo, hi;
        while ((lo = f.get()) != EOF && (hi = f.get()) != EOF)
            s.push_back(char16_t(lo | (hi << 8)));
        return s;
    }

    std::mutex s_contentLock;
    std::map<std::string, fs::path> s_openRoots; // lower-case root -> folder

    std::string RootKey(std::string r)
    {
        for (auto& c : r) c = char(tolower((unsigned char)c));
        if (!r.empty() && r.back() == ':') r.pop_back();
        return r;
    }

    uint32_t CreateEnumeratorHandle(std::shared_ptr<KEnumerator> e, uint32_t bufferSizePtr, uint32_t handlePtr)
    {
        if (bufferSizePtr)
            St32(bufferSizePtr, e->itemSize * e->itemsPerCall);
        St32(handlePtr, CreateHandle(e));
        return ERROR_SUCCESS;
    }
}

// XamShowDeviceSelectorUI(user, content_type, content_flags, u64 total_requested, device_id*, overlapped)
GUEST_IMPORT(XamShowDeviceSelectorUI)
{
    uint32_t deviceIdPtr = Arg(ctx, 4);
    // With one storage device the console picks it without showing anything, so
    // there's no XN_SYS_UI. Fracture pauses on XN_SYS_UI (its pause manager,
    // 82757C58) and imposes that pause as soon as play starts: the pause menu over
    // the first level that wouldn't close. ND_DEVICE_UI_NOTIFY=1 sends it again.
#if GAME_FR
    bool notify = std::getenv("ND_DEVICE_UI_NOTIFY") != nullptr;
#else
    bool notify = true;
#endif
    Ret(ctx, RunDialog("XamShowDeviceSelectorUI", Arg(ctx, 5), [deviceIdPtr] {
        if (deviceIdPtr)
            St32(deviceIdPtr, kHddDeviceId);
        return ERROR_SUCCESS;
    }, notify));
}

// XamContentGetDeviceState(device_id, overlapped)
GUEST_IMPORT(XamContentGetDeviceState)
{
    uint32_t ov = Arg(ctx, 1);
    if (Arg(ctx, 0) != kHddDeviceId)
    {
        if (!ov)
            return Ret(ctx, ERROR_DEVICE_NOT_CONNECTED);
        CompleteOverlapped(ov, ERROR_FUNCTION_FAILED, ERROR_DEVICE_NOT_CONNECTED, 0);
        return Ret(ctx, ERROR_IO_PENDING);
    }
    Ret(ctx, Finish(ov, ERROR_SUCCESS));
}

// XamContentGetLicenseMask(mask*, overlapped): the title's licences (bits)
// for its downloadable content; none, as Xenia reports.
GUEST_IMPORT(XamContentGetLicenseMask)
{
    if (Arg(ctx, 0))
        St32(Arg(ctx, 0), 0);
    Ret(ctx, Finish(Arg(ctx, 1), ERROR_SUCCESS));
}

// XamContentCreateEx(user, root_name, XCONTENT_DATA*, flags, disposition*, license_mask*,
//                    cache_size, u64 content_size, overlapped)
GUEST_IMPORT(XamContentCreateEx)
{
    std::string root = ReadCString(Arg(ctx, 1), 64);
    ContentData d = ReadContentData(Arg(ctx, 2));
    uint32_t flags = Arg(ctx, 3), dispPtr = Arg(ctx, 4), licPtr = Arg(ctx, 5), ov = Arg(ctx, 8);

    uint32_t result = ERROR_SUCCESS, disposition = 0;
    if (!SafeFileName(d.fileName) || root.empty())
        result = ERROR_INVALID_PARAMETER;
    else
    {
        fs::path dir = TypeDir(d.type) / d.fileName;
        std::error_code ec;
        bool exists = fs::is_directory(dir, ec);
        switch (flags & 0xF)
        {
        case 1: if (exists) result = ERROR_ALREADY_EXISTS; else disposition = 1; break;  // CREATE_NEW
        case 2: if (exists) fs::remove_all(dir, ec); disposition = 1; break;             // CREATE_ALWAYS
        case 3: if (!exists) result = ERROR_PATH_NOT_FOUND; else disposition = 2; break; // OPEN_EXISTING
        case 4: disposition = exists ? 2 : 1; break;                                     // OPEN_ALWAYS
        case 5:                                                                           // TRUNCATE_EXISTING
            if (!exists) result = ERROR_PATH_NOT_FOUND;
            else { fs::remove_all(dir, ec); disposition = 1; }
            break;
        default: result = ERROR_INVALID_PARAMETER; break;
        }
        if (disposition == 1)
        {
            fs::create_directories(dir, ec);
            SaveDisplayName(d);
        }
        if (disposition)
        {
            std::lock_guard lock(s_contentLock);
            s_openRoots[RootKey(root)] = dir;
            MountHostFolder(RootKey(root), dir, true);
        }
    }
    Log("XamContentCreateEx(\"%s\", type %08X, \"%s\", flags 0x%X) -> %u (%s)", root.c_str(), d.type,
        d.fileName.c_str(), flags, result, disposition == 1 ? "created" : disposition == 2 ? "opened" : "failed");
    if (dispPtr)
        St32(dispPtr, disposition);
    if (licPtr && result == ERROR_SUCCESS)
        St32(licPtr, 0);
    if (!ov)
        return Ret(ctx, result);
    CompleteOverlapped(ov, result, result, disposition);
    Ret(ctx, ERROR_IO_PENDING);
}

// XamContentClose(root_name, overlapped)
GUEST_IMPORT(XamContentClose)
{
    std::string root = RootKey(ReadCString(Arg(ctx, 0), 64));
    uint32_t result;
    {
        std::lock_guard lock(s_contentLock);
        result = s_openRoots.erase(root) ? ERROR_SUCCESS : ERROR_FILE_NOT_FOUND;
    }
    UnmountHostFolder(root);
    Ret(ctx, Finish(Arg(ctx, 1), result));
}

// XamContentFlush(root_name, overlapped)
GUEST_IMPORT(XamContentFlush)
{
    Ret(ctx, Finish(Arg(ctx, 1), ERROR_SUCCESS));
}

// XamContentDelete(user, XCONTENT_DATA*, overlapped)
GUEST_IMPORT(XamContentDelete)
{
    ContentData d = ReadContentData(Arg(ctx, 1));
    uint32_t result = ERROR_FILE_NOT_FOUND;
    if (SafeFileName(d.fileName))
    {
        std::error_code ec;
        fs::path dir = TypeDir(d.type) / d.fileName;
        if (fs::is_directory(dir, ec))
        {
            fs::remove_all(dir, ec);
            fs::remove(TypeDir(d.type) / (d.fileName + ".name"), ec);
            result = ERROR_SUCCESS;
        }
    }
    Log("XamContentDelete(type %08X, \"%s\") -> %u", d.type, d.fileName.c_str(), result);
    Ret(ctx, Finish(Arg(ctx, 2), result));
}

// ---------------------------------------------------------------------------
// xam.xex exports titles look up themselves (XexGetProcedureAddress): the
// "internal" content functions, which take XCONTENT_AGGREGATE_DATA (an
// XCONTENT_DATA, then a u64 and the title id) and no user.
// ---------------------------------------------------------------------------
// XamContentCreateInternal(root_name, XCONTENT_AGGREGATE_DATA*, flags, disposition*, license_mask*,
//                          cache_size, u64 content_size, overlapped): XamContentCreateEx without the user.
PPC_FUNC(XamContentCreateInternal)
{
    ctx.r11.u64 = ctx.r10.u64;
    ctx.r10.u64 = ctx.r9.u64;
    ctx.r9.u64 = ctx.r8.u64;
    ctx.r8.u64 = ctx.r7.u64;
    ctx.r7.u64 = ctx.r6.u64;
    ctx.r6.u64 = ctx.r5.u64;
    ctx.r5.u64 = ctx.r4.u64;
    ctx.r4.u64 = ctx.r3.u64;
    ctx.r3.u64 = 0xFE;
    __imp__XamContentCreateEx(ctx, base);
}

// XamContentDeleteInternal(XCONTENT_AGGREGATE_DATA*, overlapped)
PPC_FUNC(XamContentDeleteInternal)
{
    ctx.r5.u64 = ctx.r4.u64;
    ctx.r4.u64 = ctx.r3.u64;
    ctx.r3.u64 = 0xFE;
    __imp__XamContentDelete(ctx, base);
}

// XamContentAggregateCreateEnumerator(u64 xuid, device_id, content_type, unknown, handle*):
// the title's content of that type, one XCONTENT_AGGREGATE_DATA (0x148) per item.
PPC_FUNC(XamContentAggregateCreateEnumerator)
{
    uint32_t device = Arg(ctx, 1), type = Arg(ctx, 2), handlePtr = Arg(ctx, 4);
    if ((device && device != kHddDeviceId) || !handlePtr)
        return Ret(ctx, 0x80070057); // E_INVALIDARG
    constexpr uint32_t kAggregateSize = 0x148;
    auto e = std::make_shared<KEnumerator>(kAggregateSize, 1);
    std::error_code ec;
    for (auto& entry : fs::directory_iterator(TypeDir(type), ec))
    {
        if (!entry.is_directory(ec))
            continue;
        ContentData d;
        d.deviceId = kHddDeviceId;
        d.type = type;
        d.fileName = entry.path().filename().string();
        d.displayName = LoadDisplayName(TypeDir(type) / (d.fileName + ".name"));
        uint32_t tmp = SystemAlloc(kAggregateSize);
        Zero(tmp, kAggregateSize);
        WriteContentData(tmp, d);
        St32(tmp + 0x140, g_module.titleId);
        std::vector<uint8_t> item(kAggregateSize);
        std::memcpy(item.data(), HostPtr(tmp), kAggregateSize);
        SystemFree(tmp);
        e->items.push_back(std::move(item));
    }
    Log("XamContentAggregateCreateEnumerator(device %u, type %08X): %zu items", device, type, e->items.size());
    uint32_t handle = CreateHandle(e);
    // The kernel enumerator header XAPI's XEnumerate reads (through
    // XamGetPrivateEnumStructureFromHandle): app, open/close messages, user,
    // items per call, flags; then the private part, here our handle. XEnumerate
    // sends the open message to the app (XMsgInProcessCall, below).
    e->privateData = SystemAlloc(0x20);
    Zero(e->privateData, 0x20);
    St32(e->privateData + 0x00, 0xFE);
    St32(e->privateData + 0x04, 0x2000E);
    St32(e->privateData + 0x08, 0x20010);
    St32(e->privateData + 0x0C, 0xFF);
    St32(e->privateData + 0x10, 1);
    St32(e->privateData + 0x18, 0x4F626A21);   // signature
    St32(e->privateData + 0x1C, handle);
    St32(handlePtr, handle);
    Ret(ctx, ERROR_SUCCESS);
}

// XamContentCreateEnumerator(user, device_id, content_type, flags, items_per_enum, buffer_size*, handle*)
GUEST_IMPORT(XamContentCreateEnumerator)
{
    uint32_t device = Arg(ctx, 1), type = Arg(ctx, 2), perCall = Arg(ctx, 4);
    if ((device && device != kHddDeviceId) || !Arg(ctx, 6))
    {
        if (Arg(ctx, 5))
            St32(Arg(ctx, 5), 0);
        return Ret(ctx, 0x80070057); // E_INVALIDARG
    }
    auto e = std::make_shared<KEnumerator>(kContentDataSize, perCall ? perCall : 1);
    std::error_code ec;
    for (auto& entry : fs::directory_iterator(TypeDir(type), ec))
    {
        if (!entry.is_directory(ec))
            continue;
        ContentData d;
        d.deviceId = kHddDeviceId;
        d.type = type;
        d.fileName = entry.path().filename().string();
        d.displayName = LoadDisplayName(TypeDir(type) / (d.fileName + ".name"));
        std::vector<uint8_t> item(kContentDataSize);
        uint32_t tmp = SystemAlloc(kContentDataSize);
        WriteContentData(tmp, d);
        std::memcpy(item.data(), HostPtr(tmp), kContentDataSize);
        SystemFree(tmp);
        e->items.push_back(std::move(item));
    }
    Log("XamContentCreateEnumerator(device %u, type %08X): %zu items", device, type, e->items.size());
    Ret(ctx, CreateEnumeratorHandle(e, Arg(ctx, 5), Arg(ctx, 6)));
}

// ---------------------------------------------------------------------------
// XMsg requests to the system apps. Only XUserWriteAchievements (XGI app 0xFB,
// message 0x000B0008: buffer { be32 count; be32 XUSER_ACHIEVEMENT* } with
// XUSER_ACHIEVEMENT { be32 user_index; be32 achievement_id }) is handled; the rest
// are logged and succeed without completing, as before.
// ---------------------------------------------------------------------------
static void XMsgRequest(PPCContext& ctx, const char* name)
{
    uint32_t app = Arg(ctx, 0), message = Arg(ctx, 1), ov = Arg(ctx, 2), buffer = Arg(ctx, 3);
    if (app == 0xFB && message == 0x000B0008 && buffer)
    {
        uint32_t count = Ld32(buffer), list = Ld32(buffer + 4);
        std::vector<uint32_t> ids;
        for (uint32_t i = 0; i < count && i < 256 && list; i++)
            ids.push_back(Ld32(list + i * 8 + 4));
        achievements::UnlockMany(ids);
        return Ret(ctx, Finish(ov, ERROR_SUCCESS));
    }
    // Requests that need no answer: XGI user context / property (rich
    // presence), XMP set playback controller (custom soundtracks).
    if ((app == 0xFB && (message == 0x000B0006 || message == 0x000B0007)) || (app == 0xFA && message == 0x0007001A))
        return Ret(ctx, Finish(ov, ERROR_SUCCESS));
    // Every other XGI (0xFB) / XLiveBase (0xFC) request, logged in full (the
    // generic stub log is rate-limited), to see how the title reports progress.
    static int logged = 0;
    if ((app == 0xFB || app == 0xFC) && message != 0x000B0006 && message != 0x000B0007 && logged < 300)
    {
        logged++;
        uint32_t len = Arg(ctx, 4);
        char words[96] = {};
        for (uint32_t i = 0; buffer && i < 4 && i * 4 < len; i++)
            std::snprintf(words + std::strlen(words), sizeof(words) - std::strlen(words), " %08X", Ld32(buffer + i * 4));
        Log("%s(app %X, message %08X, buffer %08X len %u:%s)", name, app, message, buffer, len, words);
    }
    StubCall(name, ctx);
}

// XMsgInProcessCall(app, message, param1, param2). Only the XMP (music player,
// app 0xFA) GetPlaybackController is seen: param1 = { client, u32* controller,
// u32* locked } -> the title controls playback, not locked (as Xenia answers).
GUEST_IMPORT(XMsgInProcessCall)
{
    uint32_t app = Arg(ctx, 0), message = Arg(ctx, 1), args = Arg(ctx, 2);
    if (app == 0xFA && message == 0x0007001B && args)
    {
        for (uint32_t field : { 4u, 8u })
            if (uint32_t p = Ld32(args + field); p >= 0x10000 && p < 0xFFFF0000u)
                St32(p, 0);
        return Ret(ctx, ERROR_SUCCESS);
    }
    // The content app's "enumerate" (XAPI XEnumerate on an aggregate content
    // enumerator): args { user, ?, private*, buffer, buffer_size, ?, returned* },
    // one XCONTENT_AGGREGATE_DATA per call.
    if (app == 0xFE && message == 0x0002000E && args)
    {
        uint32_t priv = Ld32(args + 8), buffer = Ld32(args + 12), size = Ld32(args + 16), returned = Ld32(args + 24);
        auto e = priv ? std::dynamic_pointer_cast<KEnumerator>(LookupHandle(Ld32(priv + 4))) : nullptr;
        if (!e || !buffer)
            return Ret(ctx, 0x80070057);
        std::lock_guard lock(s_contentLock);
        if (e->next >= e->items.size() || size < e->itemSize)
        {
            if (returned)
                St32(returned, 0);
            return Ret(ctx, 0x80070012);   // HRESULT_FROM_WIN32(ERROR_NO_MORE_FILES)
        }
        std::memcpy(HostPtr(buffer), e->items[e->next++].data(), e->itemSize);
        if (returned)
            St32(returned, 1);
        return Ret(ctx, ERROR_SUCCESS);
    }
    StubCall("XMsgInProcessCall", ctx);
}

// XMsgCompleteIORequest(overlapped, result, extended_error, length)
GUEST_IMPORT(XMsgCompleteIORequest)
{
    if (Arg(ctx, 0))
        CompleteOverlapped(Arg(ctx, 0), Arg(ctx, 1), Arg(ctx, 2), Arg(ctx, 3));
    Ret(ctx, ERROR_SUCCESS);
}

// XamGetOverlappedResult(overlapped, length*, wait): the XOVERLAPPED's result
// (our asynchronous requests complete from host threads; wait on its event).
GUEST_IMPORT(XamGetOverlappedResult)
{
    uint32_t ov = Arg(ctx, 0), lengthPtr = Arg(ctx, 1);
    if (!ov)
        return Ret(ctx, ERROR_INVALID_PARAMETER);
    for (int i = 0; Arg(ctx, 2) && Ld32(ov) == ERROR_IO_PENDING && i < 30000; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    uint32_t result = Ld32(ov);
    if (result == ERROR_IO_PENDING)
        return Ret(ctx, ERROR_IO_INCOMPLETE);
    if (lengthPtr)
        St32(lengthPtr, Ld32(ov + 4));
    Ret(ctx, result);
}

// XamTaskSchedule(callback, param, unknown, handle*): run on the calling
// thread straight away (titles wait for these tasks; the content ones are
// quick), keeping the caller's registers.
GUEST_IMPORT(XamTaskSchedule)
{
    uint32_t callback = Arg(ctx, 0), param = Arg(ctx, 1), handlePtr = Arg(ctx, 3);
    static int logged = 0;
    if (logged++ < 10)
        Log("XamTaskSchedule(callback 0x%08X, param 0x%08X): run now", callback, param);
    PPCContext saved = ctx;
    ctx.r3.u64 = param;
    ctx.r1.u64 = ctx.r1.u64 - 0x200;
    CallGuest(ctx, callback);
    ctx = saved;
    if (handlePtr)
        St32(handlePtr, 0x7A5C0001);
    Ret(ctx, ERROR_SUCCESS);
}
GUEST_IMPORT(XamTaskCloseHandle) { Ret(ctx, ERROR_SUCCESS); }
GUEST_IMPORT(XamTaskShouldExit) { Ret(ctx, 0); }

// XMsgStartIORequest(app, message, overlapped, buffer, buffer_length)
GUEST_IMPORT(XMsgStartIORequest) { XMsgRequest(ctx, "XMsgStartIORequest"); }
// XMsgStartIORequestEx(app, message, overlapped, buffer, buffer_length, unknown)
GUEST_IMPORT(XMsgStartIORequestEx) { XMsgRequest(ctx, "XMsgStartIORequestEx"); }

// X_ACHIEVEMENT_DETAILS { be32 id, label*, description*, unachieved*, image_id,
// gamerscore; be64 unlock FILETIME; be32 flags } for each item, then the strings
// (UTF-16BE) after all itemsPerCall records, like the dashboard lays them out.
static uint32_t WriteAchievements(KEnumerator& e, uint32_t buffer, uint32_t length, uint32_t room)
{
    auto list = achievements::List();
    uint32_t count = 0;
    uint32_t strings = buffer + e.itemsPerCall * 0x24, stringsEnd = buffer + length;
    auto put = [&](const std::string& text) -> uint32_t {
        // UTF-8 (XDBF) -> UTF-16BE, basic multilingual plane.
        std::vector<uint16_t> u;
        for (size_t i = 0; i < text.size();)
        {
            uint8_t c = uint8_t(text[i]);
            uint32_t cp = c, extra = 0;
            if (c >= 0xF0) { cp = c & 7; extra = 3; }
            else if (c >= 0xE0) { cp = c & 15; extra = 2; }
            else if (c >= 0xC0) { cp = c & 31; extra = 1; }
            i++;
            for (; extra && i < text.size(); extra--, i++)
                cp = (cp << 6) | (uint8_t(text[i]) & 0x3F);
            u.push_back(cp > 0xFFFF ? uint16_t('?') : uint16_t(cp));
        }
        uint32_t bytes = uint32_t(u.size() + 1) * 2;
        if (strings + bytes > stringsEnd)
            return 0;
        uint32_t at = strings;
        for (size_t i = 0; i < u.size(); i++)
            St16(at + uint32_t(i) * 2, u[i]);
        St16(at + uint32_t(u.size()) * 2, 0);
        strings += bytes;
        return at;
    };
    while (count < room && e.next < list.size())
    {
        const auto& a = list[e.next++];
        uint32_t d = buffer + count * 0x24;
        St32(d + 0x00, a.id);
        St32(d + 0x04, (e.flags & 1) ? put(a.name) : 0);
        St32(d + 0x08, (e.flags & 2) ? put(a.description) : 0);
        St32(d + 0x0C, (e.flags & 4) ? put(a.lockedDescription) : 0);
        St32(d + 0x10, a.imageId);
        St32(d + 0x14, a.gamerscore);
        // Unix seconds -> FILETIME (100 ns since 1601)
        uint64_t ft = a.unlocked ? (a.unlockTime + 11644473600ull) * 10000000ull : 0;
        St64(d + 0x18, ft);
        St32(d + 0x20, a.flags | (a.unlocked ? 0x20000u : 0u));   // XACHIEVEMENT_DETAILS_ACHIEVED
        count++;
    }
    return count;
}

// XamUserCreateAchievementEnumerator(title_id, user, xuid, flags, offset, count, buffer_size*, handle*)
GUEST_IMPORT(XamUserCreateAchievementEnumerator)
{
    uint32_t count = Arg(ctx, 5);
    static int logged = 0;
    if (logged++ < 5)
        Log("XamUserCreateAchievementEnumerator(title %08X, user %u, flags %X, offset %u, count %u)%s", Arg(ctx, 0),
            Arg(ctx, 1), Arg(ctx, 3), Arg(ctx, 4), count, logged == 5 ? " (further calls not logged)" : "");
    if (!count || !Arg(ctx, 6) || !Arg(ctx, 7))
        return Ret(ctx, ERROR_INVALID_PARAMETER);
    // X_ACHIEVEMENT_DETAILS (0x24) plus string space when details are requested.
    // X_ACHIEVEMENT_DETAILS (0x24) plus 464 bytes of string space when strings are
    // requested (as the dashboard does). XamEnumerate fills them (WriteAchievements).
    uint32_t size = 0x24 + ((Arg(ctx, 3) & 7) ? 464 : 0);
    auto e = std::make_shared<KEnumerator>(size, count);
    e->achievements = true;
    e->flags = Arg(ctx, 3);
    for (size_t i = 0; i < achievements::List().size(); i++)
        e->items.emplace_back();   // one placeholder per achievement
    Ret(ctx, CreateEnumeratorHandle(e, Arg(ctx, 6), Arg(ctx, 7)));
}

// XamCreateEnumeratorHandle(user, app_id, open_message, close_message,
// private_size, item_count, flags, handle*): an enumerator an XAM app fills
// through messages (Fracture: marketplace offers, app 0xFA). Made empty, with
// the zeroed private block the caller writes its request into.
GUEST_IMPORT(XamCreateEnumeratorHandle)
{
    uint32_t privateSize = Arg(ctx, 4), count = Arg(ctx, 5), handlePtr = Arg(ctx, 7);
    Log("XamCreateEnumeratorHandle(user %08X, app %X, messages %08X/%08X, private %u bytes, %u items)", Arg(ctx, 0),
        Arg(ctx, 1), Arg(ctx, 2), Arg(ctx, 3), privateSize, count);
    if (!handlePtr)
        return Ret(ctx, ERROR_INVALID_PARAMETER);
    auto e = std::make_shared<KEnumerator>(0, count ? count : 1);
    if (privateSize)
    {
        e->privateData = SystemAlloc(privateSize);
        std::memset(HostPtr(e->privateData), 0, privateSize);
    }
    St32(handlePtr, CreateHandle(e));
    Ret(ctx, ERROR_SUCCESS);
}

// XamGetPrivateEnumStructureFromHandle(handle, private_data*)
GUEST_IMPORT(XamGetPrivateEnumStructureFromHandle)
{
    auto e = std::dynamic_pointer_cast<KEnumerator>(LookupHandle(Arg(ctx, 0)));
    if (!e)
        return Ret(ctx, ERROR_INVALID_HANDLE);
    if (Arg(ctx, 1))
        St32(Arg(ctx, 1), e->privateData);
    Ret(ctx, ERROR_SUCCESS);
}

// XamEnumerate(handle, flags, buffer, buffer_length, items_returned*, overlapped)
GUEST_IMPORT(XamEnumerate)
{
    auto obj = LookupHandle(Arg(ctx, 0));
    auto e = std::dynamic_pointer_cast<KEnumerator>(obj);
    if (!e)
        return Ret(ctx, ERROR_INVALID_HANDLE);
    uint32_t buffer = Arg(ctx, 2), length = Arg(ctx, 3), returned = Arg(ctx, 4), ov = Arg(ctx, 5);
    uint32_t result, count = 0;
    if (!buffer)
        result = ERROR_INVALID_PARAMETER;
    else
    {
        std::lock_guard lock(s_contentLock);
        uint32_t room = e->itemSize ? length / e->itemSize : 0;
        if (room > e->itemsPerCall)
            room = e->itemsPerCall;
        if (e->achievements)
            count = WriteAchievements(*e, buffer, length, room);
        while (!e->achievements && count < room && e->next < e->items.size())
        {
            std::memcpy(HostPtr(buffer + count * e->itemSize), e->items[e->next].data(), e->itemSize);
            e->next++;
            count++;
        }
        result = count ? ERROR_SUCCESS : ERROR_NO_MORE_FILES;
    }
    if (ov)
    {
        CompleteOverlapped(ov, result, result, count);
        return Ret(ctx, ERROR_IO_PENDING);
    }
    if (returned)
        St32(returned, result == ERROR_SUCCESS ? count : 0);
    Ret(ctx, result);
}

// ---------------------------------------------------------------------------
// Profile settings
// ---------------------------------------------------------------------------
namespace
{
    // Dashboard defaults for the int32 settings titles commonly read.
    struct DefaultSetting { uint32_t id; uint32_t value; };
    constexpr DefaultSetting kDefaults[] = {
        { 0x10040002, 0 },      // XPROFILE_GAMER_YAXIS_INVERSION
        { 0x10040003, 3 },      // XPROFILE_OPTION_CONTROLLER_VIBRATION
        { 0x10040004, 0 },      // XPROFILE_GAMERCARD_ZONE
        { 0x10040005, 0 },      // XPROFILE_GAMERCARD_REGION
        { 0x10040006, 0xFA },   // XPROFILE_GAMERCARD_CRED
        { 0x1004000C, 0 },      // XPROFILE_OPTION_VOICE_MUTED
        { 0x1004000D, 0 },      // XPROFILE_OPTION_VOICE_THRU_SPEAKERS
        { 0x1004000E, 0x64 },   // XPROFILE_OPTION_VOICE_VOLUME
        { 0x10040012, 1 },      // XPROFILE_GAMERCARD_TITLES_PLAYED
        { 0x10040013, 0 },      // XPROFILE_GAMERCARD_ACHIEVEMENTS_EARNED
        { 0x10040015, 0 },      // XPROFILE_GAMER_DIFFICULTY
        { 0x10040018, 0 },      // XPROFILE_GAMER_CONTROL_SENSITIVITY
        { 0x1004001D, 0xFFFF0000u }, // XPROFILE_GAMER_PREFERRED_COLOR_FIRST
        { 0x1004001E, 0xFF00FF00u }, // XPROFILE_GAMER_PREFERRED_COLOR_SECOND
        { 0x10040022, 1 },      // XPROFILE_GAMER_ACTION_AUTO_AIM
        { 0x10040023, 0 },      // XPROFILE_GAMER_ACTION_AUTO_CENTER
        { 0x10040024, 0 },      // XPROFILE_GAMER_ACTION_MOVEMENT_CONTROL
        { 0x10040026, 0 },      // XPROFILE_GAMER_RACE_TRANSMISSION
        { 0x10040027, 0 },      // XPROFILE_GAMER_RACE_CAMERA_LOCATION
        { 0x10040028, 0 },      // XPROFILE_GAMER_RACE_BRAKE_CONTROL
        { 0x10040029, 0 },      // XPROFILE_GAMER_RACE_ACCELERATOR_CONTROL
        { 0x10040038, 0 },      // XPROFILE_GAMERCARD_TITLE_CRED_EARNED
        { 0x10040039, 0 },      // XPROFILE_GAMERCARD_TITLE_ACHIEVEMENTS_EARNED
    };
}

// Profile settings the title wrote (XamUserWriteProfileSettings), returned by
// later reads as Xenia does: kept in game\hdd\profile_settings.bin so they
// last between runs. Fracture keeps its player profile in TITLE_SPECIFIC1-3.
namespace
{
    struct StoredSetting
    {
        uint8_t type = 0;
        uint64_t value = 0;            // numbers (as the 8 data bytes)
        std::vector<uint8_t> bytes;    // binary / unicode
    };
    std::mutex s_settingsLock;
    std::map<uint32_t, StoredSetting> s_settings;
    bool s_settingsLoaded = false;

    fs::path SettingsFile() { return HddRoot() / "profile_settings.bin"; }

    void LoadSettingsLocked()
    {
        if (s_settingsLoaded)
            return;
        s_settingsLoaded = true;
        std::ifstream f(SettingsFile(), std::ios::binary);
        uint32_t id, size;
        uint8_t type;
        uint64_t value;
        while (f.read((char*)&id, 4) && f.read((char*)&type, 1) && f.read((char*)&value, 8) && f.read((char*)&size, 4))
        {
            if (size > (1u << 20))
                break;
            StoredSetting st{ type, value, std::vector<uint8_t>(size) };
            if (size && !f.read((char*)st.bytes.data(), size))
                break;
            s_settings[id] = std::move(st);
        }
        if (!s_settings.empty())
            Log("Profile settings: %zu loaded from %s", s_settings.size(), SettingsFile().string().c_str());
    }

    void SaveSettingsLocked()
    {
        std::error_code ec;
        fs::create_directories(HddRoot(), ec);
        fs::path tmp = SettingsFile();
        tmp += ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            for (auto& [id, st] : s_settings)
            {
                uint32_t size = uint32_t(st.bytes.size());
                f.write((const char*)&id, 4);
                f.write((const char*)&st.type, 1);
                f.write((const char*)&st.value, 8);
                f.write((const char*)&size, 4);
                f.write((const char*)st.bytes.data(), size);
            }
        }
        fs::rename(tmp, SettingsFile(), ec);
    }
}

// X_USER_PROFILE_SETTING[count] (0x28 each): data at +0x18 { u8 type; pad[7]; union (8) }.
static void StoreProfileSettings(uint32_t count, uint32_t settings)
{
    std::lock_guard lock(s_settingsLock);
    LoadSettingsLocked();
    for (uint32_t i = 0; i < count && i < 64; i++)
    {
        uint32_t s = settings + i * 0x28, id = Ld32(s + 0x10);
        uint8_t type = Ld8(s + 0x18);
        if (std::getenv("ND_TRACE_SETTINGS"))
        {
            char hex[0x28 * 2 + 1];
            for (int b = 0; b < 0x28; b++)
                std::snprintf(hex + b * 2, 3, "%02X", Ld8(s + b));
            Log("Profile settings write %u/%u: %s", i, count, hex);
        }
        // The setting's type is in its id's top nibble (XAM's XPROFILE_SETTING
        // ids: 0x63E83FFF = binary, TITLE_SPECIFIC1); titles often leave the
        // data's own type byte 0 (Fracture writes its 1000-byte profile so).
        if (type == 0)
            type = uint8_t(id >> 28);
        if (type == 0 || type > 7)
            continue;
        StoredSetting st;
        st.type = type;
        st.value = Ld64(s + 0x20);
        if (type == 4 || type == 6)   // unicode / binary: { be32 size; be32 ptr; }
        {
            uint32_t size = Ld32(s + 0x20), ptr = Ld32(s + 0x24);
            if (size > (1u << 20) || (size && !ptr))
                continue;
            st.bytes.resize(size);
            if (size)
                std::memcpy(st.bytes.data(), HostPtr(ptr), size);
            st.value = 0;
        }
        Log("Profile settings: %08X (type %u, %zu bytes) written", id, type, st.bytes.size());
        s_settings[id] = std::move(st);
    }
    SaveSettingsLocked();
}

// XamUserReadProfileSettings(title_id, user, xuid_count, xuids*, setting_count, setting_ids*,
//                            buffer_size*, buffer, overlapped)
// Buffer: { be32 count; be32 settings_ptr; } then X_USER_PROFILE_SETTING[count] (0x28 each):
// { be32 from; pad; be32 user_index / be64 xuid; be32 setting_id; pad; data (0x10) }.
// Settings with no stored value come back with from = 0 (unset), which titles
// treat as "use the default"; title-specific blobs therefore start out empty.
GUEST_IMPORT(XamUserReadProfileSettings)
{
    uint32_t user = Arg(ctx, 1), xuidCount = Arg(ctx, 2), count = Arg(ctx, 4), ids = Arg(ctx, 5);
    uint32_t sizePtr = Arg(ctx, 6), buffer = Arg(ctx, 7), ov = Arg(ctx, 8);
    if (count < 1 || count > 32 || !sizePtr)
        return Ret(ctx, ERROR_INVALID_PARAMETER);
    uint32_t have = Ld32(sizePtr);
    if (have && !buffer)
        return Ret(ctx, ERROR_INVALID_PARAMETER);

    std::lock_guard settingsLock(s_settingsLock);
    LoadSettingsLocked();
    uint32_t dataBytes = 0;
    for (uint32_t i = 0; i < count; i++)
    {
        auto it = s_settings.find(Ld32(ids + i * 4));
        if (it != s_settings.end())
            dataBytes += uint32_t(it->second.bytes.size());
    }
    uint32_t headers = 8 + count * 0x28 * (xuidCount ? xuidCount : 1);
    uint32_t needed = headers + dataBytes * (xuidCount ? xuidCount : 1);
    if (!buffer || have < needed)
    {
        if (!have)
            St32(sizePtr, needed);
        return Ret(ctx, ERROR_INSUFFICIENT_BUFFER);
    }
    if (!xuidCount && user != 0)
        return Ret(ctx, Finish(ov, ERROR_NO_SUCH_USER));

    Zero(buffer, needed);
    uint32_t dataAt = buffer + headers;
    St32(buffer, count);
    St32(buffer + 4, buffer + 8);
    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t id = Ld32(ids + i * 4), s = buffer + 8 + i * 0x28;
        if (xuidCount)
            St64(s + 8, Ld64(Arg(ctx, 3)));
        else
            St32(s + 8, user);
        St32(s + 0x10, id);
        if (auto it = s_settings.find(id); it != s_settings.end())
        {
            const StoredSetting& st = it->second;
            St32(s + 0, (id >> 16) == 0x63E8 ? 2 : 1);   // from: title-specific (2) or profile (1)
            St8(s + 0x18, st.type);
            if (st.type == 4 || st.type == 6)
            {
                uint32_t size = uint32_t(st.bytes.size());
                St32(s + 0x20, size);
                St32(s + 0x24, size ? dataAt : 0);
                if (size)
                    std::memcpy(HostPtr(dataAt), st.bytes.data(), size);
                dataAt += size;
            }
            else
                St64(s + 0x20, st.value);
            continue;
        }
        for (auto& d : kDefaults)
        {
            if (d.id == id)
            {
                St32(s + 0, 1);             // from: profile default
                St8(s + 0x18, uint8_t(id >> 28));
                St32(s + 0x20, d.value);
            }
        }
    }
    TraceCall("XamUserReadProfileSettings", ctx);
    Ret(ctx, Finish(ov, ERROR_SUCCESS));
}

// XamUserWriteProfileSettings(title_id, user, setting_count, settings*, overlapped)
// (as Xenia has it). The overlapped is the fifth argument: completing the
// fourth wrote over the game's settings array (its TITLE_SPECIFIC1 blob) and
// left the real request pending.
GUEST_IMPORT(XamUserWriteProfileSettings)
{
    uint32_t user = Arg(ctx, 1), count = Arg(ctx, 2), settings = Arg(ctx, 3), ov = Arg(ctx, 4);
    if (!count || !settings)
        return Ret(ctx, ERROR_INVALID_PARAMETER);
    if (user != 0)
        return Ret(ctx, Finish(ov, ERROR_NO_SUCH_USER));
    StoreProfileSettings(count, settings);
    Ret(ctx, Finish(ov, ERROR_SUCCESS));
}

// ---------------------------------------------------------------------------
// Other system UI
// ---------------------------------------------------------------------------

// XamShowSigninUI(panes, flags): the profile is always signed in.
GUEST_IMPORT(XamShowSigninUI)
{
    Log("XamShowSigninUI: player 1 is already signed in");
    BroadcastNotification(XN_SYS_SIGNINCHANGED, 1);
    BroadcastNotification(XN_SYS_UI, 0);
    Ret(ctx, ERROR_SUCCESS);
}

// XamShowMessageBoxUIEx(user, title, text, button_count, buttons**, focus_button, flags,
//                       result*, overlapped, ...): logs the text, picks the focused button.
GUEST_IMPORT(XamShowMessageBoxUIEx)
{
    std::string title = Arg(ctx, 1) ? Narrow(ReadWideCString(Arg(ctx, 1), 256)) : "";
    std::string text = Arg(ctx, 2) ? Narrow(ReadWideCString(Arg(ctx, 2), 1024)) : "";
    Log("Message box \"%s\": %s", title.c_str(), text.c_str());
    uint32_t focus = Arg(ctx, 5), resultPtr = Arg(ctx, 7);
    Ret(ctx, RunDialog("XamShowMessageBoxUIEx", Arg(ctx, 8), [focus, resultPtr] {
        if (resultPtr)
            St32(resultPtr, focus);
        return ERROR_SUCCESS;
    }));
}

// XamShowMessageBoxUI: the same arguments as the Ex form.
GUEST_IMPORT(XamShowMessageBoxUI)
{
    std::string title = Arg(ctx, 1) ? Narrow(ReadWideCString(Arg(ctx, 1), 256)) : "";
    std::string text = Arg(ctx, 2) ? Narrow(ReadWideCString(Arg(ctx, 2), 1024)) : "";
    Log("Message box \"%s\": %s", title.c_str(), text.c_str());
    uint32_t focus = Arg(ctx, 5), resultPtr = Arg(ctx, 7);
    Ret(ctx, RunDialog("XamShowMessageBoxUI", Arg(ctx, 8), [focus, resultPtr] {
        if (resultPtr)
            St32(resultPtr, focus);
        return ERROR_SUCCESS;
    }));
}

// Guide screens the title can open: there is no guide, report them as closed again.
static void NoGuide(PPCContext& ctx, const char* name)
{
    Log("%s: no guide UI; ignored", name);
    BroadcastNotification(XN_SYS_UI, 0);
    Ret(ctx, ERROR_SUCCESS);
}
GUEST_IMPORT(XamShowAchievementsUI) { NoGuide(ctx, "XamShowAchievementsUI"); }
GUEST_IMPORT(XamShowFriendsUI) { NoGuide(ctx, "XamShowFriendsUI"); }
GUEST_IMPORT(XamShowMarketplaceUI) { NoGuide(ctx, "XamShowMarketplaceUI"); }

// XamContentGetCreator(user, content_data*, BOOL* is_creator, u64* creator_xuid,
// overlapped): every save on our drive is the signed-in player's own. (Splatterhouse
// asks this of its existing save; the logging stub left the answer 0 and the
// overlapped never completed: "The selected storage device is missing".)
GUEST_IMPORT(XamContentGetCreator)
{
    constexpr uint64_t kXuid = 0xB13EBABEBABEBABEull;   // xam.cpp's player
    if (Arg(ctx, 0) != 0)
        return Ret(ctx, Finish(Arg(ctx, 4), ERROR_NO_SUCH_USER));
    if (uint32_t isCreator = Arg(ctx, 2))
        St32(isCreator, 1);
    if (uint32_t xuid = Arg(ctx, 3))
        St64(xuid, kXuid);
    Ret(ctx, Finish(Arg(ctx, 4), ERROR_SUCCESS));
}
