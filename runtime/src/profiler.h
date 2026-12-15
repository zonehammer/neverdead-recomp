// Sampling profiler (Windows; no-op elsewhere). See profiler.cpp.
#pragma once

namespace nd::profiler
{
    void Start(double seconds);     // 0 = until Toggle()
    void Toggle();                  // F10
    void StartFromEnv();            // ND_PROFILE=<seconds>[,<delay>]
    // CPU time (user + kernel, in 100 ns units) a thread has used so far; 0 if unknown.
    unsigned long long ThreadCpu100ns(unsigned int tid);
}
