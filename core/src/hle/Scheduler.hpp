/*
** EPITECH PROJECT, 2026
** core
** File description:
** Scheduler -- cooperative (non-preemptive) thread scheduler for OSThread HLE
**
** All guest threads run on the single host thread. A thread runs until it voluntarily yields,
** sleeps, blocks (join) or exits; only then does the scheduler save its CPU context and load
** another runnable thread's context into the interpreter's live registers. This gives correct
** OSThread semantics with zero locks and fully deterministic behaviour.
*/

#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "cpu/interpreter/Registers.hpp"
#include "utils/DisplayTiming.hpp"

namespace Core {
    class Interpreter;

    // A full snapshot of the CPU register file plus scheduling bookkeeping for one guest thread.
    struct ThreadContext {
            std::uint32_t gpr[32]{};
            double fpr[32]{};
            double ps1[32]{};
            // Cafe thread entry defaults: paired u8/u16/s8/s16 loads and stores.
            std::uint32_t gqr[8]{0, 0, 0x00040004, 0x00050005, 0x00060006, 0x00070007, 0, 0};
            Core::ConditionRegister cr{};
            Core::FixedPointExceptionRegister xer{};
            Core::FloatingPointStatusAndControlRegister fpscr{};
            std::uint32_t lr{};
            std::uint32_t ctr{};
            std::uint32_t pc{}; // resume PC, in interpreter offset-space
            bool interruptsDisabled{false}; // OSDisableInterrupts / uninterruptible spinlocks are per-thread CPU state

            enum class State : std::uint8_t { Ready, Running, Sleeping, Waiting, Finished, Paused };
            State state{State::Ready};
            std::uint32_t suspendCount{0}; // orthogonal to sleeping/event/join waits
            std::uint64_t wakeTick{0}; // when Sleeping: scheduler tick to wake at
            bool timedWait{false}; // event wait: TRUE on signal, FALSE at wakeTick
            std::uint32_t osThreadPtr{0}; // guest OSThread* handle
            std::uint32_t joinTarget{0}; // when Waiting: handle being joined
            std::uint32_t joinResultAddress{0}; // guest out-pointer supplied to OSJoinThread
            std::uint32_t exitValue{0}; // return value from the thread entry or OSExitThread
            std::uint32_t conditionMutex{0}; // mutex to reacquire when a condition wait resumes
            std::uint32_t conditionMutexDepth{0}; // preserve recursive ownership across the wait
            std::uint32_t waitKey{0}; // when Waiting on a sync object (event/cond): its guest address
            std::uint32_t retryPc{0}; // last PC (offset-space) that took a yieldRetryOnce slice
            std::uint32_t retryCount{0}; // consecutive yieldRetryOnce slices taken at retryPc
            std::int32_t priority{16}; // Cafe priority: 0 = highest, 31 = lowest (default 16)
            std::uint32_t affinity{2}; // core mask (bit0-2); default core 1, where main runs
            std::uint32_t tlsBlock{0}; // this thread's copy of the module TLS image (0 until first use)
            std::string name;
    };

    class Scheduler {
        public:
            // Create the implicit "main" thread that mirrors the initial live CPU state.
            void bootstrap(Interpreter &cpu);

            // OSCreateThread: register a new (suspended) thread. Returns its context.
            ThreadContext *create(Interpreter &cpu, std::uint32_t osThread, std::uint32_t entry, std::uint32_t argc, std::uint32_t argv,
                                  std::uint32_t stackTop, std::int32_t priority = 16);
            void setPriority(std::uint32_t osThread, std::int32_t priority); // OSSetThreadPriority
            void setAffinity(std::uint32_t osThread, std::uint32_t mask); // OSSetThreadAffinity
            std::uint32_t resume(std::uint32_t osThread); // previous suspend count
            std::uint32_t suspend(Interpreter &cpu, std::uint32_t osThread);
            bool yield(Interpreter &cpu); // OSYieldThread; true if it switched
            void sleep(Interpreter &cpu, std::uint64_t ticks); // OSSleepTicks
            bool join(Interpreter &cpu, std::uint32_t osThread, std::uint32_t resultAddress = 0); // true if it blocked/switched
            bool exitCurrent(Interpreter &cpu); // current thread terminates; true if switched to another

            // Block the current thread on a sync object (event/cond guest address). Returns true if
            // it switched to another thread; false if nobody else is runnable (caller must treat the
            // wait as satisfied to avoid deadlocking the single host thread). With retryInstruction
            // the thread resumes AT the blocking SC (re-executing it) instead of returning from it.
            bool blockOn(Interpreter &cpu, std::uint32_t key, bool retryInstruction = false);
            bool blockWithTimeout(Interpreter &cpu, std::uint32_t key, std::uint64_t ticks);
            void advanceTicks(std::uint64_t ticks);
            void advanceFrame(std::uint64_t period);
            void waitForFrame(Interpreter &cpu, std::uint64_t period);
            void waitForSwap(Interpreter &cpu);
            void setSwapInterval(std::uint32_t interval)
            {
                if (interval <= Timing::maximumSwapInterval)
                    changeSwapIntervals(interval, m_minimumSwapInterval);
            }
            [[nodiscard]] std::uint32_t swapInterval() const { return m_swapInterval; }
            // The player's frame rate limit: a frame lasts at least this many refreshes. The guest does
            // not see it in swapInterval(), but its clock and the presentation both follow
            // frameInterval(), so that timers and sound keep their speed.
            void setMinimumSwapInterval(std::uint32_t interval) { changeSwapIntervals(m_swapInterval, interval); }
            [[nodiscard]] std::uint32_t frameInterval() const { return std::max(m_swapInterval, m_minimumSwapInterval); }

            // OSMutex / OSFastMutex / spinlock backing: recursive, owner = OSThread handle, keyed
            // by the guest address of the lock object. mutexLock returns true when the lock is
            // held on return (acquired, recursed, or stolen from a dead owner); false means the
            // thread blocked and the locking SC re-executes on wake.
            bool mutexLock(Interpreter &cpu, std::uint32_t addr);
            bool mutexTryLock(std::uint32_t addr); // never blocks; true if acquired/recursed
            bool waitCondition(Interpreter &cpu, std::uint32_t condition, std::uint32_t mutex);
            // Ignored unless the current thread owns it. True when the release woke a waiter, the
            // only case where the caller has a newly ready thread to reschedule for.
            bool mutexUnlock(std::uint32_t addr);
            void mutexReset(std::uint32_t addr); // OSInitMutex on live memory: drop stale state

            // Timeslice preemption: called from the interpreter every N instructions. Switches to
            // the next Ready thread (resuming the current one later at the same PC). Safe at any
            // instruction boundary since the full register file is saved. Returns true on switch.
            bool preempt(Interpreter &cpu);
            // Complete an HLE operation, then run a higher-priority ready thread. Unlike
            // instruction-boundary preemption, the caller must resume at LR, not repeat the HLE.
            bool rescheduleAfterHle(Interpreter &cpu);

            // For a FAILED non-blocking poll (e.g. OSReceiveMessage with no flags): give the other
            // threads one slice and re-execute the polling SC instruction on resume, so the retried
            // call sees anything a producer posted meanwhile. At most one retry per call site in a
            // row (the second consecutive empty poll at the same PC reports failure to the guest).
            // Returns true if it switched; false if the caller should return the failure now.
            bool yieldRetryOnce(Interpreter &cpu);
            std::size_t wakeAll(std::uint32_t key); // wake every thread blocked on key; returns count woken
            std::size_t wakeOne(std::uint32_t key); // highest-priority waiter

            // Park the current (synthetic) thread: it leaves the runnable set until some HLE
            // component re-arms it by hand. Returns false if nobody else is runnable, in which
            // case the thread keeps running and the caller must give it something to do.
            bool parkCurrent(Interpreter &cpu);

            [[nodiscard]] std::uint32_t currentHandle() const { return m_current ? m_current->osThreadPtr : 0; }
            [[nodiscard]] std::uint32_t currentCoreId() const;
            [[nodiscard]] std::uint32_t mainHandle() const { return m_mainHandle; }
            [[nodiscard]] const std::vector<std::unique_ptr<ThreadContext>> &threads() const { return m_threads; }
            [[nodiscard]] const ThreadContext *current() const { return m_current; }
            [[nodiscard]] ThreadContext *current() { return m_current; }
            [[nodiscard]] std::uint64_t now() const { return m_now; } // Espresso time-base ticks
            void setCurrentName(const std::string &name)
            {
                if (m_current)
                    m_current->name = name;
            }

        private:
            void save(Interpreter &cpu, ThreadContext *t, std::uint32_t resumePc);
            void load(Interpreter &cpu, ThreadContext *t);
            ThreadContext *find(std::uint32_t osThread);
            ThreadContext *pickRunnable(ThreadContext *exclude); // may advance the clock to wake sleepers
            std::uint64_t frameDeadline(std::uint64_t period);
            bool reschedule(Interpreter &cpu, std::uint32_t resumePc, bool timesliceOtherCores);

            struct MutexState {
                    std::uint32_t owner{0}; // OSThread handle of the holder (0 = free)
                    std::uint32_t count{0}; // recursion depth
                    // Threads parked on it since its last wake: an unlock nobody waits for needs no
                    // scan of every thread. Free mutexes keep their entry (no allocation per lock).
                    std::uint32_t waiters{0};
            };

            std::vector<std::unique_ptr<ThreadContext>> m_threads;
            std::unordered_map<std::uint32_t, MutexState> m_mutexes; // guest lock addr → state
            ThreadContext *m_current{nullptr};
            std::size_t m_rrIndex{0}; // round-robin scan start for pickRunnable
            std::uint64_t m_now{0};
            std::uint64_t m_lastFrameTick{0};
            bool m_frameClockStarted{false};
            std::uint32_t m_swapInterval{1}, m_minimumSwapInterval{0};
            void changeSwapIntervals(std::uint32_t requested, std::uint32_t minimum)
            {
                const bool waited = frameInterval() != 0;
                m_swapInterval = requested;
                m_minimumSwapInterval = minimum;
                if (!waited && frameInterval())
                    m_frameClockStarted = false;
            }
            std::uint32_t m_mainHandle{0xEFF00000}; // synthetic handle for the implicit main thread
    };
} // namespace Core
