// Hooks the recompiled code calls for two instructions the patched XenonRecomp now
// translates (from splatterhouse-PC's recompiler fixes, patches/xenonrecomp-nd.patch):
//
//  - db16cyc, the "pause 16 cycles" hint the game puts in its spin-waits: a host yield,
//    so a spinning thread lets the one it waits for run.
//  - tw/twi/td/tdi traps whose condition holds. As in Xenia: twi 20/26 is DbgPrint
//    (logged), twi 22 a debug break, anything else (the compiler's divide-by-zero guards)
//    is logged once per site and the game carries on, as it would without a debugger.
//    ND_TRAP_FATAL=1 stops at the first unexpected trap instead.
#include "kernel.h"
#include "log.h"
#include "os.h"

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

struct PPCContext;

extern "C" void ppc_yield_hint()
{
    std::this_thread::yield();
}

extern "C" void ppc_trap(PPCContext& ctx, uint8_t* base, uint32_t guest_pc, uint32_t insn, uint64_t a, uint64_t b)
{
    (void)ctx;
    (void)base;
    const uint32_t op = insn >> 26;
    const uint32_t to = (insn >> 21) & 31;
    if (op == 3 && to == 31)   // twi 31,r0,N: kernel service traps
    {
        const uint32_t type = uint32_t(b) & 0xFFFF;
        if (type == 20 || type == 26)   // DbgPrint(r3 = text, r4 = length)
        {
            static std::atomic<int> s_prints{ 0 };
            if (s_prints.fetch_add(1) < 2000)
            {
                uint32_t text = uint32_t(a), len = 0;
                std::string s;
                if (text)
                {
                    const char* p = reinterpret_cast<const char*>(nd::HostPtr(text));
                    while (len < 1024 && p[len]) ++len;
                    s.assign(p, len);
                    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
                }
                nd::Log("DbgPrint: %s", s.c_str());
            }
            return;
        }
        if (type == 22 || type == 0)
        {
            nd::Log("Guest debug break at 0x%08X (ignored)", guest_pc);
            return;
        }
    }
    static std::mutex s_lock;
    static std::unordered_set<uint32_t> s_seen;
    {
        std::lock_guard<std::mutex> lock(s_lock);
        if (!s_seen.insert(guest_pc).second)
            return;
    }
    nd::Log("Trap at 0x%08X (insn %08X, a=0x%llX, b=0x%llX); continuing", guest_pc, insn, (unsigned long long)a,
            (unsigned long long)b);
    if (const char* v = std::getenv("ND_TRAP_FATAL"); v && std::atoi(v))
    {
        nd::LogFatal("ND_TRAP_FATAL: stopping at the trap at 0x%08X", guest_pc);
        nd::LogCrashContext();
        nd::LogFlush();
        nd::os::ExitProcess(1);
    }
}
