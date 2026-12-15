// Stand-in GPU: just enough of the Xenos interface for the game to get past
// graphics initialisation and into its frame loop. Nothing is drawn.
//
// - GPU registers live at 0x7FC80000 (plain memory, see memory.h).
// - A command processor walks the PM4 packets the game submits and performs the
//   bookkeeping ones: register writes (with scratch-register write-back),
//   MEM_WRITE / EVENT_WRITE_SHD / COND_WRITE fences, WAIT_REG_MEM (the CP
//   blocks until the CPU sets a flag), INDIRECT_BUFFER (fetched in full when
//   started, as the hardware does) and INTERRUPT. Everything
//   else (draws, state) is skipped by length. CP_RB_RPTR and the read-pointer
//   write-back then follow CP_RB_WPTR.
// - A 60 Hz vertical-blank interrupt is delivered to the game's graphics
//   interrupt callback (source 0), on a dedicated thread with its own guest stack.
//
// VdSwap fills the 64-dword slot the title reserves for it, and
// VdInitializeScalerCommandBuffer reports the length of the buffer it fills: both
// end up inside the command stream, so getting them wrong desynchronises the CP.
//
// With the renderer (gpu/xenia_bridge.cpp, the default when built in), Xenia's
// command processor executes the ring instead: this file then only forwards the
// Vd* calls and polls the GPU registers the title writes through MMIO.
#include "../game.h"
#include "kernel.h"
#include "module.h"
#include "gpu/renderer.h"
#include "os.h"
#include "threads.h"
#include "options.h"
#include "../profiler.h"
#include "photo.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

using namespace nd;

namespace
{
    constexpr uint32_t kRegCpRbRptr = 0x01C4;
    constexpr uint32_t kRegCpRbWptr = 0x01C5;
    constexpr uint32_t kRegScratchUmsk = 0x01DC;
    constexpr uint32_t kRegScratchAddr = 0x01DD;
    constexpr uint32_t kRegScratchReg0 = 0x0578;

    std::atomic<uint32_t> s_interruptCallback{ 0 }, s_interruptUser{ 0 };
    std::atomic<uint32_t> s_ringBase{ 0 }, s_ringSizeLog2{ 0 }, s_rptrWriteBack{ 0 };
    std::atomic<uint64_t> s_vblanks{ 0 }, s_swaps{ 0 };
    // Swaps the command processor has executed (Xenia's counter_). EVENT_WRITE_SHD
    // reports this; the title uses it as a fence to recycle command and vertex
    // memory, so it must not run ahead of the CP the way VdSwap calls do.
    std::atomic<uint64_t> s_cpSwaps{ 0 };
    // Timing of the CP's work, for the overrun report.
    uint64_t s_lastWaitNs = 0, s_lastWaitEndNs = 0, s_batchStartNs = 0;
    uint32_t s_batchFrom = 0, s_batchTo = 0, s_lastWaitAt = 0, s_curRingPos = 0, s_lastWaitRingPos = 0;
    uint32_t s_lastWaitArgs[4] = {}, s_lastWaitStartV = 0, s_lastWaitEndV = 0;
    std::once_flag s_gpuStarted;

    // Wakes the GPU thread's register mirroring (ring buffer kicks, WAIT_REG_MEM).
    os::WakeEvent* s_kick = os::CreateWakeEvent();

    uint32_t Reg(uint32_t index) { return Ld32(kGpuRegisterBase + index * 4); }
    void SetReg(uint32_t index, uint32_t v) { St32(kGpuRegisterBase + index * 4, v); }

    // Headless vblank period: 60 Hz, or ND_STANDIN_VBLANK_HZ (to check frame caps
    // without a GPU; with the renderer, Xenia's vsync uses the options' rate).
    const uint64_t kVblankNs = []
    {
        const char* v = std::getenv("ND_STANDIN_VBLANK_HZ");
        int hz = v ? std::atoi(v) : 0;
        return uint64_t(1000000000ull / uint64_t(hz >= 10 && hz <= 1000 ? hz : 60));
    }();
    uint64_t s_nextVblank = 0;          // GPU thread only
    PPCContext* s_gpuCtx = nullptr;     // the GPU thread's guest context
    GuestThread* s_gpuThread = nullptr;

    // Runs the title's graphics interrupt callback as if on hardware thread `cpu`
    // (the handler finds per-CPU state through the PCR's current-processor byte).
    void DeliverInterrupt(uint32_t source, uint32_t cpu = 2)
    {
        uint32_t cb = s_interruptCallback.load();
        if (!cb || !s_gpuCtx)
            return;
        PPCContext& ctx = *s_gpuCtx;
        St8(s_gpuThread->pcr + 0x10C, uint8_t(cpu));
        ctx.r1.u64 = s_gpuThread->stackBase - 0x80;
        ctx.r13.u64 = s_gpuThread->pcr;
        ctx.r3.u64 = source;
        ctx.r4.u64 = s_interruptUser.load();
        SetCurrentImport(source == 0 ? "(vblank interrupt)" : "(command processor interrupt)");
        CallGuest(ctx, cb);
    }

    // Xenos endian swap modes (low 2 bits of many GPU addresses).
    uint32_t GpuSwap(uint32_t v, uint32_t endian)
    {
        switch (endian & 3)
        {
        case 1: return ((v & 0x00FF00FF) << 8) | ((v & 0xFF00FF00) >> 8);     // 8-in-16
        case 2: return __builtin_bswap32(v);                                   // 8-in-32
        case 3: return (v << 16) | (v >> 16);                                  // 16-in-32
        default: return v;
        }
    }

    // The GPU reads memory little-endian, then applies the endian mode encoded in the
    // low 2 bits of the address it was given.
    uint32_t GpuLoad(uint32_t guest, uint32_t endian)
    {
        uint32_t raw;
        std::memcpy(&raw, HostPtr(guest), 4);
        return GpuSwap(raw, endian);
    }

    void GpuStore(uint32_t guest, uint32_t value, uint32_t endian)
    {
        uint32_t raw = GpuSwap(value, endian);
        std::memcpy(HostPtr(guest), &raw, 4);
    }

    // GPU (physical) address -> guest address; 0 if unmapped.
    uint32_t GpuAddr(uint32_t a)
    {
        return PhysicalToGuest(a & 0x1FFFFFFF);
    }

    void ServiceVblank(); // keeps vblank interrupts flowing while the CP is blocked

    // Diagnostics: fingerprints of indirect buffers taken when they are first seen in
    // the ring, compared when the CP actually executes them.
    std::unordered_map<uint64_t, uint64_t> s_ibPrint; // (addr<<32|size) -> hash
    uint64_t HashIb(uint32_t guest, uint32_t size)
    {
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < size; i++)
            h = (h ^ Ld32(guest + i * 4)) * 1099511628211ull;
        return h;
    }
    uint32_t s_ringScanPos = 0;   // ring dword index scanned so far (absolute, may exceed size)
    // Always on (cheap): the first dwords of each IB when the scanner first saw it.
    struct IbSeen { uint32_t first[4]; uint64_t ns; uint32_t ringPos; };
    std::unordered_map<uint32_t, IbSeen> s_ibSeen;
    void ScanRingAhead();

    bool Compare(uint32_t func, uint32_t value, uint32_t ref)
    {
        switch (func & 7)
        {
        case 0: return false;
        case 1: return value < ref;
        case 2: return value <= ref;
        case 3: return value == ref;
        case 4: return value != ref;
        case 5: return value >= ref;
        case 6: return value > ref;
        default: return true;
        }
    }

    // ---------------------------------------------------------------------
    // Command processor
    // ---------------------------------------------------------------------
    struct CommandProcessor
    {
        uint32_t packetsSeen[128] = {};
        bool warnedUnmapped = false;

        uint32_t scratchSeen[8] = {};
        // Tiled-rendering predication (SET_BIN_MASK/SELECT): a type-3 packet with
        // bit 0 of its header set only runs if (bin_select & bin_mask) != 0.
        uint64_t binMask = ~0ull, binSelect = ~0ull;
        uint64_t predicatedSkipped = 0;

        void ScratchWriteBack(uint32_t n, uint32_t value)
        {
            scratchSeen[n] = value;
            if (Reg(kRegScratchUmsk) & (1u << n))
            {
                uint32_t mem = GpuAddr(Reg(kRegScratchAddr) + n * 4);
                if (mem)
                    St32(mem, value);
            }
        }

        // The CPU also writes scratch registers directly through MMIO (e.g. to
        // acknowledge a command-processor interrupt). The register file is plain
        // memory here, so notice those writes and perform the hardware's write-back.
        void SyncScratchFromCpu()
        {
            for (uint32_t n = 0; n < 8; n++)
            {
                uint32_t v = Reg(kRegScratchReg0 + n);
                if (v != scratchSeen[n])
                    ScratchWriteBack(n, v);
            }
        }

        void WriteRegister(uint32_t index, uint32_t value)
        {
            if (index >= 0x10000)
                return;
            if ((index == kRegScratchAddr || index == kRegScratchUmsk) && Reg(index) != value)
            {
                static int logged = 0;
                if (logged++ < 20)
                {
                    Log("GPU: %s changed %08X -> %08X (packet at %08X, depth %d, buffer %08X, end +%X)",
                        index == kRegScratchAddr ? "SCRATCH_ADDR" : "SCRATCH_UMSK", Reg(index), value, curPacket,
                        curDepth, curBase, curEnd);
                    for (uint32_t a = curPacket - 32; a < curPacket + 32; a += 16)
                        Log("   %08X: %08X %08X %08X %08X", a, Ld32(a), Ld32(a + 4), Ld32(a + 8), Ld32(a + 12));
                }
            }
            SetReg(index, value);
            if (index >= kRegScratchReg0 && index < kRegScratchReg0 + 8)
                ScratchWriteBack(index - kRegScratchReg0, value);
        }

        // Reads command dwords (big-endian). The ring is read from guest memory as it
        // is executed (with wrap); indirect buffers are read from a copy taken when the
        // CP starts them, like the hardware's IB prefetch. The title relies on that:
        // once a buffer has started (signalled through a scratch register), it reuses
        // the buffer's tail for the next submission.
        struct Reader
        {
            uint32_t base, sizeDwords, pos; // pos in dwords; base = guest address (for logs)
            const uint32_t* copy = nullptr; // raw big-endian dwords, or null for live memory
            uint32_t copySize = 0;
            uint32_t Read()
            {
                uint32_t v;
                if (copy)
                    v = pos < copySize ? __builtin_bswap32(copy[pos]) : 0x80000000u; // type-2 no-op past the end
                else
                    v = Ld32(base + (pos % sizeDwords) * 4);
                pos++;
                return v;
            }
            uint32_t Peek(uint32_t at) const
            {
                if (copy)
                    return at < copySize ? __builtin_bswap32(copy[at]) : 0;
                return Ld32(base + (at % sizeDwords) * 4);
            }
        };

        uint32_t overruns = 0;
        uint32_t snap[0x4000] = {};
        uint32_t snapAddr = 0, snapSize = 0;
        uint64_t snapNs = 0;

        uint32_t curPacket = 0, curBase = 0, curStart = 0, curEnd = 0;
        int curDepth = 0;

        struct Hist { uint32_t addr, header; int depth; };
        Hist hist[16] = {};
        uint32_t histN = 0;
        bool dumped = false;
        struct IbHist { uint32_t from, guest, size; int depth; };
        IbHist ibHist[8] = {};
        uint32_t ibHistN = 0;

        void Execute(Reader& r, uint32_t endPos, int depth)
        {
            while (r.pos < endPos)
            {
                curPacket = r.base + (r.pos % r.sizeDwords) * 4;
                if (depth == 0)
                    s_curRingPos = r.pos;
                curBase = r.base; curEnd = endPos; curDepth = depth;
                uint32_t header = r.Read();
                switch (header >> 30)
                {
                case 0: // type 0: register writes
                {
                    uint32_t count = ((header >> 16) & 0x3FFF) + 1;
                    uint32_t base = header & 0x7FFF;
                    bool sameReg = (header >> 15) & 1;
                    for (uint32_t i = 0; i < count; i++)
                        WriteRegister(sameReg ? base : base + i, r.Read());
                    break;
                }
                case 1: // type 1: two registers
                {
                    uint32_t a = r.Read(), b = r.Read();
                    WriteRegister(header & 0x7FF, a);
                    WriteRegister((header >> 11) & 0x7FF, b);
                    break;
                }
                case 2: // type 2: no-op
                    break;
                case 3:
                    ExecuteType3(r, header, depth);
                    break;
                }
            }
            if (r.pos > endPos && overruns++ < 5)
            {
                Log("GPU: a packet ran %u dwords past the end of its %s (depth %d)", r.pos - endPos,
                    depth ? "indirect buffer" : "ring segment", depth);
                if (overruns == 1)
                {
                    uint64_t now = os::MonotonicNs();
                    Log("GPU: batch ring %X..%X started %.2f ms ago; last blocking WAIT at %08X lasted %.2f ms, ended %.2f ms ago",
                        s_batchFrom, s_batchTo, (now - s_batchStartNs) / 1e6, s_lastWaitAt, s_lastWaitNs / 1e6,
                        s_lastWaitEndNs ? (now - s_lastWaitEndNs) / 1e6 : -1.0);
                    Log("GPU: that WAIT was called from ring +%X: info %08X poll %08X ref %08X mask %08X, value %08X -> %08X; this IB from ring +%X",
                        s_lastWaitRingPos, s_lastWaitArgs[0], s_lastWaitArgs[1], s_lastWaitArgs[2], s_lastWaitArgs[3],
                        s_lastWaitStartV, s_lastWaitEndV, s_curRingPos);
                    if (auto it = s_ibSeen.find(r.base); it != s_ibSeen.end())
                        Log("GPU: this buffer was seen in the ring at +%X %.2f ms ago; it began %08X %08X %08X %08X then",
                            it->second.ringPos, (now - it->second.ns) / 1e6, it->second.first[0], it->second.first[1],
                            it->second.first[2], it->second.first[3]);
                    else
                        Log("GPU: this buffer was not seen by the ring scanner beforehand");
                    Log("GPU: buffer %08X (%u dwords); last packets (guest address, header, depth):", r.base, endPos);
                    for (uint32_t i = histN > 16 ? histN - 16 : 0; i < histN; i++)
                        Log("   %08X  %08X  d%d", hist[i % 16].addr, hist[i % 16].header, hist[i % 16].depth);
                    Log("GPU: last indirect buffers (from, start, dwords, depth):");
                    for (uint32_t i = ibHistN > 8 ? ibHistN - 8 : 0; i < ibHistN; i++)
                        Log("   %08X -> %08X  %5u  d%d", ibHist[i % 8].from, ibHist[i % 8].guest, ibHist[i % 8].size, ibHist[i % 8].depth);
                    for (uint32_t k = 0; k < 24 && k < endPos; k += 4)
                        Log("   +%03X: %08X %08X %08X %08X", k, r.Peek(k), r.Peek(k + 1), r.Peek(k + 2), r.Peek(k + 3));
                }
                if (depth && std::getenv("ND_GPU_TRACE"))
                {
                    // Re-walk the buffer printing each packet header.
                    Reader w{ r.base, r.sizeDwords, 0, r.copy, r.copySize };
                    Log("GPU TRACE: buffer at %08X, %u dwords:", r.base, endPos);
                    while (w.pos < endPos)
                    {
                        uint32_t at = w.pos, h = w.Read(), n;
                        switch (h >> 30)
                        {
                        case 0: n = ((h >> 16) & 0x3FFF) + 1; break;
                        case 1: n = 2; break;
                        case 2: n = 0; break;
                        default: n = ((h >> 16) & 0x3FFF) + 1; break;
                        }
                        char words[200] = "";
                        for (uint32_t k = 0; k < n && k < 6; k++)
                            std::snprintf(words + strlen(words), sizeof(words) - strlen(words), " %08X", r.Peek(at + 1 + k));
                        Log("   +%04X %08X type%u op%02X n=%u:%s", at, h, h >> 30, (h >> 8) & 0x7F, n, words);
                        w.pos += n;
                    }
                }
            }
        }


        void ExecuteType3(Reader& r, uint32_t header, int depth)
        {
            uint32_t opcode = (header >> 8) & 0x7F;
            uint32_t count = ((header >> 16) & 0x3FFF) + 1;
            uint32_t start = r.pos;
            hist[histN++ % 16] = { r.base + ((start - 1) % r.sizeDwords) * 4, header, depth };
            if (!dumped && count > 4096 && std::getenv("ND_GPU_TRACE"))
            {
                dumped = true;
                Log("GPU TRACE: suspicious packet; last packets (guest address, header, depth):");
                for (uint32_t i = histN > 16 ? histN - 16 : 0; i < histN; i++)
                    Log("   %08X  %08X  d%d", hist[i % 16].addr, hist[i % 16].header, hist[i % 16].depth);
                Log("GPU TRACE: last indirect buffers (from, start, dwords, end, depth); reader base %08X pos %u size %u:",
                    r.base, start, r.sizeDwords);
                for (uint32_t i = ibHistN > 8 ? ibHistN - 8 : 0; i < ibHistN; i++)
                    Log("   %08X -> %08X  %5u  %08X  d%d", ibHist[i % 8].from, ibHist[i % 8].guest, ibHist[i % 8].size,
                        ibHist[i % 8].guest + ibHist[i % 8].size * 4, ibHist[i % 8].depth);
            }
            if (packetsSeen[opcode]++ == 0)
                Log("GPU: first PM4 packet 0x%02X (%u dwords)", opcode, count);

            if ((header & 1) && ((binSelect & binMask) == 0 || opcode == 0x64))
            {
                if (predicatedSkipped++ == 0)
                    Log("GPU: skipping predicated packets whose bin is not selected (first: 0x%02X)", opcode);
                r.pos = start + count;
                return;
            }

            switch (opcode)
            {
            case 0x3F: // INDIRECT_BUFFER
            case 0x37: // INDIRECT_BUFFER_PFD
            {
                uint32_t addr = r.Read(), rawSize = r.Read(), size = rawSize & 0xFFFFF;
                uint32_t guest = GpuAddr(addr);
                static int ibLogged = 0;
                ibHist[ibHistN++ % 8] = { r.base + ((start - 1) % r.sizeDwords) * 4, guest, size, depth };
                if (std::getenv("ND_GPU_TRACE") && ibLogged++ < 0)
                    Log("GPU TRACE: IB from %08X: addr %08X -> %08X, raw size %08X (%u dwords, ends %08X), depth %d",
                        r.base + ((start - 1) % r.sizeDwords) * 4, addr, guest, rawSize, size, guest + size * 4, depth);
                if (guest && depth == 0 && std::getenv("ND_GPU_TRACE"))
                {
                    auto it = s_ibPrint.find((uint64_t(guest) << 32) | size);
                    if (it != s_ibPrint.end())
                    {
                        if (it->second != HashIb(guest, size))
                        {
                            static int warned = 0;
                            if (warned++ < 10)
                                Log("GPU TRACE: IB %08X (%u dwords) was OVERWRITTEN between submission and execution", guest, size);
                        }
                        s_ibPrint.erase(it);
                    }
                }
                if (guest && depth < 4)
                {
                    if (depth == 0 && std::getenv("ND_GPU_TRACE"))
                    {
                        snapAddr = guest;
                        snapSize = std::min<uint32_t>(size + 64, 0x4000);
                        snapNs = os::MonotonicNs();
                        for (uint32_t i = 0; i < snapSize; i++)
                            snap[i] = Ld32(guest + i * 4);
                    }
                    std::vector<uint32_t> fetched;
                    if (std::getenv("ND_GPU_PREFETCH"))
                    {
                        fetched.resize(size);
                        std::memcpy(fetched.data(), HostPtr(guest), size_t(size) * 4);
                    }
                    Reader ib{ guest, 0xFFFFFFFF, 0, fetched.empty() ? nullptr : fetched.data(), size };
                    Execute(ib, size, depth + 1);
                }
                else if (!guest && !warnedUnmapped)
                {
                    warnedUnmapped = true;
                    Log("GPU: indirect buffer at unmapped GPU address 0x%08X", addr);
                }
                break;
            }
            case 0x3D: // MEM_WRITE: address, then values
            {
                uint32_t raw = r.Read(), addr = raw & ~3u;
                for (uint32_t i = 1; i < count; i++)
                {
                    uint32_t v = r.Read();
                    if (uint32_t g = GpuAddr(addr + (i - 1) * 4))
                        GpuStore(g, v, raw & 3);
                }
                break;
            }
            case 0x58: // EVENT_WRITE_SHD: initiator, address, value
            {
                uint32_t initiator = r.Read(), addr = r.Read(), value = r.Read();
                uint32_t data = (initiator >> 31) & 1 ? uint32_t(s_cpSwaps.load()) : value;
                if (uint32_t g = GpuAddr(addr & ~3u))
                    GpuStore(g, data, addr & 3);
                break;
            }
            case 0x5B: // EVENT_WRITE_ZPD: occlusion query begin / end. At the end (D3D
            {          // marks the report 0xFFFFFEED) answer a fixed count, as Xenia does.
                r.Read();
                uint32_t report = Reg(0x2325);   // RB_SAMPLE_COUNT_ADDR
                if (uint32_t g = report ? GpuAddr(report & ~3u) : 0)
                {
                    auto* p = reinterpret_cast<uint32_t*>(HostPtr(g));
                    const uint32_t kDone = 0xEDFEFFFFu;   // 0xFFFFFEED as stored by D3D
                    bool end = (p[4] == kDone && p[5] == kDone) || (p[2] == kDone && p[3] == kDone);
                    std::memset(p, 0, 32);
                    if (end)
                        p[0] = p[4] = 1000;   // Total_A, ZPass_A (Xenia's layout and byte order)
                }
                break;
            }
            case 0x45: // COND_WRITE: poll info, poll addr/reg, ref, mask, write addr/reg, value
            {
                uint32_t info = r.Read(), pollAddr = r.Read(), ref = r.Read(), mask = r.Read();
                uint32_t writeAddr = r.Read(), value = r.Read();
                uint32_t pollMem = (info & 0x10) ? GpuAddr(pollAddr & ~3u) : 0;
                uint32_t cur = (info & 0x10) ? (pollMem ? GpuLoad(pollMem, pollAddr & 3) : 0) : Reg(pollAddr & 0xFFFF);
                bool ok = Compare(info, cur & mask, ref);
                if (ok)
                {
                    if (info & 0x100) { if (uint32_t g = GpuAddr(writeAddr & ~3u)) GpuStore(g, value, writeAddr & 3); }
                    else WriteRegister(writeAddr & 0xFFFF, value);
                }
                break;
            }
            case 0x3C: // WAIT_REG_MEM: info, poll addr/reg, ref, mask, interval
            {
                uint32_t info = r.Read(), poll = r.Read(), ref = r.Read(), mask = r.Read();
                r.Read();
                uint32_t mem = (info & 0x10) ? GpuAddr(poll & ~3u) : 0;
                if ((info & 0x10) && !mem)
                    break;
                uint64_t startNs = os::MonotonicNs();
                bool warned = false;
                static int traced = 0;
                bool trace = std::getenv("ND_GPU_TRACE") && traced < 400;
                uint32_t dev = s_interruptUser.load();
                uint32_t here = r.base + (start - 1) * 4;
                uint32_t v0 = (info & 0x10) ? GpuLoad(mem, poll & 3) : Reg(poll & 0xFFFF);
                if (trace && !Compare(info, v0 & mask, ref))
                {
                    traced++;
                    Log("GPU TRACE: WAIT at %08X (+%04X of %08X) for %08X==%08X blocks; CPU write ptr %08X",
                        here, start - 1, r.base, (info & 0x10) ? mem : poll, ref, dev ? Ld32(dev + 48) : 0);
                }
                for (;;)
                {
                    uint32_t v = (info & 0x10) ? GpuLoad(mem, poll & 3) : Reg(poll & 0xFFFF);
                    if (Compare(info, v & mask, ref))
                    {
                        if (!Compare(info, v0 & mask, ref))
                        {
                            s_lastWaitEndNs = os::MonotonicNs();
                            s_lastWaitNs = s_lastWaitEndNs - startNs;
                            s_lastWaitAt = here;
                            s_lastWaitRingPos = s_curRingPos;
                            s_lastWaitArgs[0] = info; s_lastWaitArgs[1] = poll; s_lastWaitArgs[2] = ref; s_lastWaitArgs[3] = mask;
                            s_lastWaitStartV = v0; s_lastWaitEndV = v;
                        }
                        if (trace && !Compare(info, v0 & mask, ref))
                            Log("GPU TRACE: WAIT at %08X released after %.1f ms; CPU write ptr %08X; packet now %08X %08X %08X %08X %08X %08X | %08X %08X",
                                here, double(os::MonotonicNs() - startNs) / 1e6, dev ? Ld32(dev + 48) : 0,
                                Ld32(here), Ld32(here + 4), Ld32(here + 8), Ld32(here + 12), Ld32(here + 16), Ld32(here + 20),
                                Ld32(here + 24), Ld32(here + 28));
                        break;
                    }
                    if (!warned && os::MonotonicNs() - startNs > 5000000000ull)
                    {
                        warned = true;
                        Log("GPU: WAIT_REG_MEM still waiting after 5 s for %s %08X & %08X %s %08X (now %08X)",
                            (info & 0x10) ? "memory" : "register", (info & 0x10) ? mem : (poll & 0xFFFF), mask,
                            (const char*[]){ "never", "<", "<=", "==", "!=", ">=", ">", "always" }[info & 7], ref, v & mask);
                        if (r.copy)
                        {
                            Log("GPU TRACE: fetched buffer %08X (%u dwords), stuck at +%04X; packets:", r.base, r.copySize, start - 1);
                            for (uint32_t at = 0; at < r.copySize;)
                            {
                                uint32_t h = r.Peek(at), n = (h >> 30) == 1 ? 2 : (h >> 30) == 2 ? 0 : ((h >> 16) & 0x3FFF) + 1;
                                char words[160] = "";
                                for (uint32_t k = 0; k < n && k < 5; k++)
                                    std::snprintf(words + strlen(words), sizeof(words) - strlen(words), " %08X", r.Peek(at + 1 + k));
                                Log("   %s+%04X %08X%s", at == start - 1 ? ">" : " ", at, h, words);
                                at += 1 + n;
                            }
                        }
                        if (snapSize)
                        {
                            Log("GPU TRACE: buffer %08X (%u dwords) changed since the GPU entered it %.3f s ago:",
                                snapAddr, snapSize - 64, double(os::MonotonicNs() - snapNs) / 1e9);
                            int shown = 0;
                            for (uint32_t i = 0; i < snapSize && shown < 40; i++)
                            {
                                uint32_t now = Ld32(snapAddr + i * 4);
                                if (now != snap[i])
                                {
                                    Log("   +%04X (%08X): %08X -> %08X", i, snapAddr + i * 4, snap[i], now);
                                    shown++;
                                }
                            }
                        }
                        {
                            uint32_t from = hist[(histN - 6) % 16].addr;
                            for (uint32_t a = from; a < hist[(histN - 1) % 16].addr + 0x18; a += 16)
                                Log("   raw %08X: %08X %08X %08X %08X", a, Ld32(a), Ld32(a + 4), Ld32(a + 8), Ld32(a + 12));
                        }
                        for (uint32_t i = histN > 16 ? histN - 16 : 0; i < histN; i++)
                        {
                            uint32_t a = hist[i % 16].addr, h = hist[i % 16].header;
                            Log("   %08X  %08X  d%d  args %08X %08X %08X %08X", a, h, hist[i % 16].depth,
                                Ld32(a + 4), Ld32(a + 8), Ld32(a + 12), Ld32(a + 16));
                        }
                    }
                    ServiceVblank();
                    SyncScratchFromCpu();
                    ScanRingAhead();
                    os::SleepNs(50000);
                }
                break;
            }
            case 0x21: // REG_RMW: reg, and mask, or mask
            {
                uint32_t reg = r.Read() & 0x1FFF, andMask = r.Read(), orMask = r.Read();
                WriteRegister(reg, (Reg(reg) & andMask) | orMask);
                break;
            }
            case 0x54: // INTERRUPT: one command-processor interrupt per CPU in the mask
            {
                uint32_t mask = r.Read();
                for (uint32_t cpu = 0; cpu < 6; cpu++)
                    if (mask & (1u << cpu))
                        DeliverInterrupt(1, cpu);
                break;
            }
            case 0x60: binMask = (binMask & 0xFFFFFFFF00000000ull) | r.Read(); break;                 // SET_BIN_MASK_LO
            case 0x61: binMask = (binMask & 0xFFFFFFFFull) | (uint64_t(r.Read()) << 32); break;        // SET_BIN_MASK_HI
            case 0x62: binSelect = (binSelect & 0xFFFFFFFF00000000ull) | r.Read(); break;             // SET_BIN_SELECT_LO
            case 0x63: binSelect = (binSelect & 0xFFFFFFFFull) | (uint64_t(r.Read()) << 32); break;    // SET_BIN_SELECT_HI
            case 0x50: { uint64_t hi = r.Read(); binMask = (hi << 32) | r.Read(); break; }             // SET_BIN_MASK
            case 0x51: { uint64_t hi = r.Read(); binSelect = (hi << 32) | r.Read(); break; }           // SET_BIN_SELECT
            case 0x64: // XE_SWAP (written by VdSwap): 'SWAP', front buffer, width, height
                if (count >= 1 && r.Peek(start) == 0x53574150)
                    s_cpSwaps++;
                break;
            default:
                break;  // draws, state, waits: skipped
            }
            r.pos = start + count; // always honour the packet length
        }
    };

    CommandProcessor s_cp;

    void GpuThreadMain(void*)
    {
        PPCContext& ctx = AdoptHostThread(0x40000);
        s_gpuCtx = &ctx;
        s_gpuThread = CurrentThread();
        SetThreadName(0xFFFFFFFF, "GPU (stand-in)");
        Log("GPU stand-in started (guest thread %u): PM4 bookkeeping + 60 Hz vblank", s_gpuThread->id);

        // Display-controller registers the title reads (values as reported by Xenia).
        SetReg(0x1951, 1);            // D1MODE_VBLANK_STATUS: vblank interrupt pending/enabled
        SetReg(0x1961, (GuestVideoWidth() << 16) | 720);   // D1MODE_VIEWPORT_SIZE: 1280x720 (or wider)
        SetReg(0x0F00, 0x08100748);   // RB_EDRAM_TIMING
        SetReg(0x0F01, 0x0000200E);   // RB_BC_CONTROL

        if (renderer::Running())
        {
            // Xenia's command processor and vsync threads do the real work. MMIO is
            // plain memory, so pass the title's register writes on: CP_RB_WPTR kicks
            // the CP, the rest (scratch registers, ...) go into its register file.
            constexpr uint32_t kMirror = 0x2000;
            std::vector<uint32_t> seen(kMirror);
            for (uint32_t i = 0; i < kMirror; i++)
                seen[i] = Reg(i);
            // A write to the register page holding CP_RB_WPTR wakes this thread at
            // once (write trap); otherwise it looks every millisecond. Polling alone
            // made every ring buffer kick wait for the next poll, and the game blocks
            // on GPU fences several times a frame.
            SetMmioWriteTrap(kGpuRegisterBase + kRegCpRbWptr * 4, [] { os::SignalWake(s_kick); });
            for (;;)
            {
                os::WaitWake(s_kick, 1000);
                // Registers the title polls; written with the trap disarmed, then
                // re-armed before reading so no title write is missed.
                ArmMmioWriteTrap(false);
                SetReg(0x1951, 1);
                SetReg(0x194C, 0x000002D0);
                SetReg(kRegCpRbRptr, renderer::ReadRegister(kRegCpRbRptr));
                ArmMmioWriteTrap(true);
                uint32_t wptr = Reg(kRegCpRbWptr);
                if (wptr != seen[kRegCpRbWptr])
                {
                    seen[kRegCpRbWptr] = wptr;
                    FlushHotPages();   // hot pages the title changed before this kick
                    renderer::UpdateWritePointer(wptr);
                }
                for (uint32_t i = 0; i < kMirror; i++)
                {
                    if (i == kRegCpRbWptr || i == kRegCpRbRptr || i == 0x1951 || i == 0x194C)
                        continue;
                    uint32_t v = Reg(i);
                    if (v != seen[i])
                    {
                        seen[i] = v;
                        renderer::WriteRegister(i, v);
                    }
                }
            }
        }

        s_nextVblank = os::MonotonicNs() + kVblankNs;
        uint32_t rptr = 0;
        uint32_t reported = 0;

        for (;;)
        {
            os::SleepNs(500000);

            s_cp.SyncScratchFromCpu();

            // Command processor: execute everything up to the write pointer.
            uint32_t wptr = Reg(kRegCpRbWptr);
            uint32_t ring = s_ringBase.load() ? GpuAddr(s_ringBase.load()) : 0;
            if (ring && wptr != rptr)
            {
                uint32_t sizeDwords = (1u << (s_ringSizeLog2.load() + 3)) / 4;
                CommandProcessor::Reader rd{ ring, sizeDwords, rptr };
                uint32_t end = wptr;
                if (end < rptr)
                    end += sizeDwords;      // wrapped
                s_batchStartNs = os::MonotonicNs();
                s_batchFrom = rptr;
                s_batchTo = wptr;
                s_cp.Execute(rd, end, 0);
                rptr = wptr;
                // Anything the scanner had not reached is executed now: forget stale entries.
                s_ringScanPos = rptr;
                if (s_ibSeen.size() > 4096)
                    s_ibSeen.clear();
                SetReg(kRegCpRbRptr, rptr);
                if (uint32_t wb = s_rptrWriteBack.load())
                    if (uint32_t g = GpuAddr(wb))
                        St32(g, rptr);
                if (reported < 3)
                {
                    reported++;
                    Log("GPU: executed ring up to 0x%X", wptr);
                }
            }

            ServiceVblank();
        }
    }

    void ScanRingAhead()
    {
        uint32_t ring = s_ringBase.load() ? GpuAddr(s_ringBase.load()) : 0;
        if (!ring)
            return;
        uint32_t sizeDwords = (1u << (s_ringSizeLog2.load() + 3)) / 4;
        uint32_t wptr = Reg(kRegCpRbWptr);
        uint32_t pos = s_ringScanPos % sizeDwords;
        int guard = 0;
        while (pos != wptr && guard++ < 4096)
        {
            uint32_t h = Ld32(ring + pos * 4);
            uint32_t n = (h >> 30) == 1 ? 2 : (h >> 30) == 2 ? 0 : ((h >> 16) & 0x3FFF) + 1;
            if ((h >> 30) == 3 && (((h >> 8) & 0x7F) == 0x3F || ((h >> 8) & 0x7F) == 0x37))
            {
                uint32_t addr = Ld32(ring + ((pos + 1) % sizeDwords) * 4), size = Ld32(ring + ((pos + 2) % sizeDwords) * 4) & 0xFFFFF;
                if (uint32_t g = GpuAddr(addr))
                {
                    if (std::getenv("ND_GPU_TRACE"))
                        s_ibPrint.emplace((uint64_t(g) << 32) | size, HashIb(g, size));
                    s_ibSeen[g] = { { Ld32(g), Ld32(g + 4), Ld32(g + 8), Ld32(g + 12) }, os::MonotonicNs(), pos };
                }
            }
            pos = (pos + 1 + n) % sizeDwords;
        }
        s_ringScanPos = pos;
    }

    void ServiceVblank()
    {
        uint64_t now = os::MonotonicNs();
        if (now < s_nextVblank)
            return;
        s_nextVblank += kVblankNs;
        if (now > s_nextVblank + kVblankNs * 4)
            s_nextVblank = now + kVblankNs; // don't try to catch up after a stall
        uint64_t n = ++s_vblanks;
        // Hardware raises D1MODE_VBLANK_STATUS on every vblank; the title's handler
        // only acts when it is set and acknowledges it, so set it again each time.
        SetReg(0x1951, Reg(0x1951) | 1);
        if (s_interruptCallback.load())
        {
            DeliverInterrupt(0);
            if (n == 1 || n == 60 || (n % 3600) == 0)
                Log("GPU: vblank %llu delivered (%llu frames presented so far)",
                    (unsigned long long)n, (unsigned long long)s_swaps.load());
        }
    }

    void EnsureGpu()
    {
        std::call_once(s_gpuStarted, [] {
            if (renderer::Enabled())
                renderer::Start(g_mem.base, g_module.titleId);
            if (!os::StartThread(GpuThreadMain, nullptr, 16 << 20))
                LogFatal("Could not start the GPU thread");
        });
    }
}

// VdSetGraphicsInterruptCallback(callback, user_data)
GUEST_IMPORT(VdSetGraphicsInterruptCallback)
{
    s_interruptCallback = Arg(ctx, 0);
    s_interruptUser = Arg(ctx, 1);
    Log("VdSetGraphicsInterruptCallback(0x%08X, 0x%08X)", Arg(ctx, 0), Arg(ctx, 1));
    EnsureGpu();
    renderer::SetInterruptCallback(Arg(ctx, 0), Arg(ctx, 1));
}

// VdInitializeRingBuffer(physical_address, size_log2)
GUEST_IMPORT(VdInitializeRingBuffer)
{
    s_ringBase = Arg(ctx, 0);
    s_ringSizeLog2 = Arg(ctx, 1);
    Log("VdInitializeRingBuffer(0x%08X -> guest 0x%08X, %u bytes)", Arg(ctx, 0), PhysicalToGuest(Arg(ctx, 0)),
        1u << (Arg(ctx, 1) + 3));
    EnsureGpu();
    renderer::InitializeRingBuffer(Arg(ctx, 0), Arg(ctx, 1));
}

// VdEnableRingBufferRPtrWriteBack(physical_address, block_size_log2)
GUEST_IMPORT(VdEnableRingBufferRPtrWriteBack)
{
    s_rptrWriteBack = Arg(ctx, 0);
    Log("VdEnableRingBufferRPtrWriteBack(0x%08X -> guest 0x%08X)", Arg(ctx, 0), PhysicalToGuest(Arg(ctx, 0)));
    EnsureGpu();
    renderer::EnableReadPointerWriteBack(Arg(ctx, 0), Arg(ctx, 1));
}

GUEST_IMPORT(VdSetSystemCommandBufferGpuIdentifierAddress)
{
    Log("VdSetSystemCommandBufferGpuIdentifierAddress(0x%08X)", Arg(ctx, 0));
}

// VdSwap(buffer, fetch, unk2, unk3, unk4, frontbuffer*, format*, color_space*, width*, height*)
// The title reserves 64 dwords in its command buffer at `buffer` for the swap
// commands: an XE_SWAP packet { 'SWAP', front buffer, width, height, the front
// buffer's texture fetch constant (address made physical) } then type-2 no-ops.
// (Xenia writes the fetch constant into fetch constant 0 instead, which clobbers
// textures the title keeps bound there; the patched XE_SWAP handler restores it.)
constexpr uint32_t kPm4XeSwap = 0x64;

// Every 10 s: the frame rate the game actually reached, its slowest frame and
// how many frames took longer than the target, so a slow stretch shows up in
// neverdead.log (on any PC) without an overlay.
#if GAME_FNC
namespace nd::fnc { void FrameTick(); }
#endif

#if GAME_FR || GAME_SH
namespace nd::prompts { void OnFrame(); }
#endif

namespace
{
    std::atomic<uint64_t> s_frontSize{ 0 };   // the last VdSwap's front buffer: width << 32 | height
}
namespace nd
{
    bool FrontBufferSize(uint32_t& width, uint32_t& height)
    {
        uint64_t v = s_frontSize.load(std::memory_order_relaxed);
        width = uint32_t(v >> 32);
        height = uint32_t(v);
        return width && height;
    }
}

#if GAME_SH || GAME_ND
namespace nd::game { void OnFramePresented(); }
#endif

static void NotePerformance()
{
#if GAME_FR || GAME_SH
    nd::prompts::OnFrame();   // button icons follow the input device
#endif
#if GAME_FNC
    nd::fnc::FrameTick();
#endif
#if GAME_SH || GAME_ND
    nd::game::OnFramePresented();   // nd_fps.cpp: real frame time as the game's step
#endif
    using clock = std::chrono::steady_clock;
    {
        // UI vblank A/B test (F1): 20 s with the UI tick thread sleeping on a
        // timer, 20 s with the driver's vblank wait, and so on.
        static const uint32_t mainTid = os::CurrentHostThreadId();
        static clock::time_point phaseStart;
        static bool phaseSleep = false;
        static uint32_t phaseFrames = 0;
        static unsigned long long mainCpu0 = 0, uiCpu0 = 0;
        clock::time_point t = clock::now();
        auto beginPhase = [&](bool sleep) {
            phaseSleep = sleep;
            nd::renderer::SetUiVblankSleep(sleep);
            phaseStart = t;
            phaseFrames = 0;
            mainCpu0 = nd::profiler::ThreadCpu100ns(mainTid);
            uiCpu0 = nd::profiler::ThreadCpu100ns(nd::renderer::UiVblankThreadId());
        };
        if (nd::renderer::UiVblankTest())
        {
            if (phaseStart == clock::time_point())
                beginPhase(true);
            else
            {
                phaseFrames++;
                double s = std::chrono::duration<double>(t - phaseStart).count();
                if (s >= 20.0)
                {
                    unsigned long long mainCpu = nd::profiler::ThreadCpu100ns(mainTid);
                    unsigned long long uiCpu = nd::profiler::ThreadCpu100ns(nd::renderer::UiVblankThreadId());
                    Log("UI vblank test: %s for %.0f s: %.1f fps, main thread %.0f%% of a core, UI vblank thread %.0f%%",
                        phaseSleep ? "timer (sleeping)" : "driver vblank wait", s, phaseFrames / s,
                        double(mainCpu - mainCpu0) / 1e5 / s, double(uiCpu - uiCpu0) / 1e5 / s);
                    beginPhase(!phaseSleep);
                }
            }
        }
        else if (phaseStart != clock::time_point())
        {
            nd::renderer::SetUiVblankSleep(false);
            phaseStart = clock::time_point();
        }
    }
    static clock::time_point start, last;
    static uint32_t frames = 0, over = 0;
    static double worst = 0;
    clock::time_point now = clock::now();
    if (frames == 0 && start == clock::time_point())
    {
        start = last = now;
        frames = 1;
        return;
    }
    double ms = std::chrono::duration<double, std::milli>(now - last).count();
    last = now;
    frames++;
    int fps = nd::options::Fps();
    double target = 1000.0 / (fps > 0 ? fps : 60);
    if (ms > target * 1.5)
        over++;
    if (ms > worst)
        worst = ms;
    double span = std::chrono::duration<double>(now - start).count();
    if (span >= 10.0)
    {
        static uint32_t earlyBefore = 0;
        uint32_t early = nd::renderer::EarlyVblanks();
        Log("Performance: %.0f fps average (target %d), slowest frame %.1f ms, %u of %u frames late, %u sent early",
            (frames - 1) / span, fps, worst, over, frames - 1, early - earlyBefore);
        earlyBefore = early;
        // Where the GPU's time went in those frames (Direct3D 12).
        static uint64_t gpuBefore[8] = {}, gpuFramesBefore = 0;
        uint64_t gpu[8], gpuFrames;
        if (nd::renderer::GpuTimes(gpu, gpuFrames) && gpuFrames > gpuFramesBefore)
        {
            double n = double(gpuFrames - gpuFramesBefore), ms[8], busy = 0;
            for (int i = 0; i < 8; i++)
            {
                ms[i] = (gpu[i] - gpuBefore[i]) / 1000.0 / n;
                if (i != 6)
                    busy += ms[i];
                gpuBefore[i] = gpu[i];
            }
            gpuFramesBefore = gpuFrames;
            Log("   GPU: %.2f ms busy per frame (draws %.2f, render target copies %.2f, resolves %.2f [reading render "
                "targets %.2f + writing %.2f], texture loads %.2f, uploads %.2f, output %.2f), idle between "
                "submissions %.2f",
                busy, ms[0], ms[1], ms[2] + ms[7], ms[7], ms[2], ms[3], ms[4], ms[5], ms[6]);
            {
                // The command thread's time per frame (Ally: why the GPU idles).
                static uint64_t cpBefore[5] = {};
                uint64_t cp[5];
                if (nd::renderer::CommandThreadTimes(cp))
                {
                    double f = double(frames - 1), ms[5];
                    for (int i = 0; i < 5; i++)
                    {
                        ms[i] = f > 0 ? double(cp[i] - cpBefore[i]) / 1e6 / f : 0;
                        cpBefore[i] = cp[i];
                    }
                    Log("   GPU command thread per frame: %.2f ms waiting for the game's commands, %.2f ms "
                        "translating, %.2f ms waiting for vblank (flip), %.2f ms other waits, %.2f ms waiting for the GPU",
                        ms[0], ms[1] - ms[2] - ms[3] - ms[4], ms[2], ms[3], ms[4]);
                    // The translating time split (D3D12).
                    static double partBefore[20] = {};
                    static uint64_t drawsBefore = 0, subsBefore = 0, pktsBefore = 0;
                    double part[20];
                    uint64_t draws, subs, pkts;
                    if (nd::renderer::CommandThreadParts(part, draws, subs, pkts) && f > 0)
                    {
                        double p[20], sum = 0;
                        for (int i = 0; i < 20; i++)
                        {
                            p[i] = (part[i] - partBefore[i]) / f;
                            partBefore[i] = part[i];
                            sum += p[i];
                        }
                        // Executing = everything between waiting for commands; the parts
                        // cover it except the ring / indirect buffer loop itself.
                        double executing = ms[1];
                        // WAIT_REG_MEM packets include the waits; show their own cost.
                        double waitPkt = p[16] - ms[2] - ms[3];
                        Log("   Translating per frame: %.0f draws [setup %.2f, runtime hooks %.2f, render targets %.2f, "
                            "pipelines %.2f, textures %.2f, constants/descriptors %.2f, vertex/shared memory %.2f, "
                            "recording %.2f], resolves %.2f, %.1f submissions [replay into D3D12 %.2f, submit %.2f], "
                            "present %.2f ms",
                            double(draws - drawsBefore) / f, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8],
                            double(subs - subsBefore) / f, p[9], p[10], p[11]);
                        Log("   Packets per frame: %.0f packets [register writes %.2f, constant loads %.2f, shader loads "
                            "%.2f, draw packets %.2f, WAIT_REG_MEM %.2f (without the waits), indirect buffers %.2f, "
                            "events / memory writes %.2f, other %.2f], ring loop %.2f ms",
                            double(pkts - pktsBefore) / f, p[12], p[13], p[14], p[15], waitPkt, p[17], p[18], p[19],
                            executing - sum);
                        drawsBefore = draws;
                        subsBefore = subs;
                        pktsBefore = pkts;
                    }
                }
            }
            {
                // The presenter's UI vblank thread (Proton: a busy thread next to vkd3d_queue).
                static uint64_t wB = 0, fB = 0, nB = 0, lB = 0;
                uint64_t w, f, n, l;
                if (nd::renderer::UiVblankStats(w, f, n, l))
                {
                    double dw = double(w - wB);
                    Log("   UI vblank thread: %.0f waits/s (%.0f failed), %.2f ms per wait, %.0f loops/s",
                        dw / span, double(f - fB) / span, dw > 0 ? double(n - nB) / 1e6 / dw : 0.0,
                        double(l - lB) / span);
                    wB = w; fB = f; nB = n; lB = l;
                }
            }
            {
                // Texture loads vs resolves (where the post-processing round trips go).
                static uint64_t tB[9] = {};
                static std::string lastReport;
                uint64_t t[9];
                std::string report;
                if (nd::renderer::TextureStats(t, report) && t[8] > tB[8])
                {
                    double fr = double(t[8] - tB[8]);
                    auto d = [&](int i) { return double(t[i] - tB[i]) / fr; };
                    Log("   Textures per frame: %.1f loads (%.1f over memory resolved this frame, %.1f repeats of memory "
                        "already loaded this frame), %.0f KB (%.0f KB after resolves); %.1f resolves, %.0f KB, %.1f read "
                        "back as textures in the same frame",
                        d(0), d(1), d(2), d(3) / 1024, d(4) / 1024, d(5), d(6) / 1024, d(7));
                    for (int i = 0; i < 9; i++)
                        tB[i] = t[i];
                    if (!report.empty() && report != lastReport)
                    {
                        lastReport = report;
                        Log("   Most loaded textures (last 600 frames):");
                        size_t pos = 0;
                        while (pos < report.size())
                        {
                            size_t nl = report.find('\n', pos);
                            if (nl == std::string::npos)
                                nl = report.size();
                            Log("      %s", report.substr(pos, nl - pos).c_str());
                            pos = nl + 1;
                        }
                    }
                }
            }
            {
                // Write traps per second (Proton: each one is a slow exception).
                static uint64_t faultsBefore = 0, protectsBefore = 0, invalBefore = 0;
                uint64_t faults, protects, checks, inval, cooled;
                uint32_t hot;
                WatchStats(faults, protects);
                HotWatchStats(hot, checks, inval, cooled);
                Log("   Write traps: %.0f/s, protection changes %.0f/s, hot pages %u (%.0f invalidated/s)",
                    double(faults - faultsBefore) / span, double(protects - protectsBefore) / span, hot,
                    double(inval - invalBefore) / span);
                faultsBefore = faults;
                protectsBefore = protects;
                invalBefore = inval;
            }
            uint64_t vramUsed, vramBudget;
            if (nd::renderer::VideoMemory(vramUsed, vramBudget))
                Log("   Video memory: %llu MB used of %llu MB available%s", (unsigned long long)vramUsed,
                    (unsigned long long)vramBudget, vramUsed > vramBudget ? " - OVER BUDGET (expect stutter)" : "");
        }
        start = now;
        frames = 1;
        over = 0;
        worst = 0;
    }
}

namespace nd { extern std::atomic<uint16_t> g_guestPadButtons; }
extern "C" void __imp__sub_828D5BD0(PPCContext& ctx, uint8_t* base);

// Pause menu: holding Back (Backspace) quits to desktop; the overlay shows a
// hint and the hold's progress. GameStateUtil::IsPauseMenuActive (sub_828D5BD0)
// compares the top of the game state stack with the pause state; it reads two
// globals, checked here first so it's never called before the game set them up.
namespace nd { bool MoviePlaying(); void MemoryDumpPoll(); }

static void UpdatePauseQuit(PPCContext& ctx)
{
    static constexpr double kHoldSeconds = 1.5;
    static std::chrono::steady_clock::time_point holdStart;
    static bool holding = false, shown = false;
    bool paused = false;
#if GAME_WET
    uint32_t app = Ld32(0x834FB234), states = Ld32(0x834C4908);
    if (app && states && Ld32(app + 172))
    {
        PPCContext saved = ctx;
        __imp__sub_828D5BD0(ctx, g_mem.base);
        paused = ctx.r3.u32 != 0;
        ctx = saved;
    }
#elif GAME_CONAN
    // Conan: the game state object (0x82A01EF0) is in state 5 while a menu is
    // over the game, and 0x82A4AFD8 is 1 when that menu is the pause menu
    // (sub_82242998 sets both; the save menu, sub_82242AE8, sets it to 0).
    {
        uint32_t state = Ld32(0x82A01EF0 + 4), menu = Ld32(0x82A4AFD8);
        paused = state == 5 && menu == 1;
        // (Diagnostics: the states the game goes through.)
        static uint32_t lastState = ~0u, lastMenu = ~0u, logged = 0;
        if ((state != lastState || menu != lastMenu) && logged < 200)
        {
            logged++;
            Log("Game state %u -> %u, menu flag %u -> %u", lastState, state, lastMenu, menu);
            lastState = state;
            lastMenu = menu;
        }
    }
#elif GAME_FNC
    // Fracture: the PauseManager (global at 0x82FCA584, made by
    // sub_822AB0B0) has its "paused" byte at +22 (read by sub_822AA690).
    {
        // Movies pause the game too: no quit hint while one plays. The 14
        // pause reasons (bytes at +23) are logged as they change.
        uint32_t pm = Ld32(0x82FCA584);
        // Pause reason 5 is the pause menu (12: a movie).
        paused = pm && Ld8(pm + 22) != 0 && Ld8(pm + 23 + 5) != 0 && !MoviePlaying();
        if (pm)
        {
            static uint32_t lastReasons = ~0u;
            uint32_t reasons = 0;
            for (int i = 0; i < 14; i++)
                reasons |= uint32_t(Ld8(pm + 23 + i) != 0) << i;
            static int reasonLogs = 0;
            if (reasons != lastReasons && reasonLogs < 200)
            {
                reasonLogs++;
                Log("Pause reasons: %04X (paused %u, movie %d)", reasons, Ld8(pm + 22), MoviePlaying() ? 1 : 0);
            }
            lastReasons = reasons;
        }
        static bool last = false;
        static int logged = 0;
        if (paused != last && logged < 100)
        {
            logged++;
            Log("Pause: %s", paused ? "on" : "off");
        }
        last = paused;
    }
#endif
    photo::SetPauseMenu(paused);
    bool back = paused && (g_guestPadButtons.load() & 0x0020) && !renderer::OverlayOpen();
    auto now = std::chrono::steady_clock::now();
    if (back && !holding)
        holdStart = now;
    holding = back;
    float progress = holding ? float(std::chrono::duration<double>(now - holdStart).count() / kHoldSeconds) : 0.0f;
    if (paused != shown || paused)
        renderer::SetQuitHold(paused ? progress : -1.0f);
    shown = paused;
    if (holding && progress >= 1.0f)
    {
        Log("Quit to desktop (pause menu)");
        LogFlush();
        os::ExitProcess(0);
    }
}

#if GAME_DS
namespace nd::cheats { void ApplyCheats(); }
namespace nd::gamesettings { void ApplyGameSettings(); }
#endif

GUEST_IMPORT(VdSwap)
{
#if GAME_DS
    cheats::ApplyCheats();
    gamesettings::ApplyGameSettings();
#endif
    uint32_t buffer = Arg(ctx, 0), fetch = Arg(ctx, 1);
    uint32_t frontPtr = Arg(ctx, 5), widthPtr = Arg(ctx, 8), heightPtr = Arg(ctx, 9);
    uint32_t front = frontPtr ? Ld32(frontPtr) : 0;
    uint32_t width = widthPtr ? Ld32(widthPtr) : 0, height = heightPtr ? Ld32(heightPtr) : 0;
    uint32_t frontPhys = ViewToPhysical(front);
    if (front && width && height)
        NoteFrontBuffer(frontPhys, width * height * 4 + 0x2000);
    if (buffer)
    {
        uint32_t o = buffer;
        uint32_t count = fetch ? 10 : 4;
        St32(o, (3u << 30) | ((count - 1) << 16) | (kPm4XeSwap << 8)); o += 4;
        St32(o, 0x53574150); o += 4; // 'SWAP'
        St32(o, frontPhys); o += 4;
        St32(o, width); o += 4;
        St32(o, height); o += 4;
        if (fetch)
            for (uint32_t i = 0; i < 6; i++, o += 4)
            {
                uint32_t v = Ld32(fetch + i * 4);
                if (i == 1)
                    v = (v & 0xFFF) | (ViewToPhysical(v & ~0xFFFu) & ~0xFFFu);   // base address -> physical
                St32(o, v);
            }
        for (; o < buffer + 64 * 4; o += 4)
            St32(o, 0x80000000);    // type-2 no-op
    }
    if (width && height)
        s_frontSize.store((uint64_t(width) << 32) | height, std::memory_order_relaxed);
    uint64_t n = ++s_swaps;
    TraceEvent('S', uint32_t(n));
    NotePerformance();
    renderer::DisplayAspect();
    if (renderer::Enabled())
        UpdatePauseQuit(ctx);
    // F3: a full memory dump (memdump.cpp), taken here between frames.
    nd::MemoryDumpPoll();
    // ND_DUMP_MEMORY_AT=<seconds>:<file>: the 512 MB of physical memory once
    // (diagnostics: finding resource names in what the game has loaded).
    if (static const char* dump = std::getenv("ND_DUMP_MEMORY_AT"); dump && *dump)
    {
        static bool done = false;
        static const auto start = std::chrono::steady_clock::now();
        double at = std::atof(dump);
        const char* file = std::strchr(dump, ':');
        if (!done && file && std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() > at)
        {
            done = true;
            if (FILE* f = std::fopen(file + 1, "wb"))
            {
                std::fwrite(PhysicalHostView(), 1, 512u << 20, f);
                std::fclose(f);
                Log("Memory dumped to %s", file + 1);
            }
        }
    }
    if (n <= 3 || (n & (n - 1)) == 0)
    {
        uint64_t faults, protects, checks, inval, cooled;
        uint32_t hot;
        WatchStats(faults, protects);
        HotWatchStats(hot, checks, inval, cooled);
        Log("VdSwap: frame %llu presented (front buffer %08X, %ux%u); write traps %llu, hot pages %u (%llu invalidated, %llu re-protected)",
            (unsigned long long)n, front, width, height, (unsigned long long)faults, hot, (unsigned long long)inval,
            (unsigned long long)cooled);
    }
    Ret(ctx, 0);
}

uint64_t nd::PresentedFrameCount() { return s_swaps.load(); }

// VdGetSystemCommandBuffer(u32* p0, u32* p1): the title only checks for non-null
// results. (Values as in Xenia.)
GUEST_IMPORT(VdGetSystemCommandBuffer)
{
    if (Arg(ctx, 0))
    {
        Zero(Arg(ctx, 0), 0x94);
        St32(Arg(ctx, 0), 0xBEEF0000);
    }
    if (Arg(ctx, 1))
        St32(Arg(ctx, 1), 0xBEEF0001);
}

// VdPersistDisplay(unk0, u32* out): the title later frees *out with MmFreePhysicalMemory.
GUEST_IMPORT(VdPersistDisplay)
{
    if (uint32_t out = Arg(ctx, 1))
    {
        uint32_t phys = g_mem.physical.Alloc(0x1000, 0x1000);
        uint32_t addr = phys ? PhysicalToView(phys, 0xE0000000) : 0;
        if (phys)
            RegisterPhysicalAllocation(phys, 0x1000, 0xE0000000);
        St32(out, addr);
    }
    Ret(ctx, 1);
}

GUEST_IMPORT(VdSetDisplayMode) { Ret(ctx, 0); }
GUEST_IMPORT(VdCallGraphicsNotificationRoutines) { Ret(ctx, 0); }

// VdInitializeScalerCommandBuffer(source_xy, source_wh, output_xy, output_wh, ..., dest, dest_count)
// -> dwords written to dest. WET passes 12 arguments: the destination buffer is
// argument 10 and its size in dwords argument 11 (it pre-fills it with type-2 no-ops,
// then copies the returned number of dwords into its command buffer). We emit no
// scaler commands, only no-ops, but must report the full length.
GUEST_IMPORT(VdInitializeScalerCommandBuffer)
{
    uint32_t dest = Arg(ctx, 10), count = Arg(ctx, 11);
    if (!dest || count > 0x10000)
    {
        Log("VdInitializeScalerCommandBuffer: unexpected arguments (dest %08X, count %u)", dest, count);
        return Ret(ctx, 0);
    }
    for (uint32_t i = 0; i < count; i++)
        St32(dest + i * 4, 0x80000000);
    Ret(ctx, count);
}

namespace nd::renderer_host
{
    // WAIT_REG_MEM on a register: mirror the title's MMIO writes now.
    void RequestRegisterSync() { os::SignalWake(s_kick); }
}
