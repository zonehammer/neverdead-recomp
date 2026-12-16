// Thin platform layer: Windows for the real target, Linux/POSIX for CI and testing.
#pragma once
#include <cstddef>
#include <cstdint>

#include <string>

namespace nd::os
{
    // Address space
    // The folder the running exe is in, with a trailing separator ("" if unknown).
    std::string ExeDir();
    void* Reserve(size_t size);                 // PROT_NONE / MEM_RESERVE

    // Reserves `total` bytes of address space in which every `views[i]` range maps the
    // SAME `physicalSize` bytes of shared memory (offset 0), so writes through one
    // view are visible through the others. Everything else is plain reserved space
    // usable with Commit/Decommit. Returns nullptr on failure.
    struct AliasView { uint64_t offset, size; };
    uint8_t* ReserveWithAliases(uint64_t total, const AliasView* views, int viewCount, uint64_t physicalSize,
                                const char** failureReason);
    void Release(uint8_t* base, uint64_t total);
    // One more mapping of the shared physical memory set up by ReserveWithAliases,
    // anywhere in the address space (never protected; the renderer's own access path).
    uint8_t* MapPhysicalAgain(uint64_t size);
    // Page protection on committed or mapped memory.
    bool ProtectReadOnly(void* p, size_t size);
    bool ProtectReadWrite(void* p, size_t size);

    // Called on a write fault at `hostAddress` before the crash handler; returns true
    // if it made the access valid (the faulting instruction is then retried).
    using WriteFaultHandler = bool (*)(uintptr_t hostAddress);
    void SetWriteFaultHandler(WriteFaultHandler handler);
    // The instruction of the write fault being handled on this thread (diagnostics).
    uintptr_t LastFaultPc();
    // Offset of a code address in the exe (0 if it's elsewhere), for the map.
    uintptr_t ExeOffset(uintptr_t pc);
    // Diagnostic write watchpoints (camscan.cpp), checked before everything else:
    // the fault handler gets the written address and the writing instruction and
    // returns true if the page is one of its own (it unprotects it); the faulting
    // thread then single-steps that one instruction and the step handler
    // re-protects. Windows only.
    // Returns 0: not a diagnostic page; 1: handled, single-step and re-arm;
    // 2: the page was just released - retry the write.
    using DiagFaultHandler = int (*)(uintptr_t hostAddress, uintptr_t pc);
    using DiagStepHandler = void (*)();
    void SetDiagnosticWatch(DiagFaultHandler fault, DiagStepHandler step);
    bool IsReadable(const void* p, size_t size);  // committed and readable (diagnostics)
    bool Commit(void* p, size_t size);          // make read/write, zero-filled when fresh
    void Decommit(void* p, size_t size);        // back to no-access, contents discarded

    // Threads with an explicit host stack size (guest code recurses deeply).
    using ThreadFn = void (*)(void*);
    bool StartThread(ThreadFn fn, void* arg, size_t stackSize);
    [[noreturn]] void ExitCurrentThread();
    void YieldThread();
    void SleepNs(uint64_t ns);
    uint32_t CurrentHostThreadId();

    // Auto-reset wake-up event that can be signalled from a fault handler.
    struct WakeEvent;
    WakeEvent* CreateWakeEvent();
    void SignalWake(WakeEvent* e);
    // Returns true if signalled, false on timeout.
    bool WaitWake(WakeEvent* e, uint32_t timeoutUs);

    // 1 ms scheduler/timer resolution (Windows' default is 15.6 ms, which makes every
    // short sleep in the runtime and the game 15 ms long).
    void RaiseTimerResolution();

    // Time
    uint64_t MonotonicNs();
    uint64_t SystemTimeFileTime();              // 100 ns units since 1601-01-01 UTC

    // Fatal-fault reporting (access violations etc. are translated to guest addresses).
    void InstallCrashHandler(uint8_t* guestBase, uint64_t guestSize);

    [[noreturn]] void ExitProcess(int code);
    // A message box for fatal errors when there is no console to read (the
    // Windows build is a windowed app); no-op elsewhere or with a console.
    void ShowFatalMessage(const char* text);
    // Opens a console window for the log (--console / ND_CONSOLE=1).
    void OpenConsole();
    // Refresh rate of the game's display (options::Monitor, else the main one) in Hz (60 if unknown).
    int DisplayRefreshRate();
    // The same with its fraction (119.88 for a 119.88 Hz mode), or the whole
    // number above if the system doesn't say.
    double DisplayRefreshRateExact();
    // The user's Windows display language, as a primary language id (LANG_*; 0 if unknown).
    int UserLanguageId();
    // The game's display: its desktop rectangle (false if unknown).
    bool GameDisplayRect(int& x, int& y, int& width, int& height);
}
