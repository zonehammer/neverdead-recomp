// Sampling profiler for performance work (Windows).
//
// F10 (or ND_PROFILE=<seconds>[,<start delay>]) samples every thread of the
// process about 1000 times a second: each thread is suspended, its instruction
// pointer and a few unwound return addresses are recorded, and it is resumed.
// On stop, profile.txt gets per-thread totals and the most frequent call
// chains as module-relative addresses; tools/resolve_profile.py turns those
// into function names with the linker map (build/runtime/NeverDeadRecomp.map), where
// recompiled guest functions appear as __imp__sub_XXXXXXXX.
#include "profiler.h"
#include "kernel/threads.h"
#include "log.h"
#include "memory.h"
#include "os.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>
#include <timeapi.h>
#endif

namespace nd::profiler
{
#ifdef _WIN32
    namespace
    {
        constexpr int kFrames = 8;
        std::atomic<bool> s_running{ false };
        std::mutex s_lock;

        struct Chain
        {
            uint64_t pc[kFrames];
            uint32_t tid;
            bool operator==(const Chain& o) const
            {
                return tid == o.tid && std::memcmp(pc, o.pc, sizeof(pc)) == 0;
            }
        };
        struct ChainHash
        {
            size_t operator()(const Chain& c) const
            {
                uint64_t h = c.tid * 0x9E3779B97F4A7C15ull;
                for (uint64_t p : c.pc) h = (h ^ p) * 0x100000001B3ull;
                return size_t(h);
            }
        };

        // Module-relative address as "module+offset" with the preferred image base
        // added for the main executable, so it matches the linker map.
        std::string Describe(uint64_t pc)
        {
            if (!pc)
                return "-";
            HMODULE mod = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(pc), &mod) || !mod)
            {
                char b[32];
                std::snprintf(b, sizeof(b), "?%llx", (unsigned long long)pc);
                return b;
            }
            char path[MAX_PATH] = {};
            GetModuleFileNameA(mod, path, MAX_PATH);
            const char* name = std::strrchr(path, '\\');
            name = name ? name + 1 : path;
            uint64_t off = pc - uint64_t(mod);
            char b[MAX_PATH + 40];
            if (mod == GetModuleHandleW(nullptr))
                std::snprintf(b, sizeof(b), "exe:%llx", (unsigned long long)off);   // RVA, as in the map
            else
                std::snprintf(b, sizeof(b), "%s+%llx", name, (unsigned long long)off);
            return b;
        }

        std::string ThreadName(uint32_t tid, HANDLE h)
        {
            std::string n = GuestThreadNameForHostTid(tid);
            if (!n.empty())
                return "guest " + n;
            using GetDesc = HRESULT(WINAPI*)(HANDLE, PWSTR*);
            static auto fn = reinterpret_cast<GetDesc>(
                (void*)GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "GetThreadDescription"));
            PWSTR w = nullptr;
            if (fn && SUCCEEDED(fn(h, &w)) && w)
            {
                char b[256] = {};
                WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof(b) - 1, nullptr, nullptr);
                LocalFree(w);
                if (b[0])
                    return b;
            }
            return "host";
        }

        void Unwind(CONTEXT ctx, uint64_t* out)
        {
            for (int i = 0; i < kFrames; i++)
            {
                out[i] = ctx.Rip;
                if (!ctx.Rip)
                    break;
                DWORD64 imageBase = 0;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, nullptr);
                if (!fn)
                {
                    // Leaf function: the return address is at [rsp].
                    MEMORY_BASIC_INFORMATION mbi;
                    if (!VirtualQuery(reinterpret_cast<void*>(ctx.Rsp), &mbi, sizeof(mbi)) ||
                        mbi.State != MEM_COMMIT)
                        break;
                    ctx.Rip = *reinterpret_cast<uint64_t*>(ctx.Rsp);
                    ctx.Rsp += 8;
                    continue;
                }
                void* handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, nullptr);
            }
        }

        void SamplerMain(void* arg)
        {
            double seconds = *static_cast<double*>(arg);
            delete static_cast<double*>(arg);
            std::unordered_map<Chain, uint32_t, ChainHash> chains;
            std::map<uint32_t, uint64_t> perThread;
            std::map<uint32_t, std::string> names;
            std::vector<std::pair<uint32_t, HANDLE>> threads;
            uint32_t self = GetCurrentThreadId();
            uint64_t samples = 0, rounds = 0;
            uint64_t faults0, protects0;
            WatchStats(faults0, protects0);
            uint32_t hot0; uint64_t checks0, inval0, cooled0;
            HotWatchStats(hot0, checks0, inval0, cooled0);
            uint64_t t0 = os::MonotonicNs(), lastList = 0;
            // Written every few seconds as well as at the end, so a crash or hang
            // doesn't lose the data.
            auto write = [&]() {
                double elapsed = double(os::MonotonicNs() - t0) / 1e9;
                uint64_t faults1, protects1;
                WatchStats(faults1, protects1);
                FILE* f = std::fopen("profile.txt", "w");
                if (f)
                {
                    std::fprintf(f, "# ND profile: %.1f s, %llu rounds (%.0f/s), %llu samples\n", elapsed,
                                 (unsigned long long)rounds, rounds / elapsed, (unsigned long long)samples);
                    std::fprintf(f, "# write-watch faults %.0f/s, watch calls %.0f/s\n",
                                 (faults1 - faults0) / elapsed, (protects1 - protects0) / elapsed);
                    uint32_t hot; uint64_t checks1, inval1, cooled1;
                    HotWatchStats(hot, checks1, inval1, cooled1);
                    std::fprintf(f, "# adaptive watch: %u hot pages, checks %.0f/s, invalidations %.0f/s, re-protected %.0f/s\n",
                                 hot, (checks1 - checks0) / elapsed, (inval1 - inval0) / elapsed, (cooled1 - cooled0) / elapsed);
                    std::fprintf(f, "# threads: samples tid name\n");
                    for (auto& [tid, n] : perThread)
                        std::fprintf(f, "T %llu %u %s\n", (unsigned long long)n, tid, names[tid].c_str());
                    std::vector<std::pair<uint32_t, const Chain*>> sorted;
                    for (auto& [c, n] : chains)
                        sorted.push_back({ n, &c });
                    std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.first > b.first; });
                    std::fprintf(f, "# chains: count tid frame0 (innermost) ... frame%d\n", kFrames - 1);
                    std::map<uint64_t, std::string> described;
                    size_t limit = std::min<size_t>(sorted.size(), 20000);
                    for (size_t i = 0; i < limit; i++)
                    {
                        std::fprintf(f, "C %u %u", sorted[i].first, sorted[i].second->tid);
                        for (uint64_t pc : sorted[i].second->pc)
                        {
                            auto it = described.find(pc);
                            if (it == described.end())
                                it = described.emplace(pc, Describe(pc)).first;
                            std::fprintf(f, " %s", it->second.c_str());
                        }
                        std::fprintf(f, "\n");
                    }
                    std::fclose(f);
                }
                return elapsed;
            };
            timeBeginPeriod(1);
            uint64_t lastWrite = t0;
            while (s_running.load())
            {
                uint64_t now = os::MonotonicNs();
                if (now - lastWrite > 5'000'000'000ull)
                {
                    lastWrite = now;
                    write();
                }
                if (seconds > 0 && double(now - t0) / 1e9 >= seconds)
                    break;
                if (now - lastList > 500'000'000ull)
                {
                    lastList = now;
                    for (auto& [tid, h] : threads)
                        ::CloseHandle(h);
                    threads.clear();
                    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                    THREADENTRY32 te{ sizeof(te) };
                    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
                    {
                        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == self)
                            continue;
                        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                                              FALSE, te.th32ThreadID);
                        if (h)
                        {
                            threads.push_back({ te.th32ThreadID, h });
                            if (!names.count(te.th32ThreadID))
                                names[te.th32ThreadID] = ThreadName(te.th32ThreadID, h);
                        }
                    }
                    ::CloseHandle(snap);
                }
                for (auto& [tid, h] : threads)
                {
                    if (SuspendThread(h) == DWORD(-1))
                        continue;
                    CONTEXT ctx{};
                    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                    Chain c{};
                    c.tid = tid;
                    bool got = GetThreadContext(h, &ctx) != 0;
                    if (got)
                        Unwind(ctx, c.pc);
                    ResumeThread(h);
                    if (!got)
                        continue;
                    chains[c]++;
                    perThread[tid]++;
                    samples++;
                }
                rounds++;
                Sleep(2);   // a few hundred rounds a second
            }
            timeEndPeriod(1);
            double elapsed = write();
            for (auto& [tid, h] : threads)
                ::CloseHandle(h);
            Log("Profiler: stopped after %.1f s, %llu samples; wrote profile.txt", elapsed, (unsigned long long)samples);
            s_running = false;
        }
    }

    namespace
    {
        // Under Wine / Proton (where suspending threads crashes): how busy each
        // thread is, from its CPU time over the period. Nothing is paused.
        struct ThreadTime { uint32_t tid; uint64_t cpu100ns; std::string name; };

        // An unnamed thread's start address as "module+offset" (which DLL made it).
        std::string StartModule(HANDLE thread)
        {
            using QueryFn = LONG(WINAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
            static auto query = reinterpret_cast<QueryFn>(
                GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
            void* start = nullptr;
            if (!query || query(thread, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr) != 0 ||
                !start)
                return {};
            HMODULE mod = nullptr;
            char buf[160];
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    static_cast<LPCWSTR>(start), &mod) || !mod)
            {
                std::snprintf(buf, sizeof(buf), "(no name; starts at %p, no module)", start);
                return buf;
            }
            wchar_t path[MAX_PATH] = {};
            GetModuleFileNameW(mod, path, MAX_PATH);
            const wchar_t* base = wcsrchr(path, L'\\');
            base = base ? base + 1 : path;
            char name[96] = {};
            WideCharToMultiByte(CP_UTF8, 0, base, -1, name, sizeof(name) - 1, nullptr, nullptr);
            std::snprintf(buf, sizeof(buf), "(no name; starts in %s+0x%llX)", name,
                          (unsigned long long)(reinterpret_cast<uintptr_t>(start) - reinterpret_cast<uintptr_t>(mod)));
            return buf;
        }

        std::vector<ThreadTime> ReadThreadTimes()
        {
            std::vector<ThreadTime> out;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap == INVALID_HANDLE_VALUE)
                return out;
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            DWORD pid = GetCurrentProcessId();
            using GetDescFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
            static auto getDesc = reinterpret_cast<GetDescFn>(
                GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
            {
                if (te.th32OwnerProcessID != pid)
                    continue;
                HANDLE h = OpenThread(THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE,
                                      te.th32ThreadID);
                if (!h)
                    h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (!h)
                    continue;
                FILETIME c, e, k, u;
                if (GetThreadTimes(h, &c, &e, &k, &u))
                {
                    ThreadTime t;
                    t.tid = te.th32ThreadID;
                    t.cpu100ns = ((uint64_t(k.dwHighDateTime) << 32) | k.dwLowDateTime) +
                                 ((uint64_t(u.dwHighDateTime) << 32) | u.dwLowDateTime);
                    PWSTR desc = nullptr;
                    std::string guest = GuestThreadNameForHostTid(te.th32ThreadID);
                    if (!guest.empty())
                        t.name = "guest " + guest;
                    else if (getDesc && SUCCEEDED(getDesc(h, &desc)) && desc)
                    {
                        char buf[128];
                        WideCharToMultiByte(CP_UTF8, 0, desc, -1, buf, sizeof(buf), nullptr, nullptr);
                        t.name = buf;
                        LocalFree(desc);
                    }
                    if (t.name.empty())
                        t.name = StartModule(h);
                    out.push_back(t);
                }
                ::CloseHandle(h);
            }
            ::CloseHandle(snap);
            return out;
        }

        void ThreadUsageMain(void* arg)
        {
            double seconds = *static_cast<double*>(arg);
            delete static_cast<double*>(arg);
            auto before = ReadThreadTimes();
            uint64_t t0 = GetTickCount64();
            Sleep(DWORD(seconds * 1000));
            auto after = ReadThreadTimes();
            double elapsed = (GetTickCount64() - t0) / 1000.0;
            std::map<uint32_t, uint64_t> start;
            for (auto& t : before) start[t.tid] = t.cpu100ns;
            struct Row { double pct; uint32_t tid; std::string name; };
            std::vector<Row> rows;
            double total = 0;
            for (auto& t : after)
            {
                auto it = start.find(t.tid);
                uint64_t used = t.cpu100ns - (it != start.end() ? it->second : 0);
                double pct = used / 1e7 / elapsed * 100.0;
                total += pct;
                rows.push_back({ pct, t.tid, t.name });
            }
            std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.pct > b.pct; });
            Log("Thread CPU use over %.0f s (100%% = one whole core; %.0f%% in all, %zu threads):",
                elapsed, total, rows.size());
            for (size_t i = 0; i < rows.size() && i < 12; i++)
                Log("   %5.1f%%  thread %u %s", rows[i].pct, rows[i].tid,
                    rows[i].name.empty() ? "(no name)" : rows[i].name.c_str());
            s_running = false;
        }
    }

    void Start(double seconds)
    {
        // Suspending threads to sample them crashes under Wine / Proton: measure
        // each thread's CPU use over the period instead (nothing is paused).
        if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version"))
        {
            if (s_running.exchange(true))
                return;
            if (seconds <= 0)
                seconds = 20;
            Log("Profiler (Wine / Proton): measuring each thread's CPU use for %.0f s", seconds);
            if (!os::StartThread(ThreadUsageMain, new double(seconds), 1 << 16))
                s_running = false;
            return;
        }
        std::lock_guard lock(s_lock);
        if (s_running.exchange(true))
            return;
        if (seconds > 0)
            Log("Profiler: sampling every thread for %.0f s", seconds);
        else
            Log("Profiler: sampling every thread (F10 again to stop)");
        if (!os::StartThread(SamplerMain, new double(seconds), 1 << 20))
            s_running = false;
    }

    void Toggle()
    {
        if (s_running.load())
            s_running = false;
        else
            Start(0);
    }

    void StartFromEnv()
    {
        const char* v = std::getenv("ND_PROFILE");
        if (!v)
            return;
        double seconds = std::atof(v), delay = 0;
        if (const char* comma = std::strchr(v, ','))
            delay = std::atof(comma + 1);
        if (seconds <= 0)
            seconds = 30;
        struct Args { double seconds, delay; };
        os::StartThread([](void* p) {
            Args a = *static_cast<Args*>(p);
            delete static_cast<Args*>(p);
            os::SleepNs(uint64_t(a.delay * 1e9));
            Start(a.seconds);
        }, new Args{ seconds, delay }, 1 << 16);
    }
    unsigned long long ThreadCpu100ns(unsigned int tid)
    {
        if (!tid)
            return 0;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
        if (!h)
            return 0;
        FILETIME c, e, k, u;
        unsigned long long t = 0;
        if (GetThreadTimes(h, &c, &e, &k, &u))
            t = ((unsigned long long)(k.dwHighDateTime) << 32 | k.dwLowDateTime) +
                ((unsigned long long)(u.dwHighDateTime) << 32 | u.dwLowDateTime);
        ::CloseHandle(h);
        return t;
    }
#else
    void Start(double) {}
    void Toggle() {}
    void StartFromEnv() {}
    unsigned long long ThreadCpu100ns(unsigned int) { return 0; }
#endif
}
