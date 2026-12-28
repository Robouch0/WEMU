#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <type_traits>
#include <thread>
#include <utility>

#include "cpu/memory/Memory.hpp"

TEST(MemoryTest, ReallocationPreservesContentsAcrossGrowthShrinkAndMove)
{
    Core::Memory memory;
    auto p = memory.heapReallocate(0, 4);
    memory.write<unsigned>(p, 0x12345678);
    // An intervening allocation makes this exercise a real copy.
    const auto neighbor = memory.heapAllocate(16, 8);
    memory.write<unsigned>(neighbor, 0xDEADBEEF);
    p = memory.heapReallocate(p, 32);
    ASSERT_NE(p, 0u);
    EXPECT_EQ(memory.read<unsigned>(p), 0x12345678u);
    EXPECT_EQ(memory.read<unsigned>(neighbor), 0xDEADBEEFu);
    Core::Memory moved(std::move(memory));
    p = moved.heapReallocate(p, 2);
    ASSERT_NE(p, 0u);
    EXPECT_EQ(moved.read<std::uint16_t>(p), 0x1234);
    EXPECT_EQ(moved.heapReallocate(p, 0), 0u);
    EXPECT_EQ(moved.heapReallocate(p, 4), 0u); // old allocation is no longer live
}

TEST(MemoryTest, FreedAllocationsCoalesceAndRepeatedAlignedAllocationsStayBounded)
{
    Core::Memory memory;
    const auto a = memory.heapAllocate(64, 64);
    const auto b = memory.heapAllocate(64, 64);
    const auto neighbor = memory.heapAllocate(32, 8);
    memory.write<unsigned>(neighbor, 0x12345678);
    memory.heapFree(b);
    memory.heapFree(a);
    EXPECT_EQ(memory.heapAllocate(128, 64), a);
    memory.heapFree(a);
    for (unsigned i = 0; i < 10000; ++i) {
        const auto p = memory.heapAllocate(80, 16);
        ASSERT_EQ(p, a);
        memory.heapFree(p);
    }
    EXPECT_EQ(memory.read<unsigned>(neighbor), 0x12345678u);
    EXPECT_EQ(memory.heapAllocate(4, 6), 0u);
    EXPECT_EQ(memory.heapAllocate(0xFFFFFFFFu, 8), 0u);
}

static_assert(!std::is_copy_constructible_v<Core::Memory>);
static_assert(!std::is_copy_assignable_v<Core::Memory>);
static_assert(std::is_nothrow_move_constructible_v<Core::Memory>);
static_assert(std::is_nothrow_move_assignable_v<Core::Memory>);

TEST(MemoryTest, MainStackSupportsFramesLargerThan64KiB)
{
    Core::Memory memory(16);
    // A 0x10018-byte frame below a normal main-thread SP, as used during title startup.
    constexpr unsigned previousSp = 0xC0FFFD58, frame = previousSp - 0x10018;
    ASSERT_NO_THROW(memory.write<unsigned>(frame, previousSp));
    EXPECT_EQ(memory.read<unsigned>(frame), previousSp);
    EXPECT_NE(memory.hostPtr(0xC0F00000, 0x100000), nullptr);
    EXPECT_EQ(memory.hostPtr(0xC1000000), nullptr);
}

namespace {
    constexpr std::uint32_t app = Core::Memory::ApplicationCode;
    constexpr std::array<std::pair<std::uint32_t, std::uint32_t>, 6> regions{{
            {app, 16},
            {Core::Memory::STACK_BASE, Core::Memory::STACK_SIZE},
            {Core::Memory::DIMPORT_BASE, Core::Memory::DIMPORT_SIZE},
            {Core::Memory::LOCKED_CACHE_BASES[0], Core::Memory::LOCKED_CACHE_SIZE},
            {Core::Memory::LOCKED_CACHE_BASES[1], Core::Memory::LOCKED_CACHE_SIZE},
            {Core::Memory::LOCKED_CACHE_BASES[2], Core::Memory::LOCKED_CACHE_SIZE},
    }};

    template<typename T>
    class MemoryAccessTest : public ::testing::Test {
        protected:
            Core::Memory memory{16};
    };
    using AccessTypes = ::testing::Types<std::uint8_t, std::uint16_t, std::uint32_t, std::uint64_t>;
    TYPED_TEST_SUITE(MemoryAccessTest, AccessTypes);

    TYPED_TEST(MemoryAccessTest, LastCompleteValueFitsAndUsesBigEndianBytes)
    {
        constexpr auto value = static_cast<TypeParam>(0x123456789ABCDEF0ull);
        for (const auto &[base, size]: regions) {
            SCOPED_TRACE(base);
            const auto address = base + size - static_cast<std::uint32_t>(sizeof(TypeParam));
            this->memory.template write<TypeParam>(address, value);
            EXPECT_EQ(this->memory.template read<TypeParam>(address), value);
            const auto *bytes = this->memory.hostPtr(address, sizeof(TypeParam));
            ASSERT_NE(bytes, nullptr);
            for (unsigned i = 0; i < sizeof(TypeParam); ++i)
                EXPECT_EQ(bytes[i], (value >> (8 * (sizeof(TypeParam) - i - 1))) & 0xFF);
        }
    }

    TYPED_TEST(MemoryAccessTest, BoundaryCrossingThrowsWithoutPartiallyWriting)
    {
        constexpr auto value = static_cast<TypeParam>(0x123456789ABCDEF0ull);
        for (const auto &[base, size]: regions) {
            SCOPED_TRACE(base);
            const auto address = base + size - static_cast<std::uint32_t>(sizeof(TypeParam));
            this->memory.template write<TypeParam>(address, value);
            EXPECT_THROW(this->memory.template read<TypeParam>(address + 1), Core::MemoryException);
            EXPECT_THROW(this->memory.template write<TypeParam>(address + 1, 0), Core::MemoryException);
            EXPECT_EQ(this->memory.template read<TypeParam>(address), value);
            EXPECT_EQ(this->memory.hostPtr(address + 1, sizeof(TypeParam)), nullptr);
        }
    }

    TYPED_TEST(MemoryAccessTest, UnalignedValuesRoundTripWithinEachRegion)
    {
        constexpr auto value = static_cast<TypeParam>(0x123456789ABCDEF0ull);
        for (const auto &[base, size]: regions) {
            SCOPED_TRACE(base);
            this->memory.template write<TypeParam>(base + 1, value);
            EXPECT_EQ(this->memory.template read<TypeParam>(base + 1), value);
        }
    }
} // namespace

TEST(MemoryTest, RejectsThePreviouslyUncheckedShortBufferReadAndWrite)
{
    Core::Memory memory(6);
    memory.write<std::uint16_t>(app + 4, 0xCAFE);
    EXPECT_THROW(memory.read<std::uint32_t>(app + 4), Core::MemoryException);
    EXPECT_THROW(memory.write<std::uint32_t>(app + 4, 0), Core::MemoryException);
    EXPECT_EQ(memory.read<std::uint16_t>(app + 4), 0xCAFE);
}

TEST(MemoryTest, RejectsEmptyUnmappedAndOversizedHostRanges)
{
    Core::Memory memory(16);
    EXPECT_EQ(memory.hostPtr(app, 0), nullptr);
    EXPECT_EQ(memory.hostPtr(app - 1, 2), nullptr);
    EXPECT_EQ(memory.hostPtr(app + 16), nullptr);
    EXPECT_EQ(memory.hostPtr(UINT32_MAX, 8), nullptr);
    EXPECT_EQ(memory.hostPtr(app, std::numeric_limits<std::size_t>::max()), nullptr);
    EXPECT_THROW(memory.read<std::uint64_t>(UINT32_MAX), Core::MemoryException);
    EXPECT_THROW(memory.write<std::uint64_t>(UINT32_MAX, 0), Core::MemoryException);
    EXPECT_EQ(std::as_const(memory).hostPtr(app, 16), memory.hostPtr(app, 16));
}

TEST(MemoryTest, DirectPagesLeadToTheSameBytesExceptAtRegionEnds)
{
    using Memory = Core::Memory;
    constexpr unsigned page = 1u << Memory::kCodePageShift;
    Memory memory(5 * page + 100);
    const auto *loads = memory.directPages(), *stores = loads + Memory::kGuestPages;
    ASSERT_NE(loads, nullptr);
    const auto host = [](const auto *pages, std::uint32_t address) {
        const auto bias = pages[address >> Memory::kCodePageShift].load();
        return bias ? reinterpret_cast<const std::uint8_t *>(bias + address) : nullptr;
    };
    for (const auto &[base, pages]: {std::pair{app, 4u}, {Memory::STACK_BASE, Memory::STACK_SIZE / page - 1},
                                     {Memory::OVERLAY_ARENA_BASE, Memory::OVERLAY_ARENA_SIZE / page - 1},
                                     {Memory::LOCKED_CACHE_BASES[1], Memory::LOCKED_CACHE_SIZE / page - 1}}) {
        SCOPED_TRACE(base);
        for (const auto address: {base, base + 12, base + pages * page - 1}) {
            EXPECT_EQ(host(loads, address), std::as_const(memory).hostPtr(address));
            EXPECT_EQ(host(stores, address), std::as_const(memory).hostPtr(address));
        }
        // An access starting there may run past the region.
        EXPECT_EQ(host(loads, base + pages * page), nullptr);
        EXPECT_EQ(host(stores, base + pages * page), nullptr);
        EXPECT_EQ(host(loads, base - 1), nullptr);
    }
}

TEST(MemoryTest, DirectStoresAvoidCodeAndWatchedPages)
{
    using Memory = Core::Memory;
    constexpr unsigned page = 1u << Memory::kCodePageShift;
    Memory memory(200 * page);
    memory.markCodePage(3 * page);
    const auto *loads = memory.directPages(), *stores = loads + Memory::kGuestPages;
    const auto refused = [&] {
        std::vector<unsigned> pages;
        for (unsigned p = 0; p < 199; ++p) {
            EXPECT_NE(loads[(app >> Memory::kCodePageShift) + p].load(), 0u);
            if (!stores[(app >> Memory::kCodePageShift) + p].load())
                pages.push_back(p);
        }
        return pages;
    };
    // Each time with the page before, whose last bytes may start a store that runs into it.
    EXPECT_EQ(refused(), (std::vector<unsigned>{2, 3}));
    memory.markCodePage(0);
    memory.markCodePage(64 * page);
    memory.markCodePage(101 * page);
    memory.watchWrites(app + 100 * page + 8, 4);
    EXPECT_EQ(refused(), (std::vector<unsigned>{0, 2, 3, 63, 64, 99, 100, 101}));
    memory.clearCodePages();
    EXPECT_EQ(refused(), (std::vector<unsigned>{99, 100}));
}

// The replay thread starts watching pages while the CPU thread drops its decoded code.
TEST(MemoryTest, WatchedPagesSurviveAConcurrentCodeReset)
{
    using Memory = Core::Memory;
    constexpr unsigned page = 1u << Memory::kCodePageShift, pages = 256;
    Memory memory((pages + 2) * page);
    const auto *stores = memory.directPages() + Memory::kGuestPages + (app >> Memory::kCodePageShift);
    for (unsigned p = 0; p < pages; ++p)
        memory.markCodePage(p * page);
    std::thread watcher([&] {
        for (unsigned p = 0; p < pages; p += 2)
            memory.watchWrites(app + p * page, 1);
    });
    for (unsigned round = 0; round < 200; ++round) {
        for (unsigned p = 0; p < pages; ++p)
            memory.markCodePage(p * page);
        memory.clearCodePages();
    }
    watcher.join();
    for (unsigned p = 0; p < pages; p += 2) {
        EXPECT_EQ(stores[p].load(), 0u) << p;
        const auto before = memory.writeGeneration(app + p * page, 1);
        memory.write<std::uint8_t>(app + p * page, 1);
        EXPECT_NE(memory.writeGeneration(app + p * page, 1), before) << p;
    }
}

TEST(MemoryTest, EmptyMainRegionStillAllowsStackAndImportAccess)
{
    Core::Memory memory(0);
    EXPECT_EQ(memory.hostPtr(app), nullptr);
    EXPECT_THROW(memory.read<std::uint8_t>(app), Core::MemoryException);
    memory.write<std::uint32_t>(Core::Memory::STACK_BASE, 0x12345678);
    memory.write<std::uint32_t>(Core::Memory::DIMPORT_BASE, 0xABCDEF01);
    EXPECT_EQ(memory.read<std::uint32_t>(Core::Memory::STACK_BASE), 0x12345678u);
    EXPECT_EQ(memory.read<std::uint32_t>(Core::Memory::DIMPORT_BASE), 0xABCDEF01u);
}

TEST(MemoryTest, LoaderAllocationValidatesTheCompleteMainMemoryRange)
{
    Core::Memory memory(6);
    const auto &view = std::as_const(memory);
    EXPECT_NE(view.allocate(app, 6), 0u);
    EXPECT_NE(view.allocate(app + 4, 2), 0u);
    EXPECT_EQ(view.allocate(app + 4, 4), 0u);
    EXPECT_EQ(view.allocate(app, 0), 0u);
    EXPECT_EQ(view.allocate(app - 1, 2), 0u);
    EXPECT_EQ(view.allocate(app, std::numeric_limits<std::size_t>::max()), 0u);
    EXPECT_EQ(view.translate(app + 6), 0u);
}

TEST(MemoryTest, MovesKeepAllRegionPointersAndHeapProgressStable)
{
    Core::Memory source(Core::Memory::HEAP_BASE - app + 32);
    auto *mainPointer = source.hostPtr(app);
    auto *stackPointer = source.hostPtr(Core::Memory::STACK_BASE);
    auto *importPointer = source.hostPtr(Core::Memory::DIMPORT_BASE);
    source.write<std::uint32_t>(app, 0xABCDEF01);
    source.write<std::uint32_t>(Core::Memory::STACK_BASE, 0x12345678);
    source.write<std::uint32_t>(Core::Memory::DIMPORT_BASE, 0x87654321);
    EXPECT_EQ(source.heapAllocate(16, 16), Core::Memory::HEAP_BASE);
    Core::Memory moved(std::move(source));
    Core::Memory destination(8);
    destination = std::move(moved);
    EXPECT_EQ(destination.hostPtr(app), mainPointer);
    EXPECT_EQ(destination.hostPtr(Core::Memory::STACK_BASE), stackPointer);
    EXPECT_EQ(destination.hostPtr(Core::Memory::DIMPORT_BASE), importPointer);
    EXPECT_EQ(destination.read<std::uint32_t>(app), 0xABCDEF01u);
    EXPECT_EQ(destination.read<std::uint32_t>(Core::Memory::STACK_BASE), 0x12345678u);
    EXPECT_EQ(destination.read<std::uint32_t>(Core::Memory::DIMPORT_BASE), 0x87654321u);
    EXPECT_EQ(destination.heapAllocate(16, 16), Core::Memory::HEAP_BASE + 16);
}

TEST(MemoryTest, WriteGenerationsTrackStoresIntoWatchedPages)
{
    Core::Memory memory(0x10000);
    constexpr std::uint32_t texture = app + 0x2000, other = app + 0x8000;
    EXPECT_FALSE(memory.writeGeneration(texture, 0x1000));
    memory.watchWrites(texture, 0x1000);
    const auto initial = memory.writeGeneration(texture, 0x1000);
    ASSERT_TRUE(initial);
    // Stores elsewhere, or reads, leave the generation alone.
    memory.write<std::uint32_t>(other, 1);
    (void) memory.read<std::uint32_t>(texture);
    (void) std::as_const(memory).hostPtr(texture, 16);
    EXPECT_EQ(memory.writeGeneration(texture, 0x1000), initial);
    // Stores and writable views, including ones straddling into the range, advance it.
    memory.write<std::uint32_t>(texture + 0x40, 2);
    const auto stored = memory.writeGeneration(texture, 0x1000);
    EXPECT_NE(stored, initial);
    memory.write<std::uint32_t>(texture - 2, 3);
    EXPECT_NE(memory.writeGeneration(texture, 0x1000), stored);
    const auto straddled = memory.writeGeneration(texture, 0x1000);
    ASSERT_NE(memory.hostPtr(texture + 0x800, 8), nullptr);
    EXPECT_NE(memory.writeGeneration(texture, 0x1000), straddled);
    // Unwatched pages, ranges outside main RAM and the overlay arena, and untracked stores report nothing.
    EXPECT_FALSE(memory.writeGeneration(texture, 0x2000));
    EXPECT_FALSE(memory.writeGeneration(Core::Memory::STACK_BASE, 16));
    memory.setUntrackedStores(true);
    EXPECT_FALSE(memory.writeGeneration(texture, 0x1000));
}

TEST(MemoryTest, WriteGenerationsTrackTheOverlayArena)
{
    using Core::Memory;
    Memory memory(0x10000);
    constexpr std::uint32_t texture = Memory::OVERLAY_ARENA_BASE + 0x5000, end = Memory::OVERLAY_ARENA_BASE + Memory::OVERLAY_ARENA_SIZE;
    const auto *direct = memory.directPages() + Memory::kGuestPages;
    const auto stores = [&](std::uint32_t address) { return direct[address >> Memory::kCodePageShift].load() != 0; };
    EXPECT_FALSE(memory.writeGeneration(texture, 0x2000));
    EXPECT_TRUE(stores(texture - 0x1000) && stores(texture) && stores(texture + 0x1000) && stores(texture + 0x2000));
    memory.watchWrites(texture, 0x2000);
    // Neither the watched pages nor the one before, whose last store may run into them, are written directly.
    EXPECT_FALSE(stores(texture - 0x1000) || stores(texture) || stores(texture + 0x1000));
    EXPECT_TRUE(stores(texture - 0x2000) && stores(texture + 0x2000));
    auto last = memory.writeGeneration(texture, 0x2000);
    ASSERT_TRUE(last);
    const auto advanced = [&] { return std::exchange(last, memory.writeGeneration(texture, 0x2000)) != last; };
    memory.write<std::uint32_t>(texture - 4, 1);
    memory.write<std::uint32_t>(texture + 0x2000, 1);
    memory.write<std::uint32_t>(0x02000000 + 0x5000, 1); // the same offset in main RAM
    (void) std::as_const(memory).hostPtr(texture, 16);
    EXPECT_FALSE(advanced());
    memory.write<std::uint8_t>(texture + 0x1FFF, 2);
    EXPECT_TRUE(advanced());
    memory.write<std::uint32_t>(texture - 2, 3);
    EXPECT_TRUE(advanced());
    ASSERT_NE(memory.hostPtr(texture - 0x800, 0x1000), nullptr);
    EXPECT_TRUE(advanced());
    std::uint32_t expected = 0;
    EXPECT_TRUE(memory.compareExchange<std::uint32_t>(texture + 0x40, expected, 7));
    EXPECT_TRUE(advanced());
    // The arena's last page; nothing past it.
    memory.watchWrites(end - 16, 16);
    EXPECT_TRUE(memory.writeGeneration(end - 16, 16));
    EXPECT_FALSE(memory.writeGeneration(end - 16, 17));
    // Pages watched before the direct table exists stay out of it.
    Memory watchedFirst(0x10000);
    watchedFirst.watchWrites(texture, 1);
    EXPECT_EQ(watchedFirst.directPages()[Memory::kGuestPages + (texture >> Memory::kCodePageShift)].load(), 0u);
}

TEST(MemoryTest, WatchedRangesPreserveHolesAndExactBitmapWordBoundaries)
{
    Core::Memory memory(0x100000);
    constexpr auto pageBytes = 0x1000u;
    constexpr auto first = app + 63 * pageBytes;
    memory.watchWrites(first, pageBytes);
    memory.watchWrites(first + 2 * pageBytes, 65 * pageBytes);
    EXPECT_FALSE(memory.writeGeneration(first, 67 * pageBytes)); // page 64 is still a hole
    EXPECT_TRUE(memory.writeGeneration(first + 2 * pageBytes, 65 * pageBytes));
    memory.watchWrites(first + pageBytes, pageBytes);
    EXPECT_EQ(memory.slowPages()[0].load(), std::uint64_t{1} << 63);
    EXPECT_EQ(memory.slowPages()[1].load(), ~std::uint64_t{0});
    EXPECT_EQ(memory.slowPages()[2].load(), 3u);
    const auto before = memory.writeGeneration(first, 67 * pageBytes);
    ASSERT_TRUE(before);
    for (unsigned page = 0; page < 67; ++page)
        memory.write<std::uint32_t>(first + page * pageBytes, page);
    EXPECT_EQ(memory.writeGeneration(first, 67 * pageBytes), *before + 67);
    // Neighboring pages must remain unwatched and must not affect the range.
    memory.write<std::uint32_t>(first - pageBytes, 1);
    memory.write<std::uint32_t>(first + 67 * pageBytes, 2);
    EXPECT_EQ(memory.writeGeneration(first, 67 * pageBytes), *before + 67);
    EXPECT_FALSE(memory.writeGeneration(first - pageBytes, pageBytes));
    EXPECT_FALSE(memory.writeGeneration(first + 67 * pageBytes, pageBytes));
}
