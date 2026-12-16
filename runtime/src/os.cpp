#include "os.h"
#include "options.h"
#include "log.h"
#include "memory.h"

#include <chrono>
#include <cstdio>
#include <vector>
#include <cstdlib>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/eventfd.h>
#include <poll.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace nd::os
{
    static uint8_t* s_guestBase = nullptr;
    static uint64_t s_guestSize = 0;

    static void ReportFault(const char* what, uintptr_t addr)
    {
        if (s_guestBase && addr >= uintptr_t(s_guestBase) && addr < uintptr_t(s_guestBase) + s_guestSize)
        {
            LogFatal("%s at guest address 0x%08X (host %p)", what, uint32_t(addr - uintptr_t(s_guestBase)), (void*)addr);
            nd::DescribeGuestAddress(uint32_t(addr - uintptr_t(s_guestBase)));
        }
        else
            LogFatal("%s at host address %p", what, (void*)addr);
        LogCrashContext();
    }

#ifdef _WIN32
    void* Reserve(size_t size) { return VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS); }

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

    static HANDLE s_physicalSection = nullptr;
    static WriteFaultHandler s_writeFaultHandler = nullptr;
    static thread_local uintptr_t t_faultPc = 0;

    // Placeholder APIs (Windows 10 1803+), loaded at run time so older headers work.
    using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void*, ULONG);
    using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void*, ULONG);

    // Segments in address order: the views and the plain gaps between them.
    struct AliasSeg { uint64_t start, size; bool view; };

    static std::vector<AliasSeg> AliasSegments(uint64_t total, const AliasView* views, int viewCount)
    {
        std::vector<AliasSeg> segs;
        uint64_t cursor = 0;
        for (int i = 0; i < viewCount; i++)
        {
            if (views[i].offset > cursor)
                segs.push_back({ cursor, views[i].offset - cursor, false });
            segs.push_back({ views[i].offset, views[i].size, true });
            cursor = views[i].offset + views[i].size;
        }
        if (cursor < total)
            segs.push_back({ cursor, total - cursor, false });
        return segs;
    }

    // Without placeholders (Wine / Proton, older Windows): find a free range
    // big enough, then map the views and reserve the gaps at fixed addresses in
    // it. Another thread could take part of the range in between, so retry a
    // few times. Views must be 64 KB aligned here.
    static uint8_t* ReserveWithAliasesFixed(uint64_t total, const AliasView* views, int viewCount,
                                            uint64_t physicalSize, const char** failureReason)
    {
        for (int i = 0; i < viewCount; i++)
            if ((views[i].offset | views[i].size) & 0xFFFF)
            {
                *failureReason = "views not 64 KB aligned (fixed-address mapping)";
                return nullptr;
            }
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                            DWORD(physicalSize >> 32), DWORD(physicalSize), nullptr);
        if (!section)
        {
            *failureReason = "CreateFileMapping failed";
            return nullptr;
        }
        std::vector<AliasSeg> segs = AliasSegments(total, views, viewCount);
        for (int attempt = 0; attempt < 16; attempt++)
        {
            auto* base = static_cast<uint8_t*>(VirtualAlloc(nullptr, SIZE_T(total), MEM_RESERVE, PAGE_NOACCESS));
            if (!base)
                break;
            VirtualFree(base, 0, MEM_RELEASE);
            size_t done = 0;
            for (; done < segs.size(); done++)
            {
                const AliasSeg& sg = segs[done];
                void* r = sg.view ? MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, SIZE_T(sg.size), base + sg.start)
                                  : VirtualAlloc(base + sg.start, SIZE_T(sg.size), MEM_RESERVE, PAGE_NOACCESS);
                if (r != base + sg.start)
                {
                    if (r && sg.view) UnmapViewOfFile(r);
                    else if (r) VirtualFree(r, 0, MEM_RELEASE);
                    break;
                }
            }
            if (done == segs.size())
            {
                s_physicalSection = section;
                return base;
            }
            for (size_t i = 0; i < done; i++)
            {
                if (segs[i].view) UnmapViewOfFile(base + segs[i].start);
                else VirtualFree(base + segs[i].start, 0, MEM_RELEASE);
            }
        }
        CloseHandle(section);
        *failureReason = "no free address range for the guest memory (fixed-address mapping)";
        return nullptr;
    }

    uint8_t* ReserveWithAliases(uint64_t total, const AliasView* views, int viewCount, uint64_t physicalSize,
                                const char** failureReason)
    {
        HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        auto va2 = kb ? reinterpret_cast<VirtualAlloc2Fn>(reinterpret_cast<void*>(GetProcAddress(kb, "VirtualAlloc2"))) : nullptr;
        auto mv3 = kb ? reinterpret_cast<MapViewOfFile3Fn>(reinterpret_cast<void*>(GetProcAddress(kb, "MapViewOfFile3"))) : nullptr;
        // ND_NO_PLACEHOLDERS=1 tests the fallback on Windows.
        static const bool noPlaceholders = std::getenv("ND_NO_PLACEHOLDERS") != nullptr;
        if (!va2 || !mv3 || noPlaceholders)
            return ReserveWithAliasesFixed(total, views, viewCount, physicalSize, failureReason);

        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                            DWORD(physicalSize >> 32), DWORD(physicalSize), nullptr);
        if (!section)
        {
            *failureReason = "CreateFileMapping failed";
            return nullptr;
        }

        HANDLE proc = GetCurrentProcess();
        auto* base = static_cast<uint8_t*>(va2(proc, nullptr, SIZE_T(total), MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                               PAGE_NOACCESS, nullptr, 0));
        if (!base)
        {
            // Placeholders exist but don't work (some Wine versions): fall back.
            CloseHandle(section);
            return ReserveWithAliasesFixed(total, views, viewCount, physicalSize, failureReason);
        }

        std::vector<AliasSeg> segs = AliasSegments(total, views, viewCount);

        bool ok = true;
        // Split the placeholder into one placeholder per segment.
        for (size_t i = 0; ok && i + 1 < segs.size(); i++)
            ok = VirtualFree(base + segs[i].start, SIZE_T(segs[i].size), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0;
        if (!ok)
            *failureReason = "splitting the placeholder failed (alignment?)";
        // Replace each placeholder: views map the section, gaps become normal reservations.
        for (size_t i = 0; ok && i < segs.size(); i++)
        {
            void* r = segs[i].view
                ? mv3(section, proc, base + segs[i].start, 0, SIZE_T(segs[i].size), MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)
                : va2(proc, base + segs[i].start, SIZE_T(segs[i].size), MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0);
            if (!r)
            {
                ok = false;
                *failureReason = segs[i].view ? "MapViewOfFile3 failed (alignment?)" : "VirtualAlloc2 replace failed";
            }
        }
        if (ok)
            s_physicalSection = section; // kept for MapPhysicalAgain
        else
            CloseHandle(section);
        if (!ok)
        {
            // Best effort cleanup; the caller may retry with a different layout.
            for (auto& sg : segs)
            {
                if (sg.view) UnmapViewOfFile(base + sg.start);
                VirtualFree(base + sg.start, 0, MEM_RELEASE);
            }
            VirtualFree(base, 0, MEM_RELEASE);
            return ReserveWithAliasesFixed(total, views, viewCount, physicalSize, failureReason);
        }
        return base;
    }

    void Release(uint8_t* base, uint64_t total) { VirtualFree(base, 0, MEM_RELEASE); }

    uint8_t* MapPhysicalAgain(uint64_t size)
    {
        if (!s_physicalSection)
            return nullptr;
        return static_cast<uint8_t*>(MapViewOfFile(s_physicalSection, FILE_MAP_ALL_ACCESS, 0, 0, SIZE_T(size)));
    }
    bool ProtectReadOnly(void* p, size_t size)
    {
        DWORD old;
        return VirtualProtect(p, size, PAGE_READONLY, &old) != 0;
    }
    bool ProtectReadWrite(void* p, size_t size)
    {
        DWORD old;
        return VirtualProtect(p, size, PAGE_READWRITE, &old) != 0;
    }
    void SetWriteFaultHandler(WriteFaultHandler handler) { s_writeFaultHandler = handler; }
    uintptr_t LastFaultPc() { return t_faultPc; }
    uintptr_t ExeOffset(uintptr_t pc)
    {
        HMODULE mod = nullptr;
        if (pc && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                     reinterpret_cast<LPCWSTR>(pc), &mod) &&
            mod == GetModuleHandleW(nullptr))
            return pc - uintptr_t(mod);
        return 0;
    }

    // First in line for every exception: resolves write-watch faults.
    static DiagFaultHandler s_diagFault = nullptr;
    static DiagStepHandler s_diagStep = nullptr;
    static thread_local bool t_diagStepping = false;
    void SetDiagnosticWatch(DiagFaultHandler fault, DiagStepHandler step)
    {
        s_diagStep = step;
        s_diagFault = fault;
    }

    static LONG WINAPI WatchVectoredHandler(PEXCEPTION_POINTERS info)
    {
        auto* rec = info->ExceptionRecord;
        if (rec->ExceptionCode == EXCEPTION_SINGLE_STEP && t_diagStepping)
        {
            t_diagStepping = false;
            if (s_diagStep)
                s_diagStep();
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (auto diag = s_diagFault; diag && rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
            rec->NumberParameters >= 2 && rec->ExceptionInformation[0] <= 1)   // read or write
        {
            int r = diag(uintptr_t(rec->ExceptionInformation[1]), uintptr_t(rec->ExceptionAddress));
            if (r == 1)
            {
                t_diagStepping = true;
                info->ContextRecord->EFlags |= 0x100;   // trap after this one instruction
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            if (r == 2)
                return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2 &&
            rec->ExceptionInformation[0] == 1 && s_writeFaultHandler &&
            (t_faultPc = uintptr_t(rec->ExceptionAddress), s_writeFaultHandler(uintptr_t(rec->ExceptionInformation[1]))))
            return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    bool Commit(void* p, size_t size) { return VirtualAlloc(p, size, MEM_COMMIT, PAGE_READWRITE) != nullptr; }
    void Decommit(void* p, size_t size) { VirtualFree(p, size, MEM_DECOMMIT); }

    struct ThreadStart { ThreadFn fn; void* arg; };
    static DWORD WINAPI ThreadThunk(LPVOID p)
    {
        ThreadStart s = *static_cast<ThreadStart*>(p);
        delete static_cast<ThreadStart*>(p);
        s.fn(s.arg);
        return 0;
    }

    bool StartThread(ThreadFn fn, void* arg, size_t stackSize)
    {
        HANDLE h = CreateThread(nullptr, stackSize, ThreadThunk, new ThreadStart{ fn, arg },
                                STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        if (!h)
            return false;
        CloseHandle(h);
        return true;
    }

    void ExitCurrentThread() { ExitThread(0); }
    uint32_t CurrentHostThreadId() { return GetCurrentThreadId(); }

    struct WakeEvent { HANDLE h; };
    WakeEvent* CreateWakeEvent() { return new WakeEvent{ CreateEventW(nullptr, FALSE, FALSE, nullptr) }; }
    void SignalWake(WakeEvent* e) { SetEvent(e->h); }
    bool WaitWake(WakeEvent* e, uint32_t timeoutUs)
    {
        DWORD ms = timeoutUs / 1000;
        if (!ms && timeoutUs) ms = 1;
        return WaitForSingleObject(e->h, ms) == WAIT_OBJECT_0;
    }
    void RaiseTimerResolution()
    {
        // winmm's timeBeginPeriod, loaded dynamically so nothing else needs linking.
        if (HMODULE m = LoadLibraryW(L"winmm.dll"))
            if (auto fn = reinterpret_cast<UINT(WINAPI*)(UINT)>((void*)GetProcAddress(m, "timeBeginPeriod")))
                fn(1);
    }

    // Called only for exceptions nothing else handled, i.e. real crashes.
    static LONG WINAPI UnhandledFilter(PEXCEPTION_POINTERS info)
    {
        auto* rec = info->ExceptionRecord;
        uintptr_t pc = uintptr_t(rec->ExceptionAddress);
        HMODULE mod = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(pc), &mod);
        char modName[MAX_PATH] = "?";
        if (mod)
            GetModuleFileNameA(mod, modName, MAX_PATH);
        const char* shortName = modName;
        for (const char* c = modName; *c; c++)
            if (*c == '\\' || *c == '/')
                shortName = c + 1;

        switch (rec->ExceptionCode)
        {
        case EXCEPTION_ACCESS_VIOLATION:
            ReportFault(rec->ExceptionInformation[0] == 1 ? "Write access violation" : "Read access violation",
                        uintptr_t(rec->ExceptionInformation[1]));
            break;
        case EXCEPTION_STACK_OVERFLOW:     LogFatal("Host stack overflow"); LogCrashContext(); break;
        case EXCEPTION_ILLEGAL_INSTRUCTION:
        case EXCEPTION_BREAKPOINT:         LogFatal("Trap/breakpoint"); LogCrashContext(); break;
        case EXCEPTION_INT_DIVIDE_BY_ZERO: LogFatal("Integer divide by zero"); LogCrashContext(); break;
        default: LogFatal("Unhandled exception 0x%08lX", rec->ExceptionCode); LogCrashContext(); break;
        }
        LogFatal("  faulting code: %s+0x%llX", shortName,
                 (unsigned long long)(mod ? pc - uintptr_t(mod) : pc));
        LogFlush();
        ShowFatalMessage("NeverDead Recomp crashed.\n\nThe details are at the end of neverdead.log, next to NeverDeadRecomp.exe.");
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void ShowFatalMessage(const char* text)
    {
        if (!GetConsoleWindow() && !std::getenv("CI") && !std::getenv("ND_NO_DIALOGS"))
            MessageBoxA(nullptr, text, "NeverDead Recomp", MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    }

    // The display chosen in neverdead.ini (monitor = \\.\DISPLAYn), else the main one.
    static bool GameDisplay(MONITORINFOEXW& out)
    {
        struct Search { std::wstring want; MONITORINFOEXW found; bool hit; MONITORINFOEXW primary; bool havePrimary; };
        Search s{};
        std::string want = options::Monitor();
        s.want.assign(want.begin(), want.end());
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
            auto* s = reinterpret_cast<Search*>(p);
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (!GetMonitorInfoW(m, &info)) return TRUE;
            if (!s->want.empty() && _wcsicmp(info.szDevice, s->want.c_str()) == 0) { s->found = info; s->hit = true; }
            if (info.dwFlags & MONITORINFOF_PRIMARY) { s->primary = info; s->havePrimary = true; }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&s));
        if (s.hit) { out = s.found; return true; }
        if (s.havePrimary) { out = s.primary; return true; }
        return false;
    }

    int UserLanguageId() { return PRIMARYLANGID(GetUserDefaultUILanguage()); }

    int DisplayRefreshRate()
    {
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        MONITORINFOEXW info{};
        const wchar_t* device = GameDisplay(info) ? info.szDevice : nullptr;
        if (EnumDisplaySettingsW(device, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency >= 30)
            return int(mode.dmDisplayFrequency);
        return 60;
    }

    double DisplayRefreshRateExact()
    {
        MONITORINFOEXW info{};
        if (GameDisplay(info))
        {
            UINT32 pathCount = 0, modeCount = 0;
            if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) == ERROR_SUCCESS && pathCount)
            {
                std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
                std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
                if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) ==
                    ERROR_SUCCESS)
                {
                    for (UINT32 i = 0; i < pathCount; i++)
                    {
                        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
                        name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
                        name.header.size = sizeof(name);
                        name.header.adapterId = paths[i].sourceInfo.adapterId;
                        name.header.id = paths[i].sourceInfo.id;
                        const DISPLAYCONFIG_RATIONAL& r = paths[i].targetInfo.refreshRate;
                        if (DisplayConfigGetDeviceInfo(&name.header) == ERROR_SUCCESS &&
                            _wcsicmp(name.viewGdiDeviceName, info.szDevice) == 0 && r.Denominator && r.Numerator)
                        {
                            double hz = double(r.Numerator) / double(r.Denominator);
                            if (hz >= 30 && hz <= 1000)
                                return hz;
                        }
                    }
                }
            }
        }
        return DisplayRefreshRate();
    }

    bool GameDisplayRect(int& x, int& y, int& width, int& height)
    {
        MONITORINFOEXW info{};
        if (!GameDisplay(info)) return false;
        x = info.rcMonitor.left;
        y = info.rcMonitor.top;
        width = info.rcMonitor.right - info.rcMonitor.left;
        height = info.rcMonitor.bottom - info.rcMonitor.top;
        return width > 0 && height > 0;
    }

    void OpenConsole()
    {
        if (GetConsoleWindow() || !AllocConsole())
            return;
        std::freopen("CONOUT$", "w", stdout);
        std::freopen("CONOUT$", "w", stderr);
    }

    void InstallCrashHandler(uint8_t* guestBase, uint64_t guestSize)
    {
        s_guestBase = guestBase;
        s_guestSize = guestSize;
        SetUnhandledExceptionFilter(UnhandledFilter);
        AddVectoredExceptionHandler(1, WatchVectoredHandler);
    }
#else
    void* Reserve(size_t size)
    {
        void* p = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        return p == MAP_FAILED ? nullptr : p;
    }
    static int s_physicalFd = -1;
    static WriteFaultHandler s_writeFaultHandler = nullptr;

    uint8_t* ReserveWithAliases(uint64_t total, const AliasView* views, int viewCount, uint64_t physicalSize,
                                const char** failureReason)
    {
        int fd = memfd_create("sh-physical", 0);
        if (fd < 0 || ftruncate(fd, off_t(physicalSize)) != 0)
        {
            *failureReason = "memfd_create/ftruncate failed";
            return nullptr;
        }
        auto* base = static_cast<uint8_t*>(Reserve(size_t(total)));
        if (!base)
        {
            close(fd);
            *failureReason = "address space reservation failed";
            return nullptr;
        }
        for (int i = 0; i < viewCount; i++)
        {
            void* r = mmap(base + views[i].offset, size_t(views[i].size), PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_FIXED, fd, 0);
            if (r == MAP_FAILED)
            {
                close(fd);
                munmap(base, size_t(total));
                *failureReason = "mmap of physical view failed";
                return nullptr;
            }
        }
        s_physicalFd = fd; // kept for MapPhysicalAgain
        return base;
    }

    uint8_t* MapPhysicalAgain(uint64_t size)
    {
        if (s_physicalFd < 0)
            return nullptr;
        void* p = mmap(nullptr, size_t(size), PROT_READ | PROT_WRITE, MAP_SHARED, s_physicalFd, 0);
        return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
    }
    bool ProtectReadOnly(void* p, size_t size) { return mprotect(p, size, PROT_READ) == 0; }
    bool ProtectReadWrite(void* p, size_t size) { return mprotect(p, size, PROT_READ | PROT_WRITE) == 0; }
    void SetWriteFaultHandler(WriteFaultHandler handler) { s_writeFaultHandler = handler; }
    uintptr_t LastFaultPc() { return 0; }
    uintptr_t ExeOffset(uintptr_t) { return 0; }

    void Release(uint8_t* base, uint64_t total) { munmap(base, size_t(total)); }

    bool Commit(void* p, size_t size) { return mprotect(p, size, PROT_READ | PROT_WRITE) == 0; }
    void Decommit(void* p, size_t size)
    {
        madvise(p, size, MADV_DONTNEED);
        mprotect(p, size, PROT_NONE);
    }

    struct ThreadStart { ThreadFn fn; void* arg; };
    static void* ThreadThunk(void* p)
    {
        ThreadStart s = *static_cast<ThreadStart*>(p);
        delete static_cast<ThreadStart*>(p);
        s.fn(s.arg);
        return nullptr;
    }

    bool StartThread(ThreadFn fn, void* arg, size_t stackSize)
    {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, stackSize);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t t;
        int r = pthread_create(&t, &attr, ThreadThunk, new ThreadStart{ fn, arg });
        pthread_attr_destroy(&attr);
        return r == 0;
    }

    void ExitCurrentThread() { pthread_exit(nullptr); }
    void ShowFatalMessage(const char*) {}
    void SetDiagnosticWatch(DiagFaultHandler, DiagStepHandler) {}
    void OpenConsole() {}
    int DisplayRefreshRate() { return 60; }
    double DisplayRefreshRateExact() { return 60.0; }
    int UserLanguageId() { return 0; }
    bool GameDisplayRect(int&, int&, int&, int&) { return false; }
    uint32_t CurrentHostThreadId() { return uint32_t(syscall(SYS_gettid)); }

    struct WakeEvent { int fd; };
    WakeEvent* CreateWakeEvent() { return new WakeEvent{ eventfd(0, EFD_NONBLOCK) }; }
    void SignalWake(WakeEvent* e)
    {
        uint64_t one = 1;
        (void)!write(e->fd, &one, sizeof(one));   // async-signal-safe
    }
    bool WaitWake(WakeEvent* e, uint32_t timeoutUs)
    {
        pollfd p{ e->fd, POLLIN, 0 };
        timespec ts{ time_t(timeoutUs / 1000000), long(timeoutUs % 1000000) * 1000 };
        if (ppoll(&p, 1, &ts, nullptr) <= 0)
            return false;
        uint64_t v;
        (void)!read(e->fd, &v, sizeof(v));
        return true;
    }
    void RaiseTimerResolution() {}

    static void SignalHandler(int sig, siginfo_t* info, void*)
    {
        switch (sig)
        {
        case SIGSEGV:
            // Write-watched pages are read-only, so any fault on them is a write.
            if (s_writeFaultHandler && s_writeFaultHandler(uintptr_t(info->si_addr)))
                return;
            ReportFault("Access violation", uintptr_t(info->si_addr));
            break;
        case SIGBUS:  ReportFault("Bus error", uintptr_t(info->si_addr)); break;
        case SIGILL:
        case SIGTRAP: LogFatal("Trap/illegal instruction at host %p", info->si_addr); LogCrashContext(); break;
        case SIGFPE:  LogFatal("Arithmetic fault at host %p", info->si_addr); LogCrashContext(); break;
        }
        signal(sig, SIG_DFL);   // returning re-executes the faulting instruction and terminates
    }

    void InstallCrashHandler(uint8_t* guestBase, uint64_t guestSize)
    {
        s_guestBase = guestBase;
        s_guestSize = guestSize;
        // Faults may be stack overflows, so handle them on an alternate stack.
        static uint8_t altStack[1 << 16];
        stack_t ss{};
        ss.ss_sp = altStack;
        ss.ss_size = sizeof(altStack);
        sigaltstack(&ss, nullptr);
        struct sigaction sa{};
        sa.sa_sigaction = SignalHandler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        for (int sig : { SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE })
            sigaction(sig, &sa, nullptr);
    }
#endif

    void YieldThread() { std::this_thread::yield(); }
    void SleepNs(uint64_t ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }

    uint64_t MonotonicNs()
    {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    uint64_t SystemTimeFileTime()
    {
        // 1601-01-01 -> 1970-01-01 is 11644473600 seconds.
        auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        return uint64_t(ns / 100) + 116444736000000000ull;
    }

    void ExitProcess(int code)
    {
        LogFlush();
        std::_Exit(code);
    }
}

namespace nd::os
{
    bool IsReadable(const void* p, size_t size)
    {
#ifdef _WIN32
        MEMORY_BASIC_INFORMATION mbi;
        auto a = reinterpret_cast<uintptr_t>(p);
        while (size)
        {
            if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
                (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                return false;
            uintptr_t end = uintptr_t(mbi.BaseAddress) + mbi.RegionSize;
            size_t step = end - a < size ? end - a : size;
            a += step;
            size -= step;
        }
        return true;
#else
        (void)p; (void)size;
        return false;
#endif
    }
}

namespace nd::os
{
    std::string ExeDir()
    {
#ifdef _WIN32
        char path[MAX_PATH * 2] = {};
        DWORD n = GetModuleFileNameA(nullptr, path, DWORD(sizeof(path)));
        if (n == 0 || n >= sizeof(path))
            return {};
#else
        char path[4096] = {};
        ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
        if (n <= 0)
            return {};
        path[n] = 0;
#endif
        std::string s(path);
        size_t slash = s.find_last_of("\\/");
        return slash == std::string::npos ? std::string() : s.substr(0, slash + 1);
    }
}
