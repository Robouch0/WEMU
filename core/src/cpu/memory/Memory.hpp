// //

#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <vector>

#include "exception/Exception.hpp"

#ifdef __linux__
    #include <sys/mman.h>
#endif

namespace Core {

    class MemoryException final : public Core::Exception {
        public:
            explicit MemoryException(const std::string &errorMessage) : Core::Exception("MemoryException", errorMessage) {}

            ~MemoryException() override = default;

            [[nodiscard]] bool isFatal() const override { return true; }
    };

    class Memory {
        public:
            enum MemoryMap : std::uint32_t {
                ApplicationCode = 0x02000000,
                ApplicationData = 0x10000000,
                ApplicationMemoryEnd = 0x6D000000,
                GraphicsResources = 0xF4000000,
                GraphicsResourcesEnd = 0xF6000000
            };

            static constexpr uint32_t STACK_SIZE = 0x100000; // 1 MB
            // The initial SP is 0xC0FFFFF0 and the stack grows down. Back the full
            // megabyte below that top; 0xC0FF0000 provided only 64 KB of usable stack.
            static constexpr uint32_t STACK_BASE = 0xC1000000 - STACK_SIZE;
            // Internal HLE pool (0x26000000..0x28000000). The guest-visible MEM2 arena that the
            // title allocates from starts at 0x28000000 (see hle/MemHeap.cpp) — keep out of it.
            static constexpr uint32_t HEAP_BASE = 0x26000000;
            static constexpr uint32_t MIN_HEAP_ALIGN = 4;
            static constexpr uint32_t DIMPORT_BASE = 0xC0000000; // dimport slots
            static constexpr uint32_t DIMPORT_SIZE = 0x4000; // 16 KB
            static constexpr std::uint32_t LOCKED_CACHE_SIZE = 0x4000;
            static constexpr std::array<std::uint32_t, 3> LOCKED_CACHE_BASES{0xFFC00000, 0xFFC40000, 0xFFC80000};
            // Cafe OS overlay arena: 448 MB the system lends to a title that calls
            // OSEnableOverlayArena. Titles may hard-code its address instead of querying
            // OSGetOverlayArenaRange, so it lives at the hardware location.
            static constexpr std::uint32_t OVERLAY_ARENA_BASE = 0xA0000000;
            static constexpr std::uint32_t OVERLAY_ARENA_SIZE = 0x1C000000;

            explicit Memory(const std::size_t &size = ApplicationMemoryEnd - ApplicationCode) :
                m_memory(), m_virtAddress(ApplicationCode), m_memSize(size)
            {
                // Guest code walks pointers across hundreds of MB: back RAM with transparent huge
                // pages (requested before the zero fill touches it) to spare TLB misses.
                m_memory.reserve(size);
                adviseHugePages(m_memory.data(), size);
                m_memory.resize(size);
                m_stack.resize(STACK_SIZE);
                m_dimport.resize(DIMPORT_SIZE);
                m_lockedCache.resize(LOCKED_CACHE_SIZE * LOCKED_CACHE_BASES.size());
                // calloc hands out lazily zeroed pages for a block this large, so the arena costs
                // nothing until a title touches it.
                m_overlayArena.reset(static_cast<char *>(std::calloc(OVERLAY_ARENA_SIZE, 1)));
                // Main RAM's pages, then the overlay arena's.
                m_overlayPages = ((size >> kCodePageShift) / 64 + 1) * 64;
                const auto trackedPages = m_overlayPages + (OVERLAY_ARENA_SIZE >> kCodePageShift);
                m_tracking = std::make_unique<WriteTracking>((trackedPages + 63) / 64, trackedPages);
                m_slowPages = m_tracking->slowPages.data();
            }

            // Guest RAM has one owner. Transfer its buffers without copying or reallocating them.
            Memory(const Memory &) = delete;
            Memory &operator=(const Memory &) = delete;
            Memory(Memory &&) noexcept = default;
            Memory &operator=(Memory &&) noexcept = default;

            [[nodiscard]] static constexpr std::uint32_t alignUp(std::uint32_t value, std::uint32_t align) noexcept
            {
                return (value + align - 1) & ~(align - 1);
            }

            // Returns a contiguous view only when the entire non-empty range fits in one region.
            // Subtraction-based checks reject boundary crossings without wrapping guest addresses.
            [[nodiscard]] const std::uint8_t *hostPtr(const std::uint32_t address, const std::size_t bytes = 1) const noexcept
            {
                if (!bytes)
                    return nullptr;
                // Main memory (code/data/heap, [ApplicationCode, ApplicationMemoryEnd)) is by far the
                // common case, so test it first: one predictable branch on the hot path. Stack and
                // dimport live at 0xC0xxxxxx, well above ApplicationMemoryEnd, so their offset here
                // exceeds m_memory.size() and correctly falls through to the checks below.
                const std::size_t offset = static_cast<std::size_t>(address) - m_virtAddress;
                if (address >= m_virtAddress && offset < m_memory.size() && bytes <= m_memory.size() - offset)
                    return reinterpret_cast<const std::uint8_t *>(m_memory.data() + offset);
                const std::size_t stackOffset = static_cast<std::size_t>(address) - STACK_BASE;
                if (address >= STACK_BASE && stackOffset < m_stack.size() && bytes <= m_stack.size() - stackOffset)
                    return reinterpret_cast<const std::uint8_t *>(m_stack.data() + stackOffset);
                const std::size_t overlayOffset = static_cast<std::size_t>(address) - OVERLAY_ARENA_BASE;
                if (m_overlayArena && address >= OVERLAY_ARENA_BASE && overlayOffset < OVERLAY_ARENA_SIZE &&
                    bytes <= OVERLAY_ARENA_SIZE - overlayOffset)
                    return reinterpret_cast<const std::uint8_t *>(m_overlayArena.get() + overlayOffset);
                const std::size_t importOffset = static_cast<std::size_t>(address) - DIMPORT_BASE;
                if (address >= DIMPORT_BASE && importOffset < m_dimport.size() && bytes <= m_dimport.size() - importOffset)
                    return reinterpret_cast<const std::uint8_t *>(m_dimport.data() + importOffset);
                for (std::size_t core = 0; core < LOCKED_CACHE_BASES.size(); ++core) {
                    const auto cacheOffset = static_cast<std::size_t>(address) - LOCKED_CACHE_BASES[core];
                    if (address >= LOCKED_CACHE_BASES[core] && cacheOffset < LOCKED_CACHE_SIZE && bytes <= LOCKED_CACHE_SIZE - cacheOffset)
                        return reinterpret_cast<const std::uint8_t *>(m_lockedCache.data() + core * LOCKED_CACHE_SIZE + cacheOffset);
                }
                return nullptr;
            }

            // A writable view may be used to replace decoded code (HLE memcpy, DMA), so it ends the
            // current code epoch when the range touches a code page.
            [[nodiscard]] std::uint8_t *hostPtr(const std::uint32_t address, const std::size_t bytes = 1) noexcept
            {
                auto *ptr = const_cast<std::uint8_t *>(std::as_const(*this).hostPtr(address, bytes));
                const std::size_t offset = static_cast<std::size_t>(address) - m_virtAddress;
                if (ptr && address >= m_virtAddress && offset < m_memory.size()) {
                    bool code = false;
                    for (std::size_t page = offset >> kCodePageShift, last = (offset + bytes - 1) >> kCodePageShift; page <= last; ++page) {
                        code |= isCode(page);
                        // The caller writes through the view now; count it before the bytes change.
                        if (isWatchedPage(page))
                            m_tracking->pageWrites[page].fetch_add(1, std::memory_order_acq_rel);
                    }
                    if (code)
                        m_tracking->codeEpoch.fetch_add(1, std::memory_order_acq_rel);
                } else if (ptr && inOverlayArena(address))
                    noteOverlayStore(address, bytes);
                return ptr;
            }

            // Main RAM is handled inline; every other case (stack, imports, locked cache, tracked
            // pages, faults) is out of line, so loads and stores stay small enough to inline into
            // each instruction handler. Unaligned guest accesses go through memcpy.
            template<typename T>
            [[nodiscard]] T read(const std::uint32_t address) const
            {
                const std::size_t offset = static_cast<std::size_t>(address) - m_virtAddress;
                if (address >= m_virtAddress && offset < m_memory.size() && sizeof(T) <= m_memory.size() - offset) [[likely]] {
                    T value;
                    std::memcpy(&value, m_memory.data() + offset, sizeof(T));
                    return std::byteswap(value);
                }
                return readOutsideRam<T>(address);
            }

            template<typename T>
            void write(const std::uint32_t address, const T value)
            {
                // Main RAM fast path, with a page check so the interpreter can leave a decoded block
                // as soon as a store touches a page holding decoded code (see markCodePage).
                const std::size_t offset = static_cast<std::size_t>(address) - m_virtAddress;
                if (address >= m_virtAddress && offset < m_memory.size() && sizeof(T) <= m_memory.size() - offset && !isSlowPage(offset) &&
                    !isSlowPage(offset + sizeof(T) - 1)) [[likely]] {
                    const auto swapped = std::byteswap(value);
                    std::memcpy(m_memory.data() + offset, &swapped, sizeof(T));
                    return;
                }
                writeSlow<T>(address, value);
            }

            // Pages of main RAM that hold decoded (cached) guest code, by memory-relative offset.
            // Memory::write raises codeWritten() when it stores into one of them. Both it and the
            // writable hostPtr() view advance codeEpoch(), so decoded blocks validated in the
            // current epoch need no word comparison. Loader views (allocate/getMemory) precede
            // decoding.
            static constexpr unsigned kCodePageShift = 12;
            void markCodePage(const std::size_t offset)
            {
                const std::size_t page = offset >> kCodePageShift;
                if (page / 64 < m_tracking->codePages.size()) {
                    m_tracking->codePages[page / 64].fetch_or(std::uint64_t{1} << (page % 64), std::memory_order_seq_cst);
                    m_slowPages[page / 64].fetch_or(std::uint64_t{1} << (page % 64), std::memory_order_relaxed);
                    refuseDirectStores(page);
                }
            }
            [[nodiscard]] bool isCodePage(const std::size_t offset) const noexcept
            {
                // Callers pass offsets inside main RAM, which the bitmap covers completely.
                return isCode(offset >> kCodePageShift);
            }
            void clearCodePages() noexcept
            {
                for (std::size_t i = 0; i < m_tracking->codePages.size(); ++i) {
                    const auto code = m_tracking->codePages[i].exchange(0, std::memory_order_seq_cst);
                    if (!code)
                        continue;
                    // Another thread may start watching these pages meanwhile: watchWrites() marks
                    // them watched before slow, so reading watchedPages last never loses one.
                    m_slowPages[i].fetch_and(~code, std::memory_order_seq_cst);
                    m_slowPages[i].fetch_or(m_tracking->watchedPages[i].load(std::memory_order_seq_cst), std::memory_order_seq_cst);
                    for (auto bits = m_directPages ? code : 0; bits; bits &= bits - 1)
                        allowDirectStores(i * 64 + static_cast<std::size_t>(std::countr_zero(bits)));
                }
                m_tracking->codeEpoch.fetch_add(1, std::memory_order_acq_rel);
            }
            // Write tracking for host caches of guest data (decoded textures, converted vertex
            // arrays), in main RAM and in the overlay arena, where some titles keep most of their
            // graphics data. watchWrites() arms the pages of a range for good; every later store into them through write() or a writable hostPtr() advances writeGeneration(). Stores
            // that bypass Memory (native code) make it report nothing while setUntrackedStores is set,
            // so callers compare bytes instead.
            void watchWrites(const std::uint32_t address, const std::size_t bytes) const noexcept
            {
                const auto pages = trackedPages(address, bytes);
                if (!pages)
                    return;
                for (auto word = pages->first / 64; word <= pages->second / 64; ++word) {
                    const auto mask = pageWordMask(pages->first, pages->second, word);
                    if ((m_tracking->watchedPages[word].load(std::memory_order_relaxed) & mask) != mask) {
                        m_tracking->watchedPages[word].fetch_or(mask, std::memory_order_seq_cst);
                        m_slowPages[word].fetch_or(mask, std::memory_order_seq_cst);
                        for (auto bits = mask; bits; bits &= bits - 1)
                            refuseDirectStores(word * 64 + static_cast<std::size_t>(std::countr_zero(bits)));
                    }
                }
            }
            [[nodiscard]] std::optional<std::uint64_t> writeGeneration(const std::uint32_t address, const std::size_t bytes) const noexcept
            {
                const auto pages = trackedPages(address, bytes);
                if (!pages || m_tracking->untracked.load(std::memory_order_relaxed))
                    return std::nullopt;
                // Validate each bitmap word once, then sum the page counters. Large
                // texture ranges otherwise reload the same watched word 64 times.
                for (auto word = pages->first / 64; word <= pages->second / 64; ++word) {
                    const auto mask = pageWordMask(pages->first, pages->second, word);
                    if ((m_tracking->watchedPages[word].load(std::memory_order_relaxed) & mask) != mask)
                        return std::nullopt;
                }
                std::uint64_t generation = 0;
                for (auto page = pages->first; page <= pages->second; ++page)
                    generation += m_tracking->pageWrites[page].load(std::memory_order_acquire);
                return generation;
            }
            // The write counter of each 4 KiB page of a range, whose sum writeGeneration() reports:
            // a copy of the range only differs from memory in pages whose counters moved since it
            // was taken. False where writeGeneration() reports nothing.
            [[nodiscard]] bool pageWriteStamps(const std::uint32_t address, const std::size_t bytes, std::vector<std::uint32_t> &stamps) const
            {
                if (!writeGeneration(address, bytes))
                    return false;
                const auto pages = trackedPages(address, bytes);
                stamps.resize(pages->second - pages->first + 1);
                for (auto page = pages->first; page <= pages->second; ++page)
                    stamps[page - pages->first] = m_tracking->pageWrites[page].load(std::memory_order_acquire);
                return true;
            }
            void setUntrackedStores(const bool untracked) noexcept { m_tracking->untracked.store(untracked, std::memory_order_relaxed); }
            // One bit per main-RAM page holding decoded code or watched data (the overlay arena's come
            // after them). Generated code stores
            // directly only into clear pages and sends the others through write().
            [[nodiscard]] const std::atomic<std::uint64_t> *slowPages() const noexcept { return m_slowPages; }
            // For generated code that tracks stores itself (as noteStore does): a slow page whose
            // code bit is clear only needs its write counter advanced after the store.
            [[nodiscard]] const std::atomic<std::uint64_t> *codePageBits() const noexcept { return m_tracking->codePages.data(); }
            [[nodiscard]] std::atomic<std::uint32_t> *pageWriteCounters() noexcept { return m_tracking->pageWrites.data(); }
            // The same for the overlay arena, whose pages never have a code bit.
            [[nodiscard]] std::atomic<std::uint32_t> *overlayWriteCounters() noexcept { return m_tracking->pageWrites.data() + m_overlayPages; }
            // For generated code, one entry per 4 KiB page of the guest's address space: what to add to a
            // guest address to get its host address, or 0 when the access must go through Memory. An
            // entry also covers an access that runs into the next page. Loads use the first
            // kGuestPages entries and stores the next ones, which are 0 as well on and just before slow
            // pages. Built on first use, before the guest runs.
            static constexpr std::size_t kGuestPages = std::size_t{1} << (32 - kCodePageShift);
            [[nodiscard]] const std::atomic<std::uintptr_t> *directPages()
            {
                if (m_directPages)
                    return m_directPages.get();
                // Zeroed on demand: only the entries of mapped pages take memory.
                m_directPages.reset(static_cast<std::atomic<std::uintptr_t> *>(std::calloc(2 * kGuestPages, sizeof(std::uintptr_t))));
                if (!m_directPages)
                    return nullptr;
                const auto map = [this](const std::uint32_t base, const std::size_t bytes) {
                    const auto *host = std::as_const(*this).hostPtr(base, bytes);
                    // The last page is left out: an access running past the region must fault.
                    for (std::size_t page = 0; host && (page + 2) << kCodePageShift <= bytes; ++page)
                        for (const auto table: {std::size_t{0}, kGuestPages})
                            m_directPages[table + (base >> kCodePageShift) + page].store(reinterpret_cast<std::uintptr_t>(host) - base,
                                                                                         std::memory_order_relaxed);
                };
                map(m_virtAddress, m_memory.size());
                map(STACK_BASE, m_stack.size());
                map(OVERLAY_ARENA_BASE, OVERLAY_ARENA_SIZE);
                for (const auto cache: LOCKED_CACHE_BASES)
                    map(cache, LOCKED_CACHE_SIZE);
                for (std::size_t page = 0; page < m_tracking->pageWrites.size(); ++page)
                    if (isSlow(page, std::memory_order_seq_cst))
                        refuseDirectStores(page);
                return m_directPages.get();
            }
            // The cores' locked caches, LOCKED_CACHE_SIZE bytes each, back to back.
            [[nodiscard]] std::uint8_t *lockedCacheData() noexcept { return reinterpret_cast<std::uint8_t *>(m_lockedCache.data()); }
            // OVERLAY_ARENA_SIZE bytes; null when the host refused them. Stores into a page without a
            // direct entry (see directPages) must advance its counter in overlayWriteCounters().
            [[nodiscard]] std::uint8_t *overlayArenaData() noexcept { return reinterpret_cast<std::uint8_t *>(m_overlayArena.get()); }
            // With several host threads, a core may miss this flag when another one clears it: it then
            // leaves its block later, at the next codeEpoch() check, as PowerPC code expects without icbi.
            [[nodiscard]] bool codeWritten() const noexcept { return m_tracking->codeWritten.load(std::memory_order_relaxed); }
            [[nodiscard]] std::uint64_t codeEpoch() const noexcept { return m_tracking->codeEpoch.load(std::memory_order_acquire); }
            void clearCodeWritten() noexcept { m_tracking->codeWritten.store(false, std::memory_order_relaxed); }

            // Atomic towards every host thread. Stores `desired` when the guest word (or doubleword) at
            // `address` holds `expected`, which is otherwise updated with what it holds.
            template<typename T>
            [[nodiscard]] bool compareExchange(const std::uint32_t address, T &expected, const T desired)
            {
                auto *ptr = const_cast<std::uint8_t *>(std::as_const(*this).hostPtr(address, sizeof(T)));
                if (!ptr)
                    throw MemoryException(std::format("Unmapped atomic access<{}> @ 0x{:08X}", sizeof(T), address));
                if (reinterpret_cast<std::uintptr_t>(ptr) % sizeof(T)) { // not atomic on the console either
                    const T value = read<T>(address);
                    if (value == expected)
                        write<T>(address, desired);
                    return std::exchange(expected, value) == value;
                }
                T held = std::byteswap(expected);
                const bool stored =
                        __atomic_compare_exchange_n(reinterpret_cast<T *>(ptr), &held, std::byteswap(desired), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
                expected = std::byteswap(held);
                const std::size_t offset = static_cast<std::size_t>(address) - m_virtAddress;
                if (stored && address >= m_virtAddress && offset < m_memory.size()) {
                    if (isSlowPage(offset))
                        noteStore(offset, sizeof(T));
                } else if (stored && inOverlayArena(address))
                    noteOverlayStore(address, sizeof(T));
                return stored;
            }
            // Applies `change` to the guest value at `address` atomically and returns the previous one.
            template<typename T, typename Change>
            T atomicUpdate(const std::uint32_t address, Change change)
            {
                T value = read<T>(address);
                while (!compareExchange<T>(address, value, change(value)))
                    ;
                return value;
            }

            [[nodiscard]] std::uint32_t heapAllocate(const std::uint32_t size, std::uint32_t align)
            {
                align = std::max(align, MIN_HEAP_ALIGN);
                if (align & (align - 1))
                    return 0;
                const auto bytes = std::max(size, 1u);
                for (const auto [start, available]: m_heapFree) {
                    const auto address = (std::uint64_t(start) + align - 1) & ~std::uint64_t(align - 1);
                    if (address + bytes > std::uint64_t(start) + available)
                        continue;
                    m_heapFree.erase(start);
                    if (address > start)
                        m_heapFree[start] = address - start;
                    if (address + bytes < std::uint64_t(start) + available)
                        m_heapFree[address + bytes] = start + available - address - bytes;
                    m_heapAllocations[address] = bytes;
                    return address;
                }
                const auto address = (std::uint64_t(m_heapPtr) + align - 1) & ~std::uint64_t(align - 1);
                if (address + bytes > ApplicationMemoryEnd || !std::as_const(*this).hostPtr(address, bytes))
                    return 0;
                m_heapPtr = address + bytes;
                m_heapAllocations[address] = bytes;
                return address;
            }

            void heapFree(const std::uint32_t address)
            {
                const auto allocation = m_heapAllocations.find(address);
                if (allocation == m_heapAllocations.end())
                    return;
                const auto bytes = allocation->second;
                m_heapAllocations.erase(allocation);
                auto block = m_heapFree.emplace(address, bytes).first;
                if (const auto next = std::next(block); next != m_heapFree.end() && block->first + block->second == next->first) {
                    block->second += next->second;
                    m_heapFree.erase(next);
                }
                if (block != m_heapFree.begin()) {
                    const auto previous = std::prev(block);
                    if (previous->first + previous->second == block->first) {
                        previous->second += block->second;
                        m_heapFree.erase(block);
                    }
                }
            }

            [[nodiscard]] std::uint32_t heapReallocate(const std::uint32_t old, const std::uint32_t size)
            {
                if (!old)
                    return heapAllocate(size, 8);
                const auto it = m_heapAllocations.find(old);
                if (it == m_heapAllocations.end())
                    return 0;
                if (!size) {
                    heapFree(old);
                    return 0;
                }
                const auto bytes = std::min(size, it->second);
                const auto replacement = heapAllocate(size, 8);
                auto *dst = hostPtr(replacement, size);
                const auto *src = std::as_const(*this).hostPtr(old, bytes);
                if (!dst || !src)
                    return 0;
                std::memcpy(dst, src, bytes);
                heapFree(old);
                return replacement;
            }

            [[nodiscard]] std::vector<char> &getMemory() noexcept { return m_memory; }
            [[nodiscard]] const std::vector<char> &getMemory() const noexcept { return m_memory; }

            [[nodiscard]] std::size_t translate(const std::size_t &address) const { return allocate(address, 1); }

            // Loader sections must fit completely in main RAM before memcpy/memset uses this view.
            [[nodiscard]] std::size_t allocate(const std::size_t &address, const std::size_t &size) const
            {
                if (!size || address < m_virtAddress)
                    return 0;
                const auto offset = address - m_virtAddress;
                if (offset >= m_memory.size() || size > m_memory.size() - offset)
                    return 0;
                return reinterpret_cast<std::size_t>(m_memory.data() + offset);
            }

        private:
            static void adviseHugePages(void *data, const std::size_t bytes) noexcept
            {
#ifdef __linux__
                constexpr std::uintptr_t kHugePage = std::uintptr_t{1} << 21;
                const auto first = (reinterpret_cast<std::uintptr_t>(data) + kHugePage - 1) & ~(kHugePage - 1);
                const auto last = (reinterpret_cast<std::uintptr_t>(data) + bytes) & ~(kHugePage - 1);
                if (last > first)
                    madvise(reinterpret_cast<void *>(first), last - first, MADV_HUGEPAGE);
#else
                (void) data;
                (void) bytes;
#endif
            }

            static std::uint64_t pageWordMask(std::size_t first, std::size_t last, std::size_t word) noexcept
            {
                const auto low = word == first / 64 ? first % 64 : 0;
                const auto high = word == last / 64 ? last % 64 : 63;
                return (~std::uint64_t{0} << low) & (~std::uint64_t{0} >> (63 - high));
            }

            struct WriteTracking {
                    WriteTracking(std::size_t words, std::size_t pages) :
                        slowPages(words), watchedPages(words), codePages(words), pageWrites(pages)
                    {
                    }
                    std::vector<std::atomic<std::uint64_t>> slowPages; // code or watched: stores take the slow path
                    std::vector<std::atomic<std::uint64_t>> watchedPages;
                    std::vector<std::atomic<std::uint64_t>> codePages; // hold decoded guest code
                    std::vector<std::atomic<std::uint32_t>> pageWrites;
                    std::atomic<bool> untracked{false};
                    std::atomic<bool> codeWritten{false};
                    std::atomic<std::uint64_t> codeEpoch{1}; // blocks start at epoch 0, i.e. unvalidated
            };
            [[nodiscard]] bool isCode(const std::size_t page) const noexcept
            {
                return m_tracking->codePages[page / 64].load(std::memory_order_relaxed) >> (page % 64) & 1;
            }
            [[nodiscard]] bool isSlowPage(const std::size_t offset) const noexcept
            {
                const std::size_t page = offset >> kCodePageShift;
                return isSlow(page, std::memory_order_relaxed);
            }
            [[nodiscard]] bool isSlow(const std::size_t page, const std::memory_order order) const noexcept
            {
                return m_slowPages[page / 64].load(order) >> (page % 64) & 1;
            }
            [[nodiscard]] bool isWatchedPage(const std::size_t page) const noexcept
            {
                return m_tracking->watchedPages[page / 64].load(std::memory_order_relaxed) >> (page % 64) & 1;
            }
            // Stores starting on tracked page `page`, or running into it from the page before.
            void refuseDirectStores(const std::size_t page) const noexcept
            {
                if (!m_directPages)
                    return;
                const auto guestPage = page < m_overlayPages ? (m_virtAddress >> kCodePageShift) + page
                                                             : (OVERLAY_ARENA_BASE >> kCodePageShift) + (page - m_overlayPages);
                auto *entry = &m_directPages[kGuestPages + guestPage];
                entry->store(0, std::memory_order_seq_cst);
                if (page)
                    entry[-1].store(0, std::memory_order_seq_cst);
            }
            // Undoes it for a page that no longer holds code, unless it or a neighbour is slow.
            void allowDirectStores(const std::size_t page) const noexcept
            {
                const auto bias = reinterpret_cast<std::uintptr_t>(m_memory.data()) - m_virtAddress;
                for (auto first = page ? page - 1 : page; first <= page; ++first) {
                    const auto slow = [&] { return isSlow(first, std::memory_order_seq_cst) || isSlow(first + 1, std::memory_order_seq_cst); };
                    if ((first + 2) << kCodePageShift > m_memory.size() || slow())
                        continue;
                    // Another thread may start watching the page meanwhile: check again after the store.
                    auto &entry = m_directPages[kGuestPages + (m_virtAddress >> kCodePageShift) + first];
                    entry.store(bias, std::memory_order_seq_cst);
                    if (slow())
                        entry.store(0, std::memory_order_seq_cst);
                }
            }
            template<typename T>
            [[gnu::noinline]] T readOutsideRam(const std::uint32_t address) const
            {
                const auto *ptr = hostPtr(address, sizeof(T));
                if (ptr == nullptr)
                    throw MemoryException(std::format("Unmapped read<{}> @ 0x{:08X}", sizeof(T), address));
                T value;
                std::memcpy(&value, ptr, sizeof(T));
                return std::byteswap(value);
            }
            template<typename T>
            [[gnu::noinline]] void writeSlow(const std::uint32_t address, const T value)
            {
                const auto swapped = std::byteswap(value);
                const std::size_t offset = static_cast<std::size_t>(address) - m_virtAddress;
                if (address >= m_virtAddress && offset < m_memory.size() && sizeof(T) <= m_memory.size() - offset) {
                    // A page holding decoded code or a watched page: store, then track it.
                    std::memcpy(m_memory.data() + offset, &swapped, sizeof(T));
                    noteStore(offset, sizeof(T));
                    return;
                }
                auto *ptr = hostPtr(address, sizeof(T));
                if (ptr == nullptr)
                    throw MemoryException(std::format("Unmapped write<{}> @ 0x{:08X}", sizeof(T), address));
                std::memcpy(ptr, &swapped, sizeof(T));
                if (inOverlayArena(address))
                    noteOverlayStore(address, sizeof(T));
            }
            [[nodiscard]] static bool inOverlayArena(const std::uint32_t address) noexcept
            {
                return address >= OVERLAY_ARENA_BASE && address - OVERLAY_ARENA_BASE < OVERLAY_ARENA_SIZE;
            }
            // A store that fits in the overlay arena. Its pages never hold tracked code.
            void noteOverlayStore(const std::uint32_t address, const std::size_t bytes) noexcept
            {
                const std::size_t offset = address - OVERLAY_ARENA_BASE;
                for (std::size_t page = offset >> kCodePageShift, last = (offset + bytes - 1) >> kCodePageShift; page <= last; ++page)
                    if (isWatchedPage(m_overlayPages + page))
                        m_tracking->pageWrites[m_overlayPages + page].fetch_add(1, std::memory_order_acq_rel);
            }
            void noteStore(const std::size_t offset, const std::size_t bytes) noexcept
            {
                for (std::size_t page = offset >> kCodePageShift, last = (offset + bytes - 1) >> kCodePageShift; page <= last; ++page) {
                    if (isCode(page)) {
                        m_tracking->codeWritten.store(true, std::memory_order_relaxed);
                        m_tracking->codeEpoch.fetch_add(1, std::memory_order_acq_rel);
                    }
                    if (isWatchedPage(page))
                        m_tracking->pageWrites[page].fetch_add(1, std::memory_order_acq_rel);
                }
            }
            // First and last tracked page of a range that fits in main RAM or in the overlay arena.
            [[nodiscard]] std::optional<std::pair<std::size_t, std::size_t>> trackedPages(const std::uint32_t address,
                                                                                          const std::size_t bytes) const noexcept
            {
                if (!bytes)
                    return std::nullopt;
                const std::size_t offset = static_cast<std::size_t>(address) - m_virtAddress;
                if (address >= m_virtAddress && offset < m_memory.size() && bytes <= m_memory.size() - offset)
                    return std::pair{offset >> kCodePageShift, (offset + bytes - 1) >> kCodePageShift};
                const std::size_t overlay = static_cast<std::size_t>(address) - OVERLAY_ARENA_BASE;
                if (m_overlayArena && inOverlayArena(address) && bytes <= OVERLAY_ARENA_SIZE - overlay)
                    return std::pair{m_overlayPages + (overlay >> kCodePageShift), m_overlayPages + ((overlay + bytes - 1) >> kCodePageShift)};
                return std::nullopt;
            }

            std::vector<char> m_memory;
            std::vector<char> m_stack;
            std::vector<char> m_dimport;
            std::vector<char> m_lockedCache;
            struct FreeDeleter {
                    void operator()(void *ptr) const noexcept { std::free(ptr); }
            };
            std::unique_ptr<char, FreeDeleter> m_overlayArena;
            std::size_t m_overlayPages{}; // tracked page of the overlay arena's first one
            std::unique_ptr<WriteTracking> m_tracking;
            std::atomic<std::uint64_t> *m_slowPages{};
            std::unique_ptr<std::atomic<std::uintptr_t>[], FreeDeleter> m_directPages;
            std::size_t m_heapPtr = HEAP_BASE;
            std::unordered_map<std::uint32_t, std::uint32_t> m_heapAllocations;
            std::map<std::uint32_t, std::uint32_t> m_heapFree;
            std::size_t m_virtAddress;
            std::size_t m_memSize;
    };
} // namespace Core
