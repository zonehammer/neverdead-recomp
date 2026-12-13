// ND_TRACE_XAM: a log of the imports the game calls, with arguments and results
// (kernel.h, nd::ImportTrace). For questions like "what makes the game pause":
// the system-software calls (controllers, profile, notifications, content) are
// few and tell the story; ND_TRACE_XAM=all adds the kernel's.
#include "kernel.h"

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace nd
{
    static int TraceLevel()
    {
        const char* v = std::getenv("ND_TRACE_XAM");
        if (!v || !*v || std::strcmp(v, "0") == 0)
            return 0;
        return std::strcmp(v, "all") == 0 ? 2 : 1;
    }
    int g_importTrace = TraceLevel();

    bool ImportTraceWanted(const char* name)
    {
        if (g_importTrace >= 2)
            return true;
        static const char* const kPrefixes[] = { "Xam", "XNotify", "XMsg", "XInput", "Xex", "XUser", "XContent", "XGet" };
        for (const char* p : kPrefixes)
            if (std::strncmp(name, p, std::strlen(p)) == 0)
                return true;
        return false;
    }

    namespace
    {
        struct Last
        {
            std::string key;
            uint64_t repeats = 0;
        };
        std::mutex s_lock;
        std::unordered_map<std::string, Last> s_last;
    }

    void ImportTraceLog(const char* name, PPCContext& ctx, const uint64_t* a, uint32_t lr)
    {
        uint32_t ret = ctx.r3.u32;
        char extra[96] = "";
        // What some calls hand back through pointers.
        if (std::strcmp(name, "XNotifyGetNext") == 0 && ret)
            std::snprintf(extra, sizeof(extra), " -> id %08X param %08X", a[2] ? Ld32(uint32_t(a[2])) : 0,
                          a[3] ? Ld32(uint32_t(a[3])) : 0);
        else if (std::strcmp(name, "XamInputGetState") == 0 && ret == 0 && a[2])
            std::snprintf(extra, sizeof(extra), " -> buttons %04X", Ld32(uint32_t(a[2]) + 4) >> 16);
        else if (std::strcmp(name, "XamUserGetSigninState") == 0)
            std::snprintf(extra, sizeof(extra), " (state)");

        char line[256];
        std::snprintf(line, sizeof(line), "%s(%08X, %08X, %08X, %08X) = %08X%s from %08X", name, uint32_t(a[0]),
                      uint32_t(a[1]), uint32_t(a[2]), uint32_t(a[3]), ret, extra, lr);
        // Repeats are counted per import, caller and first argument (a controller
        // polled for each user in turn is four call sites, not one).
        char site[96];
        std::snprintf(site, sizeof(site), "%s %08X %08X", name, lr, uint32_t(a[0]));
        std::lock_guard lock(s_lock);
        Last& last = s_last[site];
        if (last.key == line)
        {
            last.repeats++;
            return;
        }
        if (last.repeats)
            Log("Trace: %s(%08X) from %08X: last call repeated %llu more times", name, uint32_t(a[0]), lr,
                (unsigned long long)last.repeats);
        last.key = line;
        last.repeats = 0;
        Log("Trace: %s", line);
    }
}
