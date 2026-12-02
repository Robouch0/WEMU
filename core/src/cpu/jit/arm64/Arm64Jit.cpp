/*
** EPITECH PROJECT, 2026
** core
** File description:
** Arm64Jit -- PowerPC to AArch64 block recompiler (macOS on Apple Silicon)
*/

#include "Arm64Jit.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <string>
#include <sys/sysctl.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "cpu/interpreter/Interpreter.hpp"
#include "cpu/jit/Callouts.hpp"
#include "cpu/jit/arm64/Arm64CodeBuffer.hpp"
#include "cpu/jit/arm64/Arm64Emitter.hpp"
#include "cpu/types/Instruction.hpp"
#include "utils/Logger.hpp"

namespace Core::Jit {
    using namespace Arm64;

    namespace {
        // At most 128 MiB: every block reaches the stubs and every other block with one B.
        constexpr std::size_t kCodeBytes = std::size_t{112} << 20;
        // Upper bound of one block's code (at most 64 instructions); a compile needs this much room.
        constexpr std::size_t kBlockReserve = std::size_t{64} * 1024;
        constexpr std::size_t kStubReserve = 4096;
        constexpr std::size_t kBlockSlots = std::size_t{1} << 18;
        constexpr std::size_t kInstructionCount = std::size(INSTRUCTIONARRAY);

        constexpr std::size_t slotOf(const std::uint32_t pc) { return (pc >> 2) & kTableMask; }

        // WEMU_JIT_CALLOUT=integer,load,...: families kept on call-outs, to bisect a recompiler bug.
        std::uint32_t nativeFamilies()
        {
            const char *env = std::getenv("WEMU_JIT_CALLOUT");
            if (!env)
                return ~0u;
            const std::string list = env;
            if (list == "all")
                return 0;
            std::uint32_t mask = ~0u;
            const std::pair<const char *, Family> names[] = {{"integer", FamilyInteger}, {"compare", FamilyCompare}, {"load", FamilyLoad},
                                                             {"store", FamilyStore},     {"branch", FamilyBranch},   {"system", FamilySystem},
                                                             {"float", FamilyFloat},     {"paired", FamilyPaired}};
            for (const auto &[name, family]: names)
                if (list.find(name) != std::string::npos)
                    mask &= ~family;
            return mask;
        }

        bool hasLse()
        {
            int value = 0;
            std::size_t size = sizeof(value);
            return sysctlbyname("hw.optional.arm.FEAT_LSE", &value, &size, nullptr, 0) == 0 && value != 0;
        }

        // The word of `B target` placed at `at`.
        std::uint32_t branchWord(const std::uint8_t *at, const void *target) { return A64::Assembler::encodeB(at, target); }
    } // namespace

    struct Arm64Jit::Impl {
            struct Site {
                    std::uint8_t *jump;
                    const std::uint8_t *fallback;
            };
            struct Block {
                    std::vector<std::uint32_t> memoryWords; // guest byte order, compared with RAM
                    std::vector<InstructionID> ids;
                    const std::uint8_t *code{};
                    BlockSlot *slot{};
                    bool stores{};
                    bool live{true}; // words checked since the last code write: reachable
                    std::uint32_t callouts{};
                    std::vector<Site> incoming; // jumps linked to this block
            };

            Impl(Interpreter &interpreter, const bool profiling) :
                cpu(interpreter), buffer(kCodeBytes, reinterpret_cast<const void *>(&takePendingException)), profile(profiling)
            {
                // WEMU_JIT_PERF_MAP=1: name compiled blocks (/tmp/perf-<pid>.map).
                if (const char *env = std::getenv("WEMU_JIT_PERF_MAP"); env && env[0] == '1')
                    perfMap = std::fopen(std::format("/tmp/perf-{}.map", getpid()).c_str(), "w");
            }

            ~Impl()
            {
                if (perfMap)
                    std::fclose(perfMap);
            }

            void name(const void *code, const std::size_t size, const std::string &label) const
            {
                if (!perfMap)
                    return;
                std::fprintf(perfMap, "%zx %zx %s\n", reinterpret_cast<std::size_t>(code), size, label.c_str());
                std::fflush(perfMap);
            }

            Interpreter &cpu;
            CodeBuffer buffer;
            bool profile;
            std::FILE *perfMap{};
            Context context{};
            Stubs stubs{};
            std::unique_ptr<TableEntry[]> table{new TableEntry[std::size_t{kTableMask} + 1]};
            std::unique_ptr<BlockSlot[]> slots{new BlockSlot[kBlockSlots]};
            std::size_t slotCount{};
            std::uint8_t *codeStart{};
            std::uint8_t *cursor{};
            GuestLayout layout{};
            std::uint64_t seenEpoch{~std::uint64_t{0}};
            std::size_t seenHooks{~std::size_t{0}};
            std::unordered_map<std::uint32_t, Block> blocks;
            std::unordered_map<std::uint32_t, std::vector<Site>> unlinked; // target pc -> jumps waiting for it
            Stats stats{}, reported{};

            [[nodiscard]] std::int32_t offset(const void *field) const
            {
                return static_cast<std::int32_t>(reinterpret_cast<std::intptr_t>(field) - reinterpret_cast<std::intptr_t>(context.gprBase));
            }

            bool init()
            {
                if (!buffer.valid())
                    return false;
                context.gprBase = reinterpret_cast<std::uint8_t *>(&cpu.m_gpr[0]);
                const auto &ram = cpu.m_memory.getMemory();
                const auto ramBias = reinterpret_cast<std::uintptr_t>(ram.data()) - Memory::ApplicationCode;
                context.ramBias = reinterpret_cast<std::uint8_t *>(ramBias); // NOLINT(performance-no-int-to-ptr)
                context.stackHost = cpu.m_memory.hostPtr(Memory::STACK_BASE, Memory::STACK_SIZE);
                context.slowPages = cpu.m_memory.slowPages();
                context.lockedCache = cpu.m_memory.lockedCacheData();
                context.codePages = cpu.m_memory.codePageBits();
                context.pageWrites = cpu.m_memory.pageWriteCounters();
                layout.cpu = offset(&cpu);
                layout.pc = offset(&cpu.m_pc);
                layout.nextPc = offset(&cpu.m_nextPc);
                layout.cr = offset(&cpu.m_cr);
                layout.xer = offset(&cpu.m_xer);
                layout.lr = offset(&cpu.m_lr);
                layout.ctr = offset(&cpu.m_ctr);
                layout.fpr = offset(&cpu.m_fpr[0]);
                layout.ps1 = offset(&cpu.m_ps1[0]);
                layout.gqr = offset(&cpu.m_gqr[0]);
                layout.fpscr = offset(&cpu.m_fpscr);
                layout.ramBytes = static_cast<std::uint32_t>(ram.size());
                layout.table = table.get();
                layout.memory = &cpu.m_memory;
                layout.profile = profile;
                layout.nativeMask = nativeFamilies();
                if (layout.ramBytes < 4096)
                    return false;
                CodeBuffer::writable();
                bool ok = true;
                try {
                    Emitter e(buffer.code(), kStubReserve, layout, stubs);
                    e.emitStubs(stubs, table.get());
                    codeStart = cursor = buffer.code() + ((e.size() + 63) & ~std::size_t{63});
                    name(buffer.code(), e.size(), "wemu_jit_stubs");
                } catch (const A64::Error &error) {
                    Utils::Log::error("[ARM64JIT] cannot emit stubs: {}", error.what());
                    ok = false;
                }
                CodeBuffer::executable(buffer.code(), kStubReserve);
                if (!ok)
                    return false;
                resetTable();
                return true;
            }

            void resetTable()
            {
                for (std::size_t i = 0; i <= kTableMask; ++i)
                    table[i] = {kEmptyPc, 0, stubs.miss};
            }

            void install(const std::uint32_t pc, const void *code) { table[slotOf(pc)] = {pc, 0, code}; }

            // Points B instructions elsewhere.
            void patch(std::vector<std::pair<std::uint8_t *, const void *>> &jumps)
            {
                if (jumps.empty())
                    return;
                std::ranges::sort(jumps);
                CodeBuffer::writable();
                for (const auto &[jump, to]: jumps) {
                    const std::uint32_t word = branchWord(jump, to);
                    std::memcpy(jump, &word, sizeof(word));
                }
                flushPatched(jumps);
                stats.links += jumps.size();
            }

            // Back to executable, flushing the instruction cache over the patched words (one range
            // when there are many).
            static void flushPatched(const std::vector<std::pair<std::uint8_t *, const void *>> &jumps)
            {
                if (jumps.size() > 64) {
                    const std::uint8_t *first = jumps.front().first;
                    CodeBuffer::executable(first, static_cast<std::size_t>(jumps.back().first - first) + 4);
                    return;
                }
                CodeBuffer::executable(jumps.front().first, 4);
                for (std::size_t j = 1; j < jumps.size(); ++j)
                    CodeBuffer::executable(jumps[j].first, 4);
            }

            void unlink(const std::uint32_t pc, Block &block, std::vector<std::pair<std::uint8_t *, const void *>> &jumps)
            {
                auto &waiting = unlinked[pc];
                for (const Site &site: block.incoming) {
                    jumps.emplace_back(site.jump, site.fallback);
                    waiting.push_back(site);
                }
                block.incoming.clear();
            }

            void relink(const std::uint32_t pc, Block &block, std::vector<std::pair<std::uint8_t *, const void *>> &jumps)
            {
                const auto waiting = unlinked.find(pc);
                if (waiting == unlinked.end())
                    return;
                for (const Site &site: waiting->second) {
                    block.incoming.push_back(site);
                    jumps.emplace_back(site.jump, block.code);
                }
                unlinked.erase(waiting);
            }

            void flush()
            {
                blocks.clear();
                unlinked.clear();
                slotCount = 0;
                cursor = codeStart;
                resetTable();
                ++stats.flushes;
            }
    };

    Arm64Jit::Arm64Jit(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}

    Arm64Jit::~Arm64Jit() = default;

    std::unique_ptr<Arm64Jit> Arm64Jit::create(Interpreter &cpu, const bool profile)
    {
        if (!hasLse())
            return nullptr;
        auto impl = std::make_unique<Impl>(cpu, profile);
        if (!impl->init())
            return nullptr;
        return std::unique_ptr<Arm64Jit>(new Arm64Jit(std::move(impl)));
    }

    void Arm64Jit::setSpinThreshold(const std::uint64_t instructions)
    {
        // Compiled into every block: a new threshold needs new code.
        if (m_impl->layout.spinThreshold != instructions) {
            m_impl->layout.spinThreshold = instructions;
            m_impl->flush();
        }
    }

    void Arm64Jit::sync(const std::uint64_t codeEpoch, const std::size_t hookCount)
    {
        Impl &d = *m_impl;
        // A hook added inside a compiled block must split it, as it splits decoded blocks.
        if (hookCount != d.seenHooks) {
            if (d.seenHooks != ~std::size_t{0})
                d.flush();
            d.seenHooks = hookCount;
        }
        if (codeEpoch != d.seenEpoch) {
            // Code was written: no block may run before prepare() compares its words again.
            d.seenEpoch = codeEpoch;
            ++d.stats.generations;
            std::vector<std::pair<std::uint8_t *, const void *>> jumps;
            for (auto &[pc, block]: d.blocks) {
                if (block.live) {
                    block.live = false;
                    d.unlink(pc, block, jumps);
                }
            }
            d.patch(jumps);
            d.resetTable();
        }
    }

    bool Arm64Jit::prepare(const std::uint32_t pc)
    {
        Impl &d = *m_impl;
        if (d.table[slotOf(pc)].pc == pc)
            return true;
        const auto it = d.blocks.find(pc);
        if (it == d.blocks.end())
            return false;
        Impl::Block &block = it->second;
        if (!block.live) {
            // Compiled before the last code write: keep it only if its words are unchanged.
            const auto &ram = d.cpu.m_memory.getMemory();
            const std::size_t bytes = block.memoryWords.size() * sizeof(std::uint32_t);
            if (std::size_t{pc} + bytes > ram.size() || std::memcmp(ram.data() + pc, block.memoryWords.data(), bytes) != 0) {
                d.blocks.erase(it);
                ++d.stats.recompiled;
                return false;
            }
            block.live = true;
            ++d.stats.revalidated;
            std::vector<std::pair<std::uint8_t *, const void *>> jumps;
            d.relink(pc, block, jumps);
            d.patch(jumps);
        }
        d.install(pc, block.code);
        return true;
    }

    void Arm64Jit::installHook(const std::uint32_t pc) { m_impl->install(pc, m_impl->stubs.hook); }

    bool Arm64Jit::compile(const std::uint32_t pc, const std::span<const GuestInstruction> instrs, const bool stores)
    {
        Impl &d = *m_impl;
        if (instrs.empty() || (pc & 3))
            return false;
        const auto started = std::chrono::steady_clock::now();
        if (d.slotCount == kBlockSlots || static_cast<std::size_t>(d.buffer.code() + d.buffer.bytes() - d.cursor) < kBlockReserve)
            d.flush();
        BlockSlot *slot = &d.slots[d.slotCount];
        *slot = {0};
        std::size_t size = 0, coldOffset = 0;
        std::uint32_t calloutCount = 0;
        std::vector<Link> links;
        std::vector<std::size_t> offsets;
        CodeBuffer::writable();
        try {
            Emitter e(d.cursor, kBlockReserve, d.layout, d.stubs);
            e.emitBlock(pc, instrs, stores, slot);
            size = e.size();
            links = e.links();
            calloutCount = e.callouts();
            if (d.perfMap) {
                offsets = e.instructionOffsets();
                coldOffset = e.coldOffset();
            }
            d.stats.instructions += instrs.size();
            d.stats.callouts += e.callouts();
        } catch (const A64::Error &error) {
            Utils::Log::error("[ARM64JIT] cannot compile block at 0x{:08X}: {}", pc + Memory::ApplicationCode, error.what());
            size = 0;
        }
        CodeBuffer::executable(d.cursor, size ? size : 4);
        if (!size)
            return false;
        Impl::Block block{{}, {}, d.cursor, slot, stores};
        block.callouts = calloutCount;
        block.memoryWords.reserve(instrs.size());
        block.ids.reserve(instrs.size());
        for (const auto &instr: instrs) {
            block.memoryWords.push_back(std::byteswap(instr.raw));
            block.ids.push_back(instr.id);
        }
        if (d.perfMap && !offsets.empty()) {
            const auto guestPc = pc + Memory::ApplicationCode;
            for (std::size_t i = 0; i < offsets.size(); ++i) {
                const auto end = i + 1 < offsets.size() ? offsets[i + 1] : coldOffset;
                if (end > offsets[i])
                    d.name(block.code + offsets[i], end - offsets[i],
                           std::format("ppc_{:08x}+{:08x}_{}", guestPc, guestPc + i * kInstructionBytes, instructionIDToString(instrs[i].id)));
            }
            d.name(block.code + coldOffset, size - coldOffset, std::format("ppc_{:08x}_cold", guestPc));
        } else {
            d.name(block.code, size, std::format("ppc_{:08x}", pc + Memory::ApplicationCode));
        }
        d.install(pc, block.code);
        Impl::Block &stored = d.blocks.insert_or_assign(pc, std::move(block)).first->second;
        // Link this block's exits to compiled targets (itself included), and the jumps that
        // waited for it to this block.
        std::vector<std::pair<std::uint8_t *, const void *>> jumps;
        for (const Link &link: links) {
            const Impl::Site site{link.jump, link.fallback};
            if (const auto target = d.blocks.find(link.target); target != d.blocks.end() && target->second.live) {
                target->second.incoming.push_back(site);
                jumps.emplace_back(site.jump, target->second.code);
            } else {
                d.unlinked[link.target].push_back(site);
            }
        }
        d.relink(pc, stored, jumps);
        d.patch(jumps);
        ++d.slotCount;
        d.cursor += (size + 15) & ~std::size_t{15};
        d.stats.codeBytes += size;
        ++d.stats.compiled;
        d.stats.compileNanoseconds +=
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started).count());
        return true;
    }

    Arm64Jit::Exit Arm64Jit::run(std::uint64_t &retired, const std::uint64_t retireLimit, std::uint64_t &lastStoreRetired)
    {
        Impl &d = *m_impl;
        Context &c = d.context;
        c.retired = retired;
        c.retireLimit = retireLimit;
        const std::uint64_t threshold = d.layout.spinThreshold;
        const bool spins = threshold != ~std::uint64_t{0};
        c.spinDeadline = spins ? lastStoreRetired + threshold : ~std::uint64_t{0};
        c.reason = ExitReason::Continue;
        d.stubs.enter(&c, d.cpu.m_pc);
        retired = c.retired;
        if (spins)
            lastStoreRetired = c.spinDeadline - threshold;
        ++d.stats.entries;
        ++d.stats.exits[static_cast<std::size_t>(c.reason) & 7];
        if (c.reason == ExitReason::Rethrow)
            std::rethrow_exception(takePendingException());
        return {c.reason, c.exitPc, c.blockPc, c.index, c.blockStores != 0};
    }

    void Arm64Jit::flush() { m_impl->flush(); }

    const Arm64Jit::Stats &Arm64Jit::stats() const noexcept { return m_impl->stats; }

    void Arm64Jit::report()
    {
        Impl &d = *m_impl;
        std::vector<std::uint64_t> mix(kInstructionCount, 0);
        std::uint64_t executed = 0, blockRuns = 0, hot = 0, calledOut = 0;
        for (auto &[pc, block]: d.blocks) {
            const std::uint64_t runs = std::exchange(block.slot->executions, 0);
            if (!runs)
                continue;
            ++hot;
            blockRuns += runs;
            executed += runs * block.ids.size();
            calledOut += runs * block.callouts;
            for (const auto id: block.ids)
                mix[id] += runs;
        }
        const Stats &s = d.stats;
        const Stats &r = d.reported;
        Utils::Log::error(
                "[ARM64JIT] instructions={} block_runs={} hot_blocks={} blocks={} compiled={} compile_ms={:.1f} code_mb={:.1f} flushes={} links={} "
                "static_callouts={:.1f}% callouts={:.2f}% generations={} revalidated={} recompiled={} entries={} exits: budget={} miss={} done={} "
                "fatal={} suffix={}",
                executed, blockRuns, hot, d.blocks.size(), s.compiled - r.compiled,
                static_cast<double>(s.compileNanoseconds - r.compileNanoseconds) / 1e6, static_cast<double>(s.codeBytes) / (1 << 20),
                s.flushes - r.flushes, s.links - r.links,
                100.0 * static_cast<double>(s.callouts) / static_cast<double>(s.instructions ? s.instructions : 1),
                100.0 * static_cast<double>(calledOut) / static_cast<double>(executed ? executed : 1), s.generations - r.generations,
                s.revalidated - r.revalidated, s.recompiled - r.recompiled, s.entries - r.entries, s.exits[1] - r.exits[1], s.exits[2] - r.exits[2],
                s.exits[3] - r.exits[3], s.exits[4] - r.exits[4], s.exits[6] - r.exits[6]);
        d.reported = s;
        if (!executed)
            return;
        std::vector<std::size_t> order(kInstructionCount);
        for (std::size_t i = 0; i < order.size(); ++i)
            order[i] = i;
        std::ranges::sort(order, [&](std::size_t a, std::size_t b) { return mix[a] > mix[b]; });
        for (std::size_t i = 0; i < order.size() && i < 40 && mix[order[i]]; ++i)
            Utils::Log::error("[ARM64JIT_MIX] {} count={} share={:.2f}%", instructionIDToString(static_cast<InstructionID>(order[i])), mix[order[i]],
                              100.0 * static_cast<double>(mix[order[i]]) / static_cast<double>(executed));
    }
} // namespace Core::Jit
