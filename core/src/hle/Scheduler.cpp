/*
** EPITECH PROJECT, 2026
** core
** File description:
** Scheduler -- cooperative thread scheduler implementation
*/

#include "Scheduler.hpp"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "cpu/interpreter/Interpreter.hpp"
#include "cpu/memory/Memory.hpp"
#include "hle/GuestLock.hpp"
#include "utils/Diagnostics.hpp"
#include "utils/DisplayTiming.hpp"
#include "utils/Logger.hpp"

namespace Core {

    static constexpr std::uint32_t APP_CODE = Core::Memory::MemoryMap::ApplicationCode;

    void Scheduler::save(Interpreter &cpu, ThreadContext *t, const std::uint32_t resumePc)
    {
        std::memcpy(t->gpr, cpu.m_gpr, sizeof(t->gpr));
        std::memcpy(t->fpr, cpu.m_fpr, sizeof(t->fpr));
        std::memcpy(t->ps1, cpu.m_ps1, sizeof(t->ps1));
        std::memcpy(t->gqr, cpu.m_gqr, sizeof(t->gqr));
        t->cr = cpu.m_cr;
        t->xer = cpu.m_xer;
        t->fpscr = cpu.m_fpscr;
        t->lr = cpu.m_lr;
        t->ctr = cpu.m_ctr;
        t->pc = resumePc;
        t->interruptsDisabled = cpu.m_interruptsDisabled;
    }

    void Scheduler::load(Interpreter &cpu, ThreadContext *t)
    {
        std::memcpy(cpu.m_gpr, t->gpr, sizeof(t->gpr));
        std::memcpy(cpu.m_fpr, t->fpr, sizeof(t->fpr));
        std::memcpy(cpu.m_ps1, t->ps1, sizeof(t->ps1));
        std::memcpy(cpu.m_gqr, t->gqr, sizeof(t->gqr));
        cpu.m_cr = t->cr;
        cpu.m_xer = t->xer;
        cpu.m_fpscr = t->fpscr;
        cpu.m_lr = t->lr;
        cpu.m_ctr = t->ctr;
        cpu.m_pc = t->pc;
        cpu.m_nextPc = t->pc;
        cpu.m_interruptsDisabled = t->interruptsDisabled;
        cpu.m_reserveValid = false; // an lwarx/stwcx. pair must not span a context switch
        t->state = ThreadContext::State::Running;
        m_current = t;
    }

    ThreadContext *Scheduler::find(const std::uint32_t osThread)
    {
        for (auto &up: m_threads)
            if (up->osThreadPtr == osThread)
                return up.get();
        return nullptr;
    }

    std::uint32_t Scheduler::currentCoreId() const
    {
        if (m_parallel)
            return m_activeCore;
        const auto mask = m_current ? m_current->affinity & 7u : 2u;
        // Deterministic placement for the single-host-thread backend. Keep the
        // main core when allowed, otherwise select the lowest permitted core.
        return !mask || (mask & 2u) ? 1u : std::countr_zero(mask);
    }

    ThreadContext *Scheduler::pickForCore(const ThreadContext *exclude)
    {
        ThreadContext *best = nullptr;
        std::size_t bestIndex = 0;
        for (std::size_t i = 0, n = m_threads.size(); i < n; ++i) {
            const auto index = (m_rrIndex + 1 + i) % n;
            auto *t = m_threads[index].get();
            if (t != exclude && !t->suspendCount && t->state == ThreadContext::State::Ready && (t->affinity >> m_activeCore & 1) &&
                (!best || t->priority < best->priority)) {
                best = t;
                bestIndex = index;
            }
        }
        if (best)
            m_rrIndex = bestIndex;
        return best;
    }

    ThreadContext *Scheduler::pickRunnable(ThreadContext *exclude)
    {
        if (m_parallel) {
            // Another core may wake the caller, so it can always wait.
            auto *next = pickForCore(exclude);
            return next ? next : m_cores[m_activeCore].idle.get();
        }
        // Highest priority (lowest Cafe number) wins; round-robin from just past the last pick
        // breaks ties, so repeated yields cycle through the Ready threads of that priority.
        const std::size_t n = m_threads.size();
        auto scan = [&]() -> ThreadContext * {
            ThreadContext *best = nullptr;
            std::size_t bestIdx = 0;
            for (std::size_t i = 0; i < n; i++) {
                const std::size_t idx = (m_rrIndex + 1 + i) % n;
                ThreadContext *t = m_threads[idx].get();
                if (t != exclude && !t->suspendCount && t->state == ThreadContext::State::Ready && (!best || t->priority < best->priority)) {
                    best = t;
                    bestIdx = idx;
                }
            }
            if (best)
                m_rrIndex = bestIdx;
            return best;
        };
        if (ThreadContext *t = scan())
            return t;

        // Nobody ready: fast-forward the clock to the earliest sleeper and wake it.
        ThreadContext *earliest = nullptr;
        for (auto &up: m_threads)
            if ((up->state == ThreadContext::State::Sleeping || (up->state == ThreadContext::State::Waiting && up->timedWait)) &&
                (!earliest || up->wakeTick < earliest->wakeTick))
                earliest = up.get();
        if (earliest) {
            advanceTicks(earliest->wakeTick > m_now ? earliest->wakeTick - m_now : 0);
            if (ThreadContext *t = scan())
                return t;
            if (exclude && !exclude->suspendCount && exclude->state == ThreadContext::State::Ready)
                return exclude;
        }
        return nullptr;
    }

    void Scheduler::bootstrap(Interpreter &cpu)
    {
        if (m_current)
            return;
        // The main thread's OSThread* must point at real guest memory: titles read fields out of
        // the struct returned by OSGetCurrentThread (a synthetic out-of-map handle faults).
        constexpr std::uint32_t OS_THREAD_SIZE = 0x680;
        constexpr std::uint32_t OS_THREAD_TAG_OFFSET = 0x32C; // 'tHrD'
        m_mainHandle = cpu.m_memory.heapAllocate(OS_THREAD_SIZE, 8);
        for (std::uint32_t off = 0; off < OS_THREAD_SIZE; off += 4)
            cpu.m_memory.write<std::uint32_t>(m_mainHandle + off, 0);
        cpu.m_memory.write<std::uint32_t>(m_mainHandle + OS_THREAD_TAG_OFFSET, 0x74487244u);

        auto t = std::make_unique<ThreadContext>();
        t->state = ThreadContext::State::Running;
        t->osThreadPtr = m_mainHandle;
        t->name = "main";
        std::memcpy(cpu.m_gqr, t->gqr, sizeof(t->gqr));
        m_current = t.get();
        m_threads.push_back(std::move(t));
    }

    ThreadContext *Scheduler::create(Interpreter &cpu, const std::uint32_t osThread, const std::uint32_t entry, const std::uint32_t argc,
                                     const std::uint32_t argv, const std::uint32_t stackTop, const std::int32_t priority)
    {
        auto *existing = find(osThread);
        if (existing && existing->state != ThreadContext::State::Finished)
            return nullptr;
        auto t = std::make_unique<ThreadContext>();
        t->priority = priority;
        t->pc = entry - APP_CODE; // offset-space
        t->lr = Core::RETURN_SENTINEL - APP_CODE; // returning from the entry => thread exit
        // Cafe starts SP 8 bytes below the stack top: the EABI prologue saves LR at [sp+4], so an
        // SP at the exact top writes above the stack (MK8 places heap block headers right there).
        t->gpr[1] = (stackTop & ~0xFu) - 8;
        t->gpr[2] = cpu.m_gpr[2]; // inherit SDA bases (shared address space)
        t->gpr[13] = cpu.m_gpr[13];
        t->gpr[3] = argc;
        t->gpr[4] = argv;
        t->osThreadPtr = osThread;
        t->state = ThreadContext::State::Paused; // Cafe threads start suspended
        t->suspendCount = 1;
        ThreadContext *p = t.get();
        if (existing) {
            // Reusing guest OSThread storage must replace its finished context;
            // a duplicate handle would make resume/find keep selecting the old one.
            if (existing->tlsBlock)
                cpu.m_memory.heapFree(existing->tlsBlock);
            *existing = std::move(*t);
            p = existing;
        } else {
            m_threads.push_back(std::move(t));
        }
        Utils::Log::debug("[SCHED] created thread handle=0x{:08X} entry=0x{:08X}", osThread, entry);
        return p;
    }

    std::uint32_t Scheduler::resume(const std::uint32_t osThread)
    {
        auto *t = find(osThread);
        if (!t || t->state == ThreadContext::State::Finished)
            return 0;
        const auto previous = t->suspendCount;
        if (t->suspendCount)
            --t->suspendCount;
        if (!t->suspendCount && (t->state == ThreadContext::State::Paused || t->state == ThreadContext::State::Ready))
            makeReady(*t);
        // A resume does not satisfy an unrelated mutex, event, join or sleep.
        return previous;
    }

    std::uint32_t Scheduler::suspend(Interpreter &cpu, const std::uint32_t osThread)
    {
        auto *t = find(osThread);
        if (!t || t->state == ThreadContext::State::Finished)
            return 0;
        const auto previous = t->suspendCount++;
        if (t != m_current) {
            wakeCores(t->affinity); // the core running it leaves it at its next check
            return previous;
        }
        auto *next = pickRunnable(t);
        if (!next)
            throw std::runtime_error("No runnable guest thread after OSSuspendThread");
        save(cpu, t, cpu.m_lr);
        t->gpr[3] = previous;
        t->state = ThreadContext::State::Ready;
        load(cpu, next);
        cpu.m_hle_redirected = true;
        return previous;
    }

    bool Scheduler::yield(Interpreter &cpu)
    {
        // Explicit yields must let this emulated core make progress. Selecting
        // globally by priority can repeatedly run busy workers on other cores
        // while a ready controller on the yielding core never resumes.
        ThreadContext *next = nullptr;
        const auto coreMask = 1u << currentCoreId();
        const auto count = m_threads.size();
        std::size_t nextIndex = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto index = (m_rrIndex + 1 + i) % count;
            auto *candidate = m_threads[index].get();
            if (candidate != m_current && !candidate->suspendCount && candidate->state == ThreadContext::State::Ready &&
                (candidate->affinity & coreMask) && (!next || candidate->priority < next->priority)) {
                next = candidate;
                nextIndex = index;
            }
        }
        if (next)
            m_rrIndex = nextIndex;
        else if (m_parallel)
            return false;
        else
            next = pickRunnable(m_current);
        if (!next || next == m_current)
            return false; // nobody else runnable -> keep running current

        save(cpu, m_current, cpu.m_lr);
        makeReady(*m_current);
        load(cpu, next);
        cpu.m_hle_redirected = true;
        return true;
    }

    void Scheduler::sleep(Interpreter &cpu, const std::uint64_t ticks)
    {
        ThreadContext *prev = m_current;
        prev->wakeTick = m_now + ticks;
        prev->state = ThreadContext::State::Sleeping;

        ThreadContext *next = pickRunnable(prev);
        if (!next || next == prev) { // only this thread exists -> time simply advances, keep running
            prev->state = ThreadContext::State::Running;
            return;
        }
        save(cpu, prev, cpu.m_lr);
        load(cpu, next);
        cpu.m_hle_redirected = true;
    }

    bool Scheduler::join(Interpreter &cpu, const std::uint32_t osThread, const std::uint32_t resultAddress)
    {
        ThreadContext *target = find(osThread);
        if (!target)
            return false;
        if (target->state == ThreadContext::State::Finished) {
            if (resultAddress)
                cpu.m_memory.write<std::uint32_t>(resultAddress, target->exitValue);
            return false; // already done -> return immediately
        }

        ThreadContext *prev = m_current;
        prev->state = ThreadContext::State::Waiting;
        prev->joinTarget = osThread;
        prev->joinResultAddress = resultAddress;

        ThreadContext *next = pickRunnable(prev);
        if (!next || next == prev) { // would deadlock; avoid hanging by just continuing
            prev->state = ThreadContext::State::Running;
            prev->joinTarget = 0;
            prev->joinResultAddress = 0;
            return false;
        }
        save(cpu, prev, cpu.m_lr);
        prev->gpr[3] = 1; // OSJoinThread returns TRUE when the target finishes.
        load(cpu, next);
        cpu.m_hle_redirected = true;
        return true;
    }

    bool Scheduler::blockOn(Interpreter &cpu, const std::uint32_t key, const bool retryInstruction)
    {
        ThreadContext *prev = m_current;
        ThreadContext *next = pickRunnable(prev);
        if (!next || next == prev)
            return false; // nobody else runnable; waiting would deadlock the host thread

        prev->state = ThreadContext::State::Waiting;
        prev->waitKey = key;
        // WEMU_WATCH_SIGNAL=<hexkey>: log the wait call-site (LR) the first few times a thread parks
        // on this key, so the predicate loop that keeps re-waiting can be located and disassembled.
        static const std::uint32_t watchWait = []() -> std::uint32_t {
            const char *e = std::getenv("WEMU_WATCH_SIGNAL");
            return e ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 16)) : 0;
        }();
        if (watchWait && key == watchWait) {
            static int n = 0;
            if (n++ < 3) {
                Utils::Log::error("[SCHED] park key=0x{:08X} thread=0x{:08X} lr=0x{:08X} -- back-chain:", key, prev->osThreadPtr,
                                  cpu.m_lr + Core::Memory::MemoryMap::ApplicationCode);
                std::uint32_t sp = cpu.m_gpr[1];
                for (int f = 0; f < 10 && sp; f++) {
                    std::uint32_t nextSp = 0, savedLr = 0;
                    try {
                        nextSp = cpu.m_memory.read<std::uint32_t>(sp);
                        savedLr = cpu.m_memory.read<std::uint32_t>(sp + 4);
                    } catch (...) {
                        break;
                    }
                    if (savedLr)
                        Utils::Log::error("           #{} sp=0x{:08X} ret={}", f, sp, Core::Diag::symbolize(cpu, savedLr));
                    if (nextSp <= sp)
                        break;
                    sp = nextSp;
                }
            }
        }
        save(cpu, prev, retryInstruction ? cpu.m_pc : cpu.m_lr);
        load(cpu, next);
        cpu.m_hle_redirected = true;
        return true;
    }

    std::uint64_t Scheduler::frameDeadline(const std::uint64_t period)
    {
        // Keep the display deadline anchored. Resetting it to each present's
        // completion time accumulates CPU/wait overshoots as extra movie time.
        if (!m_frameClockStarted) {
            m_lastFrameTick = std::max(m_now, period);
            m_frameClockStarted = true;
        } else
            m_lastFrameTick += std::min(period, std::numeric_limits<std::uint64_t>::max() - m_lastFrameTick);
        return m_lastFrameTick;
    }

    void Scheduler::advanceFrame(const std::uint64_t period)
    {
        const auto deadline = frameDeadline(period);
        advanceTicks(deadline > m_now ? deadline - m_now : 0);
    }

    void Scheduler::waitForFrame(Interpreter &cpu, const std::uint64_t period)
    {
        const auto deadline = frameDeadline(period);
        if (deadline > m_now)
            sleep(cpu, deadline - m_now);
    }

    void Scheduler::waitForSwap(Interpreter &cpu)
    {
        if (const auto interval = frameInterval())
            waitForFrame(cpu, Timing::swapTicks(interval));
    }

    void Scheduler::advanceTicks(const std::uint64_t ticks)
    {
        __atomic_store_n(&m_now, m_now + std::min(ticks, std::numeric_limits<std::uint64_t>::max() - m_now), __ATOMIC_RELAXED);
        for (auto &t: m_threads) {
            if (t->wakeTick > m_now)
                continue;
            if (t->state == ThreadContext::State::Sleeping)
                makeReady(*t);
            else if (t->state == ThreadContext::State::Waiting && t->timedWait) {
                makeReady(*t);
                t->timedWait = false;
                t->waitKey = 0;
                t->gpr[3] = 0;
            }
        }
    }

    void Scheduler::chargeTicks(const std::uint64_t ticks)
    {
        if (!m_parallel) {
            advanceTicks(ticks);
            return;
        }
        auto &clock = m_cores[m_activeCore].clock;
        clock += ticks;
        if (clock > m_now)
            advanceTicks(clock - m_now);
    }

    bool Scheduler::blockWithTimeout(Interpreter &cpu, const std::uint32_t key, const std::uint64_t ticks)
    {
        if (!ticks || !m_current) {
            cpu.m_gpr[3] = 0;
            return false;
        }
        auto *prev = m_current;
        prev->state = ThreadContext::State::Waiting;
        prev->waitKey = key;
        prev->timedWait = true;
        prev->wakeTick = m_now + std::min(ticks, std::numeric_limits<std::uint64_t>::max() - m_now);
        save(cpu, prev, cpu.m_lr);
        auto *next = pickRunnable(prev);
        if (!next || next == prev) {
            prev->state = ThreadContext::State::Running;
            prev->waitKey = 0;
            prev->timedWait = false;
            cpu.m_gpr[3] = 0;
            return false;
        }
        load(cpu, next);
        cpu.m_hle_redirected = true;
        return true;
    }

    bool Scheduler::mutexLock(Interpreter &cpu, const std::uint32_t addr)
    {
        MutexState &m = m_mutexes[addr];
        const std::uint32_t self = m_current->osThreadPtr;
        if (m.owner == 0 || m.owner == self) { // free, or recursive re-entry
            m.owner = self;
            m.count++;
            return true;
        }
        // Held by another thread: park on the mutex address. The SC re-executes on wake, so the
        // acquire is retried against whoever owns the mutex then.
        if (blockOn(cpu, addr, /*retryInstruction=*/true)) {
            ++m.waiters;
            return false;
        }
        // Nobody else runnable means the owner can never release; stealing the lock is the only
        // way to keep the single host thread alive. Loud because it usually flags an HLE gap.
        Utils::Log::debug("[SCHED] mutex 0x{:08X}: stealing from non-runnable owner 0x{:08X}", addr, m.owner);
        m.owner = self;
        m.count = 1;
        return true;
    }

    bool Scheduler::mutexTryLock(const std::uint32_t addr)
    {
        MutexState &m = m_mutexes[addr];
        const std::uint32_t self = m_current->osThreadPtr;
        if (m.owner != 0 && m.owner != self)
            return false;
        m.owner = self;
        m.count++;
        return true;
    }

    bool Scheduler::waitCondition(Interpreter &cpu, const std::uint32_t condition, const std::uint32_t mutex)
    {
        auto *thread = m_current;
        if (!thread->conditionMutex) {
            thread->conditionMutex = mutex;
            thread->conditionMutexDepth = 1;
            if (const auto found = m_mutexes.find(mutex); found != m_mutexes.end() && found->second.owner == thread->osThreadPtr) {
                thread->conditionMutexDepth = found->second.count;
                m_mutexes.erase(found);
                wakeAll(mutex);
            }
            // Retrying the condition's HLE instruction on wake lets normal mutex
            // contention block again before the guest returns from OSWaitCond.
            if (blockOn(cpu, condition, true))
                return true;
        }
        if (!mutexLock(cpu, mutex))
            return true;
        for (std::uint32_t depth = 1; depth < thread->conditionMutexDepth; ++depth)
            mutexTryLock(mutex);
        thread->conditionMutex = thread->conditionMutexDepth = 0;
        cpu.m_gpr[3] = 0;
        return false;
    }

    bool Scheduler::mutexUnlock(const std::uint32_t addr)
    {
        auto it = m_mutexes.find(addr);
        if (it == m_mutexes.end() || it->second.owner != m_current->osThreadPtr)
            return false; // unlocking a mutex we don't hold: ignore (init-less or double unlock)
        auto &mutex = it->second;
        if (--mutex.count)
            return false;
        mutex.owner = 0;
        if (!mutex.waiters)
            return false;
        mutex.waiters = 0;
        return wakeAll(addr) != 0;
    }

    void Scheduler::mutexReset(const std::uint32_t addr)
    {
        m_mutexes.erase(addr);
        wakeAll(addr);
    }

    bool Scheduler::preempt(Interpreter &cpu) { return reschedule(cpu, cpu.m_pc, true); }

    bool Scheduler::rescheduleAfterHle(Interpreter &cpu)
    {
        if (!reschedule(cpu, cpu.m_lr, false))
            return false;
        cpu.m_hle_redirected = true;
        return true;
    }

    bool Scheduler::reschedule(Interpreter &cpu, std::uint32_t resumePc, bool timesliceOtherCores)
    {
        // Cafe semantics: threads are cooperative WITHIN a priority level (no timeslice between
        // equals — titles rely on running unpreempted until they block), but a higher-priority
        // thread becoming Ready preempts immediately. We approximate the "immediately" with this
        // periodic check.
        if (m_parallel)
            return rescheduleCore(cpu, resumePc);
        ThreadContext *prev = m_current;
        if (!prev || prev->state != ThreadContext::State::Running || cpu.m_interruptsDisabled)
            return false;
        // Safe to preempt when the other thread is strictly higher priority (Cafe preempts on
        // wake) or lives on a disjoint core (physically parallel on hardware, so guest code
        // cannot assume atomicity against it anyway). Same-core equals keep run-until-block.
        // Scan ALL Ready threads for the best QUALIFYING one — the globally-best Ready thread
        // may be a same-core equal (not eligible) while a disjoint-core thread further down
        // would run in parallel on hardware; testing only pickRunnable()'s answer starves it.
        const std::size_t n = m_threads.size();
        ThreadContext *next = nullptr;
        std::size_t nextIdx = 0;
        for (std::size_t i = 0; i < n; i++) {
            const std::size_t idx = (m_rrIndex + 1 + i) % n;
            ThreadContext *t = m_threads[idx].get();
            if (t == prev || t->suspendCount || t->state != ThreadContext::State::Ready)
                continue;
            const bool higherPriority = t->priority < prev->priority;
            const bool disjointCores = (t->affinity & prev->affinity) == 0;
            if (!higherPriority && !(timesliceOtherCores && disjointCores))
                continue;
            if (!next || t->priority < next->priority) {
                next = t;
                nextIdx = idx;
            }
        }
        if (!next)
            return false;
        m_rrIndex = nextIdx;
        save(cpu, prev, resumePc);
        prev->state = ThreadContext::State::Ready;
        load(cpu, next);
        return true;
    }

    bool Scheduler::rescheduleCore(Interpreter &cpu, const std::uint32_t resumePc)
    {
        // The other cores run for themselves: only a higher priority takes the core from a thread,
        // unless another core suspended it or moved it away.
        ThreadContext *prev = m_current;
        if (!prev || prev->state != ThreadContext::State::Running || prev == m_cores[m_activeCore].idle.get() || cpu.m_interruptsDisabled)
            return false;
        const bool leaves = prev->suspendCount || !(prev->affinity >> m_activeCore & 1);
        auto *next = pickForCore(prev);
        if (!leaves && (!next || next->priority >= prev->priority))
            return false;
        save(cpu, prev, resumePc);
        makeReady(*prev);
        load(cpu, next ? next : m_cores[m_activeCore].idle.get());
        return true;
    }

    void Scheduler::makeReady(ThreadContext &thread)
    {
        thread.state = ThreadContext::State::Ready;
        if (!thread.suspendCount)
            wakeCores(thread.affinity);
    }

    void Scheduler::wakeCores(const std::uint32_t mask)
    {
        if (!m_parallel)
            return;
        for (unsigned core = 0; core < coreCount; ++core) {
            if (!(mask >> core & 1))
                continue;
            auto &target = m_cores[core];
            target.wakes.fetch_add(1, std::memory_order_seq_cst);
            if (target.sleeping.load(std::memory_order_seq_cst)) {
                const std::lock_guard lock(target.mutex);
                target.wake.notify_one();
            }
        }
    }

    void Scheduler::waitForWake(const unsigned core, const std::uint32_t seen, const std::chrono::microseconds timeout)
    {
        auto &self = m_cores[core];
        // Most waits are for work another core is about to hand over: going to sleep and back costs
        // more than they last.
        const auto spinEnd = std::chrono::steady_clock::now() + std::min(timeout, std::chrono::microseconds(30));
        do {
            for (int i = 0; i < 32; ++i) {
                if (self.wakes.load(std::memory_order_acquire) != seen)
                    return;
                relaxHostCpu();
            }
        } while (std::chrono::steady_clock::now() < spinEnd);
        std::unique_lock lock(self.mutex);
        self.sleeping.store(true, std::memory_order_seq_cst);
        self.wake.wait_for(lock, timeout, [&] { return self.wakes.load(std::memory_order_seq_cst) != seen; });
        self.sleeping.store(false, std::memory_order_relaxed);
    }

    void Scheduler::enableParallelCores(const Interpreter &cpu, const std::uint32_t idlePc)
    {
        m_cores = std::make_unique<HostCore[]>(coreCount);
        for (unsigned core = 0; core < coreCount; ++core) {
            auto idle = std::make_unique<ThreadContext>();
            idle->pc = idle->lr = idlePc;
            idle->gpr[2] = cpu.m_gpr[2]; // small-data bases: services copy them to the threads they start
            idle->gpr[13] = cpu.m_gpr[13];
            idle->state = ThreadContext::State::Running;
            idle->affinity = 1u << core;
            idle->priority = std::numeric_limits<std::int32_t>::max();
            idle->name = "idle";
            m_cores[core].idle = std::move(idle);
            m_cores[core].current = m_cores[core].idle.get();
            m_cores[core].clock = m_now;
        }
        m_activeCore = mainCore;
        m_cores[mainCore].current = m_current;
        m_parallel = true;
    }

    bool Scheduler::takeReady(Interpreter &cpu)
    {
        auto *next = pickForCore(nullptr);
        if (!next)
            return false;
        auto &clock = m_cores[m_activeCore].clock;
        clock = std::max(clock, m_now); // the core did not run meanwhile
        load(cpu, next);
        return true;
    }

    bool Scheduler::allIdle() const
    {
        for (unsigned core = 0; core < coreCount; ++core)
            if ((core == m_activeCore ? m_current : m_cores[core].current) != m_cores[core].idle.get())
                return false;
        return std::ranges::none_of(m_threads, [](const auto &t) { return t->state == ThreadContext::State::Ready && !t->suspendCount; });
    }

    bool Scheduler::allFinished() const
    {
        return std::ranges::all_of(m_threads, [](const auto &t) { return t->state == ThreadContext::State::Finished; });
    }

    const ThreadContext *Scheduler::nextSleeper() const
    {
        const ThreadContext *earliest = nullptr;
        for (const auto &t: m_threads)
            if ((t->state == ThreadContext::State::Sleeping || (t->state == ThreadContext::State::Waiting && t->timedWait)) &&
                (!earliest || t->wakeTick < earliest->wakeTick))
                earliest = t.get();
        return earliest;
    }

    bool Scheduler::skipToNextWake(const std::uint64_t limit)
    {
        const auto *sleeper = nextSleeper();
        const auto wait = sleeper && sleeper->wakeTick > m_now ? sleeper->wakeTick - m_now : 0;
        if (!sleeper || wait > limit)
            return false;
        advanceTicks(wait);
        return true;
    }

    void Scheduler::setPriority(const std::uint32_t osThread, const std::int32_t priority)
    {
        if (ThreadContext *t = find(osThread)) {
            t->priority = priority;
            wakeCores(t->affinity);
        }
    }

    void Scheduler::setAffinity(const std::uint32_t osThread, const std::uint32_t mask)
    {
        if (ThreadContext *t = find(osThread); t && (mask & 7)) {
            const auto previous = std::exchange(t->affinity, mask & 7);
            wakeCores(previous | t->affinity);
        }
    }

    bool Scheduler::yieldRetryOnce(Interpreter &cpu)
    {
        ThreadContext *prev = m_current;
        if (prev->retryPc == cpu.m_pc) {
            // Budget: one slice per other thread, so a poll site cycles the whole round-robin
            // once before reporting failure to the guest.
            if (++prev->retryCount >= m_threads.size()) {
                prev->retryPc = 0;
                prev->retryCount = 0;
                return false;
            }
        } else {
            prev->retryPc = cpu.m_pc;
            prev->retryCount = 0;
        }
        ThreadContext *next = m_parallel ? pickForCore(prev) : pickRunnable(prev);
        if (!next || next == prev)
            return false;

        save(cpu, prev, cpu.m_pc); // resume re-executes the polling SC instruction
        makeReady(*prev);
        load(cpu, next);
        cpu.m_hle_redirected = true;
        return true;
    }

    bool Scheduler::parkCurrent(Interpreter &cpu)
    {
        ThreadContext *prev = m_current;
        ThreadContext *next = pickRunnable(prev);
        if (!next || next == prev)
            return false;
        prev->state = ThreadContext::State::Paused;
        save(cpu, prev, cpu.m_pc);
        load(cpu, next);
        return true;
    }

    std::size_t Scheduler::wakeAll(const std::uint32_t key)
    {
        std::size_t woken = 0;
        for (auto &up: m_threads)
            if (up->state == ThreadContext::State::Waiting && up->waitKey == key) {
                makeReady(*up);
                up->waitKey = 0;
                if (up->timedWait) {
                    up->gpr[3] = 1;
                    up->timedWait = false;
                }
                woken++;
            }
        // WEMU_WATCH_SIGNAL=<hexkey>: log every wake targeting this sync-object address (and how
        // many waiters it released). Pinpoints whether a stalled thread's event is ever signaled.
        static const std::uint32_t watch = []() -> std::uint32_t {
            const char *e = std::getenv("WEMU_WATCH_SIGNAL");
            return e ? static_cast<std::uint32_t>(std::strtoul(e, nullptr, 16)) : 0;
        }();
        if (watch && key == watch)
            Utils::Log::error("[SCHED] wake key=0x{:08X} woke {} thread(s)", key, woken);
        return woken;
    }

    std::size_t Scheduler::wakeOne(const std::uint32_t key)
    {
        ThreadContext *best = nullptr;
        for (auto &t: m_threads)
            if (t->state == ThreadContext::State::Waiting && t->waitKey == key && (!best || t->priority < best->priority))
                best = t.get();
        if (!best)
            return 0;
        makeReady(*best);
        best->waitKey = 0;
        if (best->timedWait) {
            best->gpr[3] = 1;
            best->timedWait = false;
        }
        return 1;
    }

    bool Scheduler::exitCurrent(Interpreter &cpu)
    {
        m_current->exitValue = cpu.m_gpr[3];
        m_current->state = ThreadContext::State::Finished;
        // Wake anyone joining this thread.
        for (auto &up: m_threads)
            if (up->state == ThreadContext::State::Waiting && up->joinTarget == m_current->osThreadPtr) {
                if (up->joinResultAddress)
                    cpu.m_memory.write<std::uint32_t>(up->joinResultAddress, m_current->exitValue);
                makeReady(*up);
                up->gpr[3] = 1;
                up->joinTarget = 0;
                up->joinResultAddress = 0;
            }
        ThreadContext *next = pickRunnable(m_current);
        if (!next || next == m_current)
            return false; // no more runnable threads -> caller stops the emulator
        load(cpu, next);
        return true;
    }

} // namespace Core
