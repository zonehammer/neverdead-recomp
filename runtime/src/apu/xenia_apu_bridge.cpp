// Hosts Xenia's XMA decoder contexts and XAudio2 output for the runtime (see
// apu.h). Xenia is BSD-licensed; its XMA decoding uses FFmpeg (LGPL).
#include "apu/apu.h"
#include "gpu/renderer.h"
#include "music.h"

#include <atomic>
#include <cstdlib>
#include <string>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "xenia/apu/xma_context.h"
#include "xenia/apu/xma_context_new.h"
#include "xenia/apu/xma_context_old_fr.h"
#include "xenia/base/threading.h"
#include "xenia/memory.h"
#if XE_PLATFORM_WIN32
#include "xenia/apu/xaudio2/xaudio2_audio_driver.h"
#endif

namespace nd::apu
{
    namespace
    {
        std::unique_ptr<xe::Memory> s_memory;
        std::vector<std::unique_ptr<xe::apu::XmaContext>> s_contexts;
        std::mutex s_workLock;
        std::condition_variable s_workCv;
        bool s_workPending = false;
        // Canary's decoder is worked on the thread that kicks it, as Xenia
        // Canary does (the title then sees the context already updated; with a
        // worker thread it kicked again and again - millions of times - and
        // could hang). Mainline's keeps its worker thread.
        bool s_inline = true;

        // Like Xenia's XmaDecoder worker: kicks enable contexts, this decodes them.
        void Worker()
        {
            for (;;)
            {
                {
                    std::unique_lock lock(s_workLock);
                    s_workCv.wait(lock, [] { return s_workPending; });
                    s_workPending = false;
                }
                for (auto& c : s_contexts)
                    if (c->is_allocated() && c->is_enabled())
                        c->Work();
            }
        }
    }

    bool XmaStart(uint8_t* membase, uint8_t* physicalView, uint32_t firstContextGuest, uint32_t count)
    {
        if (!s_memory)
            s_memory = std::make_unique<xe::Memory>(membase, physicalView);
        xe::apu::nd_xma_gain = [](uint32_t phys) { return music::GameMusicGain(phys); };
        s_contexts.resize(count);
        for (uint32_t i = 0; i < count; i++)
        {
            // Xenia Canary's current ("new") XMA decoder; ND_XMA_DECODER=old
            // uses mainline Xenia's (the one up to 0.1.3) instead.
            static const bool old = [] {
                const char* v = std::getenv("ND_XMA_DECODER");
                bool o = v && std::string(v) == "old";
                renderer_host::Log(o ? "XMA: mainline Xenia's decoder (ND_XMA_DECODER=old)"
                                     : "XMA: Xenia Canary's decoder");
                return o;
            }();
            s_inline = !old;
            if (old)
                s_contexts[i] = std::make_unique<xe::apu::XmaContextOld>();
            else
                s_contexts[i] = std::make_unique<xe::apu::XmaContextNew>();
            if (s_contexts[i]->Setup(i, s_memory.get(), firstContextGuest + i * 64))
            {
                s_contexts.clear();
                renderer_host::Log("XMA: FFmpeg's XMA decoder is unavailable; decoding to silence");
                return false;
            }
        }
        std::thread(Worker).detach();
        return true;
    }

    void XmaAllocate(uint32_t id)
    {
        if (id < s_contexts.size())
            s_contexts[id]->set_is_allocated(true);
    }

    void XmaRelease(uint32_t id)
    {
        if (id < s_contexts.size() && s_contexts[id]->is_allocated())
            s_contexts[id]->Release();
    }

    void XmaKick(uint32_t id)
    {
        if (id >= s_contexts.size())
            return;
        s_contexts[id]->Enable();
        if (s_inline)
        {
            if (s_contexts[id]->is_allocated())
                s_contexts[id]->Work();
            return;
        }
        {
            std::lock_guard lock(s_workLock);
            s_workPending = true;
        }
        s_workCv.notify_one();
    }

    void XmaLock(uint32_t id)
    {
        if (id < s_contexts.size())
        {
            s_contexts[id]->Disable();
            // Not while another thread is in the middle of decoding it.
            if (s_inline)
                s_contexts[id]->Block(false);
        }
    }

    void XmaClear(uint32_t id)
    {
        if (id < s_contexts.size())
            s_contexts[id]->Clear();
    }

#if XE_PLATFORM_WIN32
    struct Output
    {
        std::unique_ptr<xe::threading::Semaphore> semaphore;
        std::unique_ptr<xe::apu::xaudio2::XAudio2AudioDriver> driver;
    };

    Output* OpenOutput(uint8_t* membase, uint8_t* physicalView)
    {
        // Audio output starts before the first XMA context, so the memory view
        // may not exist yet.
        if (!s_memory)
            s_memory = std::make_unique<xe::Memory>(membase, physicalView);
        auto out = new Output();
        // Xenia's AudioSystem: up to 64 frames queued; the driver releases one
        // per frame played.
        constexpr int kMaxQueuedFrames = 64;
        // Start with 16 queued (85 ms) rather than 64, for less latency.
        out->semaphore = xe::threading::Semaphore::Create(16, kMaxQueuedFrames);
        out->driver = std::make_unique<xe::apu::xaudio2::XAudio2AudioDriver>(s_memory.get(), out->semaphore.get());
        if (!out->driver->Initialize())
        {
            renderer_host::Log("Audio: XAudio2 could not be initialised (see xenia_gpu.log); no sound");
            out->driver.reset();
            delete out;
            return nullptr;
        }
        return out;
    }

    bool WaitForFrameSlot(Output* out, uint32_t timeoutMs)
    {
        return xe::threading::Wait(out->semaphore.get(), false, std::chrono::milliseconds(timeoutMs)) ==
               xe::threading::WaitResult::kSuccess;
    }

    void SubmitFrame(Output* out, uint32_t guest) { out->driver->SubmitFrame(guest); }
#else
    struct Output {};
    Output* OpenOutput(uint8_t*, uint8_t*) { return nullptr; }
    bool WaitForFrameSlot(Output*, uint32_t) { return false; }
    void SubmitFrame(Output*, uint32_t) {}
#endif
}
