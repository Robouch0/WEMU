#include <cstdlib>
#include <thread>
#include <vector>

#include "TestFixture.hpp"
#include "hle/GuestLock.hpp"

// WEMU_PARALLEL_CORES=1: one host thread per emulated core.

namespace {
    constexpr std::uint32_t APP = Core::Memory::MemoryMap::ApplicationCode;

    class ParallelSchedulerTest : public InstructionTest {
        protected:
            void SetUp() override
            {
                InstructionTest::SetUp();
                auto &scheduler = cpu->m_scheduler = Core::Scheduler{};
                cpu->m_interruptsDisabled = false;
                scheduler.bootstrap(*cpu);
                scheduler.enableParallelCores(*cpu, Core::IDLE_SENTINEL - APP);
            }
            void TearDown() override { cpu->m_scheduler = Core::Scheduler{}; }

            static Core::ThreadContext *start(const std::uint32_t handle, const std::uint32_t affinity, const std::int32_t priority)
            {
                auto *thread = cpu->m_scheduler.create(*cpu, handle, APP + 0x100, 0, 0, 0x20000000, priority);
                cpu->m_scheduler.setAffinity(handle, affinity);
                cpu->m_scheduler.resume(handle);
                return thread;
            }
            static bool idle() { return cpu->m_pc == Core::IDLE_SENTINEL - APP; }
    };

    struct ScopedVariable {
            explicit ScopedVariable(const char *variable) : name(variable) { setenv(name, "1", 1); }
            ~ScopedVariable() { unsetenv(name); }
            const char *name;
    };

    // Three guest threads, one per core, increment a word 100000 times each with lwarx/stwcx.
    // and leave once they see the total: it only comes out right if the cores run at the same
    // time and no increment is lost.
    void incrementOnEveryCore()
    {
        constexpr std::uint32_t counter = APP + 0x2000, perCore = 100000, total = 3 * perCore;
        constexpr std::uint32_t code[] = {
                0x7FE802A6, // mflr r31
                0x480000FD, // bl APP + 0x100 (hooked: starts the two other threads)
                0x7FE803A6, // mtlr r31
                0x7CA01828, // lwarx r5, 0, r3
                0x38A50001, // addi r5, r5, 1
                0x7CA0192D, // stwcx. r5, 0, r3
                0x4082FFF4, // bne lwarx
                0x3884FFFF, // addi r4, r4, -1
                0x2C040000, // cmpwi r4, 0
                0x4082FFE8, // bne lwarx
                0x80A30000, // lwz r5, 0(r3)
                0x7C053000, // cmpw r5, r6
                0x4082FFF8, // bne lwz
                0x4E800020, // blr
        };
        Core::Binary binary{};
        binary.header.e_entry = APP;
        for (std::uint32_t i = 0; i < std::size(code); ++i)
            binary.m_memory.write<std::uint32_t>(APP + i * 4, code[i]);
        Core::Interpreter cpu(std::move(binary));
        cpu.m_lr = Core::RETURN_SENTINEL - APP;
        cpu.m_hooks[APP + 0x100] = [](Core::Interpreter &caller) {
            caller.m_gpr[3] = counter;
            caller.m_gpr[4] = perCore;
            caller.m_gpr[6] = total;
            for (const std::uint32_t core: {0u, 2u}) {
                const std::uint32_t handle = 0x20001000 + core * 0x1000;
                auto *thread = caller.m_scheduler.create(caller, handle, APP + 12, counter, perCore, 0x20000000, 16);
                thread->gpr[6] = total;
                caller.m_scheduler.setAffinity(handle, 1u << core);
                caller.m_scheduler.resume(handle);
            }
        };
        const ScopedVariable parallel("WEMU_PARALLEL_CORES");
        cpu.run();
        EXPECT_TRUE(cpu.m_parallel);
        EXPECT_FALSE(cpu.failed());
        EXPECT_EQ(cpu.m_memory.read<std::uint32_t>(counter), total);
    }
} // namespace

TEST_F(ParallelSchedulerTest, ACoreOnlyRunsTheThreadsAllowedOnIt)
{
    auto &scheduler = cpu->m_scheduler;
    auto *other = start(0x20001000, 4, 10);
    // More urgent than the main thread, but not allowed on the main core.
    EXPECT_FALSE(scheduler.preempt(*cpu));
    EXPECT_FALSE(scheduler.takeReady(*cpu));
    scheduler.leaveCore();
    scheduler.enterCore(2);
    EXPECT_EQ(scheduler.currentCoreId(), 2u);
    ASSERT_TRUE(scheduler.takeReady(*cpu));
    EXPECT_EQ(scheduler.current(), other);
    EXPECT_EQ(cpu->m_pc, 0x100u);
    scheduler.leaveCore();
    scheduler.enterCore(Core::Scheduler::mainCore);
    EXPECT_EQ(scheduler.currentHandle(), scheduler.mainHandle());
}

TEST_F(ParallelSchedulerTest, AThreadThatWaitsLeavesItsCoreIdleUntilItIsWoken)
{
    auto &scheduler = cpu->m_scheduler;
    ASSERT_TRUE(scheduler.blockOn(*cpu, 0x1234)); // a single host thread would refuse: nobody else can run
    EXPECT_TRUE(idle());
    EXPECT_TRUE(scheduler.allIdle());
    const auto wakes = scheduler.wakeCount();
    EXPECT_EQ(scheduler.wakeAll(0x1234), 1u);
    EXPECT_NE(scheduler.wakeCount(), wakes);
    EXPECT_FALSE(scheduler.allIdle());
    ASSERT_TRUE(scheduler.takeReady(*cpu));
    EXPECT_EQ(scheduler.currentHandle(), scheduler.mainHandle());
}

TEST_F(ParallelSchedulerTest, OnlyAHigherPriorityTakesTheCore)
{
    auto &scheduler = cpu->m_scheduler;
    start(0x20001000, 2, 16); // as the main thread
    EXPECT_FALSE(scheduler.preempt(*cpu));
    auto *urgent = start(0x20002000, 2, 8);
    ASSERT_TRUE(scheduler.preempt(*cpu));
    EXPECT_EQ(scheduler.current(), urgent);
}

TEST_F(ParallelSchedulerTest, AThreadSuspendedByAnotherCoreStopsAtItsNextCheck)
{
    auto &scheduler = cpu->m_scheduler;
    const auto handle = scheduler.mainHandle();
    scheduler.leaveCore();
    scheduler.enterCore(0);
    scheduler.suspend(*cpu, handle);
    scheduler.leaveCore();
    scheduler.enterCore(Core::Scheduler::mainCore);
    ASSERT_TRUE(scheduler.preempt(*cpu));
    EXPECT_TRUE(idle());
    EXPECT_FALSE(scheduler.takeReady(*cpu));
    scheduler.resume(handle);
    EXPECT_TRUE(scheduler.takeReady(*cpu));
}

TEST_F(ParallelSchedulerTest, IdleCoresJumpToTheNextTimedWakeUp)
{
    auto &scheduler = cpu->m_scheduler;
    const auto before = scheduler.now();
    scheduler.sleep(*cpu, 5000);
    ASSERT_TRUE(idle());
    EXPECT_TRUE(scheduler.anySleeper());
    EXPECT_FALSE(scheduler.skipToNextWake(4999));
    EXPECT_EQ(scheduler.now(), before);
    EXPECT_TRUE(scheduler.skipToNextWake(5000));
    EXPECT_EQ(scheduler.now(), before + 5000);
    EXPECT_TRUE(scheduler.takeReady(*cpu));
}

TEST(ParallelCores, CompareExchangeReportsTheHeldGuestValue)
{
    Core::Memory memory(0x4000);
    memory.write<std::uint32_t>(APP + 0x20, 7);
    std::uint32_t expected = 6;
    EXPECT_FALSE(memory.compareExchange<std::uint32_t>(APP + 0x20, expected, 9));
    EXPECT_EQ(expected, 7u);
    EXPECT_TRUE(memory.compareExchange<std::uint32_t>(APP + 0x20, expected, 9));
    EXPECT_EQ(memory.read<std::uint32_t>(APP + 0x20), 9u);
    // A write into decoded code is noticed, as with Memory::write.
    memory.markCodePage(0x20);
    const auto epoch = memory.codeEpoch();
    expected = 9;
    EXPECT_TRUE(memory.compareExchange<std::uint32_t>(APP + 0x20, expected, 10));
    EXPECT_TRUE(memory.codeWritten());
    EXPECT_NE(memory.codeEpoch(), epoch);
}

TEST(ParallelCores, GuestLockExcludesTheOtherThreads)
{
    Core::GuestLock lock;
    int counter = 0;
    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&] {
            for (int i = 0; i < 50000; ++i) {
                lock.lock();
                ++counter;
                lock.unlock();
            }
        });
    threads.clear();
    EXPECT_EQ(counter, 200000);
}

TEST(ParallelCores, InterpretedCoresShareMemoryAtomically) { incrementOnEveryCore(); }

#ifdef WEMU_HAS_HOST_JIT
TEST(ParallelCores, CompiledCoresShareMemoryAtomically)
{
    const ScopedVariable jit(Core::Jit::kHostJitEnv);
    incrementOnEveryCore();
}
#endif
