#include <map>
#include <random>
#include <vector>

#include "TestFixture.hpp"
#include "cpu/interpreter/SyscallHandler.hpp"
#include "hle/Coreinit.hpp"
#include "hle/CoreinitExtra.hpp"

// MEM expanded-heap HLE: allocations must come from WITHIN the heap's own [base, base+size) region
// (not the global pool), so the game's pointer arithmetic over its heap region stays consistent.
class ExpHeapTest : public InstructionTest {
    protected:
        void SetUp() override
        {
            InstructionTest::SetUp();
            RegisterCoreinitFunctions();
        }

        static void call(const char *name) { Core::syscallHandler.get(name)(*cpu); }

        std::uint32_t createHeap(std::uint32_t base, std::uint32_t size)
        {
            cpu->m_gpr[3] = base;
            cpu->m_gpr[4] = size;
            cpu->m_gpr[5] = 0;
            call("MEMCreateExpHeapEx");
            return cpu->m_gpr[3];
        }

        std::uint32_t alloc(std::uint32_t handle, std::uint32_t size, std::uint32_t align)
        {
            cpu->m_gpr[3] = handle;
            cpu->m_gpr[4] = size;
            cpu->m_gpr[5] = align;
            call("MEMAllocFromExpHeapEx");
            return cpu->m_gpr[3];
        }
};

TEST_F(ExpHeapTest, AllocationsStayWithinRegion)
{
    constexpr std::uint32_t BASE = 0x28000000, SIZE = 0x10000;
    EXPECT_EQ(createHeap(BASE, SIZE), BASE); // handle == region base

    const std::uint32_t a = alloc(BASE, 0x100, 0x20);
    EXPECT_GE(a, BASE);
    EXPECT_LT(a + 0x100, BASE + SIZE);
    EXPECT_EQ(a % 0x20, 0u); // honoured alignment

    const std::uint32_t b = alloc(BASE, 0x100, 0x20);
    EXPECT_GE(b, a + 0x100); // distinct, after the first allocation
    EXPECT_LT(b + 0x100, BASE + SIZE);
}

TEST_F(ExpHeapTest, FrameHeapCheckpointsRestoreBothEndsAndPopNewerStates)
{
    constexpr unsigned heap = 0x28300000;
    cpu->m_gpr[3] = heap;
    cpu->m_gpr[4] = 0x1000;
    cpu->m_gpr[5] = 0;
    call("MEMCreateFrmHeapEx");
    auto allocate = [&](unsigned size, int alignment) {
        cpu->m_gpr[3] = heap;
        cpu->m_gpr[4] = size;
        cpu->m_gpr[5] = alignment;
        call("MEMAllocFromFrmHeapEx");
        return cpu->m_gpr[3];
    };
    auto record = [&](unsigned tag) {
        cpu->m_gpr[3] = heap;
        cpu->m_gpr[4] = tag;
        call("MEMRecordStateForFrmHeap");
        return cpu->m_gpr[3];
    };
    auto restore = [&](unsigned tag) {
        cpu->m_gpr[3] = heap;
        cpu->m_gpr[4] = tag;
        call("MEMFreeByStateToFrmHeap");
        return cpu->m_gpr[3];
    };
    const auto first = allocate(32, 32);
    const auto tail = allocate(64, -64);
    EXPECT_EQ(record(0x1111), 1u);
    const auto afterCheckpoint = allocate(100, 4);
    EXPECT_EQ(record(0x2222), 1u);
    EXPECT_NE(allocate(128, -32), 0u);
    EXPECT_EQ(restore(0xFFFF), 0u);
    EXPECT_EQ(restore(0x1111), 1u);
    EXPECT_EQ(restore(0x2222), 0u);
    EXPECT_EQ(allocate(100, 4), afterCheckpoint - 16); // checkpoint itself was released
    EXPECT_EQ(allocate(64, -64), tail - 64);
    cpu->m_gpr[3] = heap;
    cpu->m_gpr[4] = 1;
    call("MEMFreeToFrmHeap");
    EXPECT_EQ(allocate(32, 32), first);
    EXPECT_EQ(allocate(64, -64), tail - 128); // head reset preserves tail allocations
    cpu->m_gpr[3] = heap;
    cpu->m_gpr[4] = 3;
    call("MEMFreeToFrmHeap");
    EXPECT_EQ(allocate(64, -64), tail);
    EXPECT_EQ(restore(0), 0u);
}

TEST_F(ExpHeapTest, BlockSizeQueryFindsExactLiveAllocationWithoutHeapArgument)
{
    constexpr unsigned base = 0x28100000;
    const auto heap = createHeap(base, 0x10000);
    const auto block = alloc(heap, 99, 0x40);
    cpu->m_gpr[3] = block;
    call("MEMGetSizeForMBlockExpHeap");
    EXPECT_EQ(cpu->m_gpr[3], 100u);
    cpu->m_gpr[3] = block + 1;
    call("MEMGetSizeForMBlockExpHeap");
    EXPECT_EQ(cpu->m_gpr[3], 0u);
    cpu->m_gpr[3] = heap;
    cpu->m_gpr[4] = block;
    call("MEMFreeToExpHeap");
    cpu->m_gpr[3] = block;
    call("MEMGetSizeForMBlockExpHeap");
    EXPECT_EQ(cpu->m_gpr[3], 0u);
}

TEST_F(ExpHeapTest, OutOfSpaceReturnsZero)
{
    constexpr std::uint32_t BASE = 0x28100000, SIZE = 0x1000;
    createHeap(BASE, SIZE);
    EXPECT_EQ(alloc(BASE, 0x4000, 0x20), 0u); // larger than the heap
}

TEST_F(ExpHeapTest, AllocatableSizeShrinksAfterAlloc)
{
    constexpr std::uint32_t BASE = 0x28200000, SIZE = 0x10000;
    createHeap(BASE, SIZE);

    cpu->m_gpr[3] = BASE;
    cpu->m_gpr[4] = 4; // alignment argument (honoured since the real-ExpHeap backend)
    call("MEMGetAllocatableSizeForExpHeapEx");
    const std::uint32_t before = cpu->m_gpr[3];

    alloc(BASE, 0x1000, 0x20);

    cpu->m_gpr[3] = BASE;
    cpu->m_gpr[4] = 4;
    call("MEMGetAllocatableSizeForExpHeapEx");
    const std::uint32_t after = cpu->m_gpr[3];

    EXPECT_GE(before, after + 0x1000);
}

TEST_F(ExpHeapTest, UnknownHandleFallsBackToGlobalHeap)
{
    // An allocation against a handle we never created still returns valid (global-pool) memory.
    EXPECT_NE(alloc(0x00BADBAD, 0x40, 8), 0u);
}

TEST_F(ExpHeapTest, AllocatorDescriptorHonorsHeapAlignmentAndFree)
{
    constexpr std::uint32_t heap = 0x28400000, size = 0x10000, descriptor = 0x28001000, copy = 0x28001020;
    createHeap(heap, size);
    cpu->m_memory.write<std::uint32_t>(descriptor + 12, 0xAABBCCDD);
    cpu->m_gpr[3] = descriptor;
    cpu->m_gpr[4] = heap;
    cpu->m_gpr[5] = 0x400;
    call("MEMInitAllocatorForExpHeap");
    const auto table = cpu->m_memory.read<std::uint32_t>(descriptor);
    EXPECT_NE(table, 0u);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(descriptor + 4), heap);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(descriptor + 8), 0x400u);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(descriptor + 12), 0xAABBCCDDu);
    for (unsigned offset = 0; offset < 16; offset += 4)
        cpu->m_memory.write<std::uint32_t>(copy + offset, cpu->m_memory.read<std::uint32_t>(descriptor + offset));

    cpu->m_gpr[3] = copy; // dispatch must read the descriptor, not a host map keyed by its old address
    cpu->m_gpr[4] = 0x68;
    cpu->m_lr = 0x1234;
    call("MEMAllocFromAllocator");
    const auto allocation = cpu->m_gpr[3];
    ASSERT_GE(allocation, heap + 0x80);
    ASSERT_LT(allocation + 0x68, heap + size);
    EXPECT_EQ(allocation % 0x400, 0u);
    EXPECT_EQ(cpu->m_nextPc, 0x1234u);
    cpu->m_gpr[3] = copy;
    cpu->m_gpr[4] = allocation;
    call("MEMFreeToAllocator");
    EXPECT_EQ(alloc(heap, 0x68, 0x400), allocation);
}

TEST_F(ExpHeapTest, AllocatorFunctionPointersSupportIndirectCallsAndSignedAlignment)
{
    constexpr std::uint32_t heap = 0x28500000, descriptor = 0x28002000;
    createHeap(heap, 0x10000);
    cpu->m_gpr[3] = descriptor;
    cpu->m_gpr[4] = heap;
    cpu->m_gpr[5] = static_cast<std::uint32_t>(-0x100);
    call("MEMInitAllocatorForExpHeap");
    const auto table = cpu->m_memory.read<std::uint32_t>(descriptor);
    cpu->m_ctr = cpu->m_memory.read<std::uint32_t>(table);
    cpu->m_pc = 0x4560;
    cpu->m_gpr[3] = descriptor;
    cpu->m_gpr[4] = 0x100;
    EncodedInstruction branch(0);
    branch.rt = 20;
    branch.lk = 1;
    Core::Instruction::BCTR(*cpu, branch);
    EXPECT_EQ(cpu->m_gpr[3], heap + 0xFF00);
    EXPECT_EQ(cpu->m_nextPc, 0x4564u);
    cpu->m_ctr = cpu->m_memory.read<std::uint32_t>(table + 4);
    cpu->m_gpr[4] = cpu->m_gpr[3];
    cpu->m_gpr[3] = descriptor;
    Core::Instruction::BCTR(*cpu, branch);
    EXPECT_EQ(alloc(heap, 0x100, static_cast<std::uint32_t>(-0x100)), heap + 0xFF00);
}

TEST_F(ExpHeapTest, CustomAllocatorTailCallsGuestFunctionsWithOriginalArguments)
{
    constexpr std::uint32_t descriptor = 0x28003000, table = 0x28003020;
    cpu->m_memory.write<std::uint32_t>(descriptor, table);
    cpu->m_memory.write<std::uint32_t>(table, 0x02001200);
    cpu->m_memory.write<std::uint32_t>(table + 4, 0x02001400);
    cpu->m_pc = 0x1000;
    cpu->m_lr = 0x1600;
    cpu->m_gpr[3] = descriptor;
    cpu->m_gpr[4] = 0x80;
    call("MEMAllocFromAllocator");
    EXPECT_TRUE(cpu->m_hle_redirected);
    EXPECT_EQ(cpu->m_nextPc, 0x1200u);
    EXPECT_EQ(cpu->m_lr, 0x1600u);
    EXPECT_EQ(cpu->m_gpr[3], descriptor);
    EXPECT_EQ(cpu->m_gpr[4], 0x80u);
    cpu->m_gpr[4] = 0x28004000;
    call("MEMFreeToAllocator");
    EXPECT_EQ(cpu->m_nextPc, 0x1400u);
    EXPECT_EQ(cpu->m_lr, 0x1600u);
    EXPECT_EQ(cpu->m_gpr[3], descriptor);
    EXPECT_EQ(cpu->m_gpr[4], 0x28004000u);
}

TEST_F(ExpHeapTest, ReexportAttachesFunctionToCurrentInterpreter)
{
    const auto pointer = Core::Hle::exportFunction(*cpu, "__wemu_allocatorExpAlloc");
    cpu->m_importBySentinel.erase(pointer);
    EXPECT_EQ(Core::Hle::exportFunction(*cpu, "__wemu_allocatorExpAlloc"), pointer);
    ASSERT_TRUE(cpu->m_importBySentinel.contains(pointer));
    EXPECT_EQ(*cpu->m_importBySentinel.at(pointer), "__wemu_allocatorExpAlloc");
}

TEST_F(ExpHeapTest, FrameHeapSizeCanBeAllocated)
{
    constexpr std::uint32_t BASE = 0x28300000, SIZE = 0x10000;
    cpu->m_gpr[3] = BASE;
    cpu->m_gpr[4] = SIZE;
    cpu->m_gpr[5] = 0;
    call("MEMCreateFrmHeapEx");
    ASSERT_EQ(cpu->m_gpr[3], BASE);

    cpu->m_gpr[4] = 0x100;
    call("MEMGetAllocatableSizeForFrmHeapEx");
    const std::uint32_t available = cpu->m_gpr[3];
    ASSERT_GT(available, 0u);
    ASSERT_LT(available, SIZE);

    cpu->m_gpr[3] = BASE;
    cpu->m_gpr[4] = available;
    cpu->m_gpr[5] = 0x100;
    call("MEMAllocFromFrmHeapEx");
    EXPECT_EQ(cpu->m_gpr[3] % 0x100, 0u);
    EXPECT_EQ(cpu->m_gpr[3] + available, BASE + SIZE);

    cpu->m_gpr[3] = BASE;
    cpu->m_gpr[4] = 0x100;
    call("MEMGetAllocatableSizeForFrmHeapEx");
    EXPECT_EQ(cpu->m_gpr[3], 0u);
}

// The heap chooses the same first-fit block as a plain address-ordered walk of the free list,
// from the bottom and from the top (negative alignment), through thousands of fragmenting
// allocations and coalescing frees.
TEST_F(ExpHeapTest, FirstFitMatchesAddressOrderedWalkOnFragmentedHeap)
{
    constexpr std::uint32_t BASE = 0x29000000, SIZE = 0x400000, DATA = BASE + 0x80;
    ASSERT_EQ(createHeap(BASE, SIZE), BASE);
    std::map<std::uint32_t, std::uint32_t> free{{DATA, BASE + SIZE - DATA}}, used;
    const auto reference = [&](std::uint32_t size, std::int32_t alignSigned) -> std::uint32_t {
        const bool fromTop = alignSigned < 0;
        std::uint32_t align = std::max<std::uint32_t>(fromTop ? -alignSigned : alignSigned, 4);
        size = (std::max(size, 1u) + 3) & ~3u;
        const auto carve = [&](std::uint32_t start, std::uint32_t len, std::uint32_t p) {
            free.erase(start);
            if (p > start)
                free[start] = p - start;
            if (start + len > p + size)
                free[p + size] = start + len - (p + size);
            used[p] = size;
            return p;
        };
        if (!fromTop) {
            for (const auto [start, len]: free)
                if (const auto p = (start + align - 1) & ~(align - 1); p + size <= start + len && p + size > p)
                    return carve(start, len, p);
        } else {
            for (auto it = free.rbegin(); it != free.rend(); ++it)
                if (const auto end = it->first + it->second; end >= size)
                    if (const auto p = (end - size) & ~(align - 1); p >= it->first)
                        return carve(it->first, it->second, p);
        }
        return 0;
    };
    const auto release = [&](std::uint32_t p) {
        const auto size = used.at(p);
        used.erase(p);
        const auto [at, inserted] = free.emplace(p, size);
        ASSERT_TRUE(inserted);
        if (const auto next = std::next(at); next != free.end() && at->first + at->second == next->first) {
            at->second += next->second;
            free.erase(next);
        }
        if (at != free.begin())
            if (const auto prev = std::prev(at); prev->first + prev->second == at->first) {
                prev->second += at->second;
                free.erase(at);
            }
    };
    std::mt19937 random(1234);
    std::vector<std::uint32_t> live;
    for (int step = 0; step < 6000; ++step) {
        if (live.empty() || random() % 5 < 3) {
            const std::uint32_t size = random() % 4 ? random() % 0x400 : random() % 0x8000;
            const std::int32_t alignments[]{4, 8, 0x20, 0x40, 0x100, 0x1000, -4, -0x20, -0x100};
            const auto align = alignments[random() % std::size(alignments)];
            const auto expected = reference(size, align);
            ASSERT_EQ(alloc(BASE, size, std::uint32_t(align)), expected) << "step " << step;
            if (expected)
                live.push_back(expected);
        } else {
            const auto index = random() % live.size();
            const auto p = live[index];
            live[index] = live.back();
            live.pop_back();
            release(p);
            cpu->m_gpr[3] = BASE;
            cpu->m_gpr[4] = p;
            call("MEMFreeToExpHeap");
        }
    }
    std::uint32_t total = 0;
    for (const auto [start, len]: free)
        total += len;
    cpu->m_gpr[3] = BASE;
    call("MEMGetTotalFreeSizeForExpHeap");
    EXPECT_EQ(cpu->m_gpr[3], total);
    EXPECT_GT(free.size(), 100u); // the walk really was fragmented
}
