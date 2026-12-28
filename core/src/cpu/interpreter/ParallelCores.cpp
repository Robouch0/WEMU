/*
** EPITECH PROJECT, 2026
** core
** File description:
** ParallelCores -- one host thread per emulated core (WEMU_PARALLEL_CORES=1)
*/

#include <cstdlib>
#include <thread>
#include <vector>

#if defined(__APPLE__)
    #include <pthread.h>
#endif

#include "Interpreter.hpp"
#include "audio/Output.hpp"
#include "gfx/Renderer.hpp"
#include "hle/ApplicationBoot.hpp"
#include "hle/AsyncCallbacks.hpp"
#include "hle/Ax.hpp"
#include "hle/CoreinitExtra.hpp"
#include "hle/Gx2.hpp"
#include "hle/H264.hpp"
#include "utils/Diagnostics.hpp"
#include "utils/FrameProfiler.hpp"

namespace Core {
    namespace {
        // The same cadence as the single-thread loop: often enough for audio frames and alarms.
        constexpr std::uint64_t kServiceTickInstructions = 100000;
        constexpr std::uint64_t kOneMillisecond = 248625000u / 4u / 1000u; // time-base ticks

        void nameThread([[maybe_unused]] const unsigned core)
        {
#if defined(__APPLE__)
            pthread_setname_np(core ? "wemu-core2" : "wemu-core0");
#endif
        }
    } // namespace

    // A core other than the main one, whose thread is the caller of run().
    struct Interpreter::CoreThread {
            CoreThread(const Interpreter &main, const unsigned core) : cpu(main, core) {}
            CoreThread(const CoreThread &) = delete;
            CoreThread &operator=(const CoreThread &) = delete;
            ~CoreThread() { join(); }

            void start()
            {
#if defined(__APPLE__)
                // HLE handlers expect the 8 MB stack of a main thread; other threads get 512 KB here.
                pthread_attr_t attributes;
                pthread_attr_init(&attributes);
                pthread_attr_setstacksize(&attributes, std::size_t{8} << 20);
                started = pthread_create(&thread, &attributes, &entry, this) == 0;
                pthread_attr_destroy(&attributes);
                if (!started)
                    throw InterpreterException("Cannot start the host thread of an emulated core");
#else
                thread = std::thread(&entry, this);
#endif
            }
            void join()
            {
#if defined(__APPLE__)
                if (std::exchange(started, false))
                    pthread_join(thread, nullptr);
#else
                if (thread.joinable())
                    thread.join();
#endif
            }

            Interpreter cpu;

        private:
            static void *entry(void *self)
            {
                auto &core = static_cast<CoreThread *>(self)->cpu;
                nameThread(core.m_core);
                core.runCore();
                return nullptr;
            }
#if defined(__APPLE__)
            pthread_t thread{};
            bool started{false};
#else
            std::thread thread;
#endif
    };

    Interpreter::Interpreter(const Interpreter &main, const unsigned core) : Interpreter(main.m_machine, core)
    {
        m_parallel = true;
        m_renderer = main.m_renderer;
        m_hooks_min = main.m_hooks_min;
        m_hooks_max = main.m_hooks_max;
        m_jitEnabled = main.m_jitEnabled;
        m_pc = m_nextPc = IDLE_SENTINEL - Memory::ApplicationCode;
        m_gpr[2] = main.m_gpr[2];
        m_gpr[13] = main.m_gpr[13];
    }

    Interpreter::~Interpreter() = default;

    void Interpreter::enterShared()
    {
        m_machine->lock.lock();
        m_holdsLock = true;
        s_lockHolder = this;
        m_scheduler.enterCore(m_core);
    }

    void Interpreter::leaveShared()
    {
        m_scheduler.leaveCore();
        s_lockHolder = nullptr;
        m_holdsLock = false;
        m_machine->lock.unlock();
    }

    void Interpreter::runParallelCores()
    {
        Utils::Log::error("[EMU] experimental: one host thread per emulated core");
        m_core = Scheduler::mainCore;
        m_scheduler.enableParallelCores(*this, IDLE_SENTINEL - Memory::ApplicationCode);
        m_parallel = true;
        for (unsigned core = 0; core < Scheduler::coreCount; ++core)
            if (core != m_core)
                m_otherCores.push_back(std::make_shared<CoreThread>(*this, core));
        for (const auto &core: m_otherCores)
            core->start();
        runCore();
        for (const auto &core: m_otherCores) {
            core->join();
            m_failed |= core->cpu.m_failed;
        }
        m_otherCores.clear();
        if (m_machine->failure)
            std::rethrow_exception(std::exchange(m_machine->failure, nullptr));
    }

    void Interpreter::runCore()
    {
        try {
#ifdef WEMU_HAS_HOST_JIT
            // Compiled code belongs to one core: it addresses that core's registers directly.
            m_hostJit.reset();
            if (const char *requested = std::getenv(Jit::kHostJitEnv); m_jitEnabled && requested && requested[0] == '1')
                m_hostJit = Jit::HostJit::create(*this, false);
#endif
            dispatch();
        } catch (...) {
            const SharedScope shared(*this);
            if (!m_machine->failure)
                m_machine->failure = std::current_exception();
        }
        stop(); // one core that stops ends the session for all of them
    }

    void Interpreter::dispatch()
    {
        auto decoder = Utils::BeDecoder(std::span<const char>(m_memory.getMemory()));
        std::uint64_t nextServiceTickAt = m_retired + kServiceTickInstructions;
        std::uint64_t clockRetired = m_retired;
        std::uint64_t lastStoreRetired = m_retired;
        while (m_running) {
            if (m_retired >= nextServiceTickAt) {
                const SharedScope shared(*this);
                const auto ticks = (m_retired - clockRetired) / 20; // the time base runs at coreClock / 20
                clockRetired += ticks * 20;
                m_scheduler.chargeTicks(ticks);
                nextServiceTickAt = m_retired + kServiceTickInstructions;
                if (m_core == Scheduler::mainCore && !serviceHost())
                    return;
                if (!m_interruptsDisabled)
                    m_scheduler.preempt(*this);
            }
            const std::uint32_t ppc = m_pc + Memory::ApplicationCode;
            if (ppc - Memory::ApplicationCode >= Gx2::bufferAllocatorReturn - Memory::ApplicationCode) [[unlikely]] {
                if (!onSentinel(ppc))
                    return;
                continue;
            }
            if (hooked(ppc)) {
#ifdef WEMU_HAS_HOST_JIT
                if (m_hostJit)
                    m_hostJit->installHook(m_pc);
#endif
                const SharedScope shared(*this);
                m_hooks.find(ppc)->second(*this);
                m_pc = m_lr;
                continue;
            }
#ifdef WEMU_HAS_HOST_JIT
            if (m_hostJit) {
                Jit::HostJit &jit = *m_hostJit;
                jit.sync(m_memory.codeEpoch(), m_hooks.size());
                bool ready = jit.prepare(m_pc);
                if (!ready) {
                    const Block &block = getBlock(decoder, m_pc);
                    if (block.jitVisits < kCompileAfterVisits)
                        ++block.jitVisits;
                    if (!block.instrs.empty() && block.jitVisits == kCompileAfterVisits) {
                        std::array<Jit::GuestInstruction, 64> guest;
                        for (std::size_t i = 0; i < block.instrs.size(); ++i)
                            guest[i] = {block.instrs[i].instr.raw, block.instrs[i].id};
                        ready = jit.compile(m_pc, std::span(guest.data(), block.instrs.size()), block.stores);
                    }
                }
                if (ready) {
                    const auto exit = jit.run(m_retired, nextServiceTickAt, lastStoreRetired);
                    switch (exit.reason) {
                        case Jit::ExitReason::Budget:
                        case Jit::ExitReason::LookupMiss:
                        case Jit::ExitReason::Done:
                            m_pc = m_nextPc = exit.pc;
                            break;
                        case Jit::ExitReason::Suffix: {
                            const Block &block = getBlock(decoder, exit.blockPc);
                            m_pc = exit.pc;
                            m_retired += runBlock(block, exit.index);
                            break;
                        }
                        default:
                            break;
                    }
                    continue;
                }
            }
#endif
            if (const Block &block = getBlock(decoder, m_pc); !block.instrs.empty()) {
                m_retired += runBlock(block);
                continue;
            }
            if (!step(decoder, ppc))
                return;
            m_pc = m_nextPc;
            ++m_retired;
        }
    }

    bool Interpreter::onSentinel(const std::uint32_t ppc)
    {
        if (ppc == IDLE_SENTINEL)
            return waitForThread();
        const SharedScope shared(*this);
        switch (ppc) {
            case Gx2::bufferAllocatorReturn:
                Gx2::onBufferAllocatorReturn(*this);
                return true;
            case H264::callbackSentinel:
                H264::onCallbackReturn(*this);
                return true;
            case AX_FRAME_SENTINEL:
                Ax::OnSentinelReturn(*this);
                return true;
            case ASYNC_CB_SENTINEL:
                Async::OnSentinelReturn(*this);
                return true;
            case RETURN_SENTINEL:
                return m_scheduler.exitCurrent(*this);
            default:
                Diag::dumpCrashContext(*this, ppc, "PC ran off into invalid memory");
                m_failed = true;
                return false;
        }
    }

    bool Interpreter::serviceHost()
    {
        if (m_renderer) {
            if (!m_renderer->poll_events()) {
                stop();
                return false;
            }
            if (m_renderer->pause_requested()) {
                // The other cores stop at their next service tick or HLE call: this one holds the lock.
                Audio::output().pause(true);
                m_renderer->service_pause([] {});
                Audio::output().pause(false);
                if (!m_renderer->is_open()) {
                    stop();
                    return false;
                }
            }
        }
        Ax::OnFrameTick(*this);
        ProcessCoreinitAlarms(*this);
        Async::OnTick(*this);
        static const auto dumpPeriod = std::chrono::milliseconds([] {
            const char *e = std::getenv("WEMU_THREAD_DUMP_MS");
            return e ? std::strtoul(e, nullptr, 10) : 0ul;
        }());
        static auto lastDump = std::chrono::steady_clock::now();
        if (const auto now = std::chrono::steady_clock::now(); dumpPeriod.count() && now - lastDump >= dumpPeriod) {
            lastDump = now;
            std::fprintf(stderr, "[DIAG] threads @ tick=%llu:\n", static_cast<unsigned long long>(m_scheduler.now()));
            Diag::dumpThreads(*this, "    ");
        }
        return true;
    }

    bool Interpreter::waitForThread()
    {
        const bool main = m_core == Scheduler::mainCore;
        for (;;) {
            std::uint32_t seen;
            {
                const SharedScope shared(*this);
                if (!m_running)
                    return false;
                if (m_scheduler.takeReady(*this))
                    return true;
                seen = m_scheduler.wakeCount();
                const auto now = std::chrono::steady_clock::now();
                if (main && now - m_lastHostService >= std::chrono::microseconds(200)) {
                    m_lastHostService = now;
                    if (!serviceHost())
                        return false;
                }
                if (m_scheduler.allIdle()) {
                    if (m_scheduler.allFinished()) {
                        stop();
                        return false;
                    }
                    // Nothing runs: time jumps to the next thing due. Timers, audio frames and alarms
                    // are looked at every guest millisecond, on the main core.
                    if (m_scheduler.skipToNextWake(kOneMillisecond))
                        continue;
                    if (main) {
                        m_scheduler.advanceTicks(kOneMillisecond);
                        if (!serviceHost())
                            return false;
                        if (m_scheduler.anySleeper() || !m_scheduler.allIdle())
                            continue;
                    } else {
                        m_scheduler.wakeCores(1u << Scheduler::mainCore);
                    }
                }
            }
            m_scheduler.waitForWake(m_core, seen, std::chrono::microseconds(main ? 500 : 2000));
        }
    }
} // namespace Core
