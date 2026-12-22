/*
** EPITECH PROJECT, 2026
** core
** File description:
** Arm64Emitter -- AArch64 code generation for one PowerPC block (internal to the recompiler)
*/

#include "Arm64Emitter.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

#include "cpu/jit/Callouts.hpp"
#include "cpu/memory/Memory.hpp"
#include "cpu/types/InstructionTraits.hpp"

#define CTX(field) offsetof(Context, field)

namespace Core::Jit::Arm64 {
    using namespace A64;

    namespace {
        constexpr std::uint32_t code(const ExitReason reason) { return static_cast<std::uint32_t>(reason); }

        static_assert(Memory::STACK_SIZE % 4096 == 0 && (Memory::STACK_SIZE >> 12) < 4096, "the stack bound is a shifted imm12");

        // Indices in Stubs::load and Stubs::store.
        constexpr std::size_t loadStub(const unsigned bytes, const bool signExtend)
        {
            return bytes == 2 && signExtend ? 4 : static_cast<std::size_t>(std::countr_zero(bytes));
        }
        constexpr std::size_t storeStub(const unsigned bytes) { return static_cast<std::size_t>(std::countr_zero(bytes)); }

        struct LoadResult {
                std::uint64_t value;
                std::uint64_t fault;
        };

        // Accesses that miss main RAM and the stack: other regions through Memory, or a fault.
        LoadResult loadSlow(const Memory *memory, const std::uint32_t ea, const std::uint32_t bytes) noexcept
        {
            const std::uint8_t *host = memory->hostPtr(ea, bytes);
            if (!host)
                return {0, 1};
            std::uint64_t value = 0;
            switch (bytes) {
                case 1:
                    value = *host;
                    break;
                case 2: {
                    std::uint16_t v;
                    std::memcpy(&v, host, 2);
                    value = std::byteswap(v);
                    break;
                }
                case 4: {
                    std::uint32_t v;
                    std::memcpy(&v, host, 4);
                    value = std::byteswap(v);
                    break;
                }
                default: {
                    std::uint64_t v;
                    std::memcpy(&v, host, 8);
                    value = std::byteswap(v);
                    break;
                }
            }
            return {value, 0};
        }

        // Stores that need Memory's tracking or another region. Returns 0, 1 when decoded code was
        // written (leave after this instruction) or 2 when unmapped (leave before it).
        std::uint32_t storeSlow(Memory *memory, const std::uint32_t ea, const std::uint64_t value, const std::uint32_t bytes) noexcept
        {
            if (!std::as_const(*memory).hostPtr(ea, bytes))
                return 2;
            try {
                switch (bytes) {
                    case 1:
                        memory->write<std::uint8_t>(ea, static_cast<std::uint8_t>(value));
                        break;
                    case 2:
                        memory->write<std::uint16_t>(ea, static_cast<std::uint16_t>(value));
                        break;
                    case 4:
                        memory->write<std::uint32_t>(ea, static_cast<std::uint32_t>(value));
                        break;
                    default:
                        memory->write<std::uint64_t>(ea, value);
                        break;
                }
            } catch (...) { // only unmapped stores throw, and hostPtr rejected those above
                return 2;
            }
            if (!memory->codeWritten())
                return 0;
            memory->clearCodeWritten();
            return 1;
        }
    } // namespace

    Emitter::Emitter(std::uint8_t *at, const std::size_t capacity, const GuestLayout &layout, const Stubs &stubs) :
        Assembler(at, capacity), m_layout(layout), m_stubs(stubs)
    {
    }

    // --- Small helpers ----------------------------------------------------------------------------

    void Emitter::loadField(const A64::Reg w, const std::int32_t offset)
    {
        if (offset >= 0 && ldrOffset(2, w, Reg::State, offset))
            return;
        if (offset >= -256 && offset < 256) {
            ldur(2, w, Reg::State, offset);
            return;
        }
        addSigned64(Reg::Tmp, Reg::State, offset);
        ldrOffset(2, w, Reg::Tmp, 0);
    }

    void Emitter::storeField(const A64::Reg w, const std::int32_t offset)
    {
        if (offset >= 0 && strOffset(2, w, Reg::State, offset))
            return;
        if (offset >= -256 && offset < 256) {
            stur(2, w, Reg::State, offset);
            return;
        }
        addSigned64(Reg::Tmp, Reg::State, offset);
        strOffset(2, w, Reg::Tmp, 0);
    }

    void Emitter::loadGpr(const A64::Reg w, const unsigned r)
    {
        const auto cached = std::ranges::find(m_cache.gprs, r);
        if (m_outOfLine || cached == m_cache.gprs.end())
            loadGprMemory(w, r);
        else
            mov(false, w, useGpr(r));
    }

    void Emitter::storeGpr(const A64::Reg w, const unsigned r)
    {
        storeGprMemory(w, r);
        if (!m_outOfLine)
            mov(false, defGpr(r), w);
    }

    A64::Reg Emitter::useGpr(const unsigned r)
    {
        const bool cached = std::ranges::find(m_cache.gprs, r) != m_cache.gprs.end();
        const A64::Reg host = defGpr(r);
        if (!cached)
            loadGprMemory(host, r);
        return host;
    }

    A64::Reg Emitter::defGpr(const unsigned r)
    {
        auto slot = static_cast<std::size_t>(std::ranges::find(m_cache.gprs, r) - m_cache.gprs.begin());
        if (slot == m_cache.gprs.size())
            slot = static_cast<std::size_t>(std::ranges::min_element(m_cache.used) - m_cache.used.begin());
        m_cache.gprs[slot] = static_cast<std::uint8_t>(r);
        m_cache.used[slot] = ++m_cacheClock;
        return GuestCache::hosts[slot];
    }

    void Emitter::commitGpr(const unsigned r) { storeGprMemory(defGpr(r), r); }

    void Emitter::forgetGpr(const unsigned r)
    {
        const auto slot = static_cast<std::size_t>(std::ranges::find(m_cache.gprs, r) - m_cache.gprs.begin());
        if (slot == m_cache.gprs.size())
            return;
        m_cache.gprs[slot] = GuestCache::none;
        m_cache.used[slot] = 0;
    }

    void Emitter::loadCr()
    {
        if (!m_cache.cr)
            loadField(Reg::Cr, m_layout.cr);
        m_cache.cr = true;
    }

    void Emitter::storeCr()
    {
        storeField(Reg::Cr, m_layout.cr);
        m_cache.cr = true;
    }

    void Emitter::rejoin(Label &label)
    {
        bind(label);
        m_rejoins.emplace_back(&label, m_cache);
    }

    void Emitter::reload(const Label &label)
    {
        const GuestCache &cache = std::ranges::find(m_rejoins, &label, &decltype(m_rejoins)::value_type::first)->second;
        for (std::size_t slot = 0; slot < cache.gprs.size(); ++slot)
            if (cache.gprs[slot] != GuestCache::none)
                loadGprMemory(GuestCache::hosts[slot], cache.gprs[slot]);
        if (cache.cr)
            loadField(Reg::Cr, m_layout.cr);
    }

    void Emitter::storeContext(const std::size_t offset, const std::uint32_t value)
    {
        if (value == 0) {
            storeContext(ZR, offset);
            return;
        }
        mov32(Reg::Tmp, value);
        storeContext(Reg::Tmp, offset);
    }

    void Emitter::addConst(const A64::Reg rd, const A64::Reg rn, const std::uint32_t value)
    {
        const std::uint32_t negated = 0u - value;
        if (value < 4096) {
            addImm12(false, rd, rn, value);
        } else if (negated < 4096) {
            subImm12(false, rd, rn, negated);
        } else if ((value & 0xFFF) == 0 && value < (1u << 24)) {
            addImm12(false, rd, rn, value >> 12, true);
        } else if ((negated & 0xFFF) == 0 && negated < (1u << 24)) {
            subImm12(false, rd, rn, negated >> 12, true);
        } else {
            mov32(Reg::Tmp, value);
            add(false, rd, rn, Reg::Tmp);
        }
    }

    void Emitter::addSigned64(const A64::Reg xd, const A64::Reg xn, const std::int64_t value)
    {
        if (value >= 0 && value < 4096) {
            addImm12(true, xd, xn, static_cast<std::uint32_t>(value));
        } else if (value < 0 && value > -4096) {
            subImm12(true, xd, xn, static_cast<std::uint32_t>(-value));
        } else if (value >= 0) {
            mov64(Reg::Tmp, static_cast<std::uint64_t>(value));
            add(true, xd, xn, Reg::Tmp);
        } else {
            mov64(Reg::Tmp, static_cast<std::uint64_t>(-value));
            sub(true, xd, xn, Reg::Tmp);
        }
    }

    void Emitter::logicConst(const char op, const A64::Reg rd, const A64::Reg rn, const std::uint32_t value)
    {
        if (op == '&' && value == 0) {
            mov(false, rd, ZR);
            return;
        }
        if (op == '&' && value == ~0u) {
            if (rd != rn)
                mov(false, rd, rn);
            return;
        }
        if (op != '&' && value == 0) {
            if (rd != rn)
                mov(false, rd, rn);
            return;
        }
        if (op == '|' && value == ~0u) {
            movn(false, rd, 0);
            return;
        }
        if (op == '^' && value == ~0u) {
            mvn(false, rd, rn);
            return;
        }
        const bool encoded = op == '&' ? andImm(false, rd, rn, value) : op == '|' ? orrImm(false, rd, rn, value) : eorImm(false, rd, rn, value);
        if (encoded)
            return;
        mov32(Reg::Tmp, value);
        if (op == '&')
            andr(false, rd, rn, Reg::Tmp);
        else if (op == '|')
            orr(false, rd, rn, Reg::Tmp);
        else
            eor(false, rd, rn, Reg::Tmp);
    }

    void Emitter::cmpConst(const A64::Reg rn, const std::uint32_t value)
    {
        if (value < 4096) {
            cmpImm12(false, rn, value);
        } else if (0u - value < 4096) {
            cmnImm12(false, rn, 0u - value);
        } else {
            mov32(Reg::Tmp, value);
            cmp(false, rn, Reg::Tmp);
        }
    }

    void Emitter::callHost(const void *fn)
    {
        const auto delta = reinterpret_cast<std::intptr_t>(fn) - reinterpret_cast<std::intptr_t>(current());
        if (!(delta & 3) && delta >= -(std::intptr_t{1} << 27) && delta < (std::intptr_t{1} << 27)) {
            emit(0x94000000 | (static_cast<std::uint32_t>(delta >> 2) & 0x03FFFFFF)); // bl
        } else {
            mov64(Reg::Tmp, reinterpret_cast<std::uint64_t>(fn));
            blr(Reg::Tmp);
        }
    }

    void Emitter::branchFar(const Cond c, const void *target)
    {
        // B.cond reaches +-1 MiB only: go through an out-of-line B.
        Label &far = newLabel();
        b(c, far);
        cold([this, &far, target] {
            bind(far);
            b(target);
        });
    }

    // --- Stubs ------------------------------------------------------------------------------------

    void Emitter::emitStubs(Stubs &stubs, const TableEntry *table)
    {
        Label lookup, miss, exit;
        // void enter(Context *context, std::uint32_t pc): AAPCS64 entry from the interpreter.
        stubs.enter = reinterpret_cast<void (*)(Context *, std::uint32_t)>(current());
        stpPre(FP, A64::LR, SP, -96);
        movFromSp(FP);
        stp(19, 20, SP, 16);
        stp(21, 22, SP, 32);
        stp(23, 24, SP, 48);
        stp(25, 26, SP, 64);
        stp(27, 28, SP, 80);
        mov(true, Reg::Ctx, 0);
        ldrOffset(3, Reg::State, Reg::Ctx, CTX(gprBase));
        mov32(Reg::App, Memory::ApplicationCode);
        ldrOffset(3, Reg::Ram, Reg::Ctx, CTX(ramBias));
        add(true, Reg::Ram, Reg::Ram, Reg::App); // host address of main RAM's first byte
        ldrOffset(3, Reg::Retired, Reg::Ctx, CTX(retired));
        ldrOffset(3, Reg::SlowPages, Reg::Ctx, CTX(slowPages));
        mov64(Reg::Table, reinterpret_cast<std::uint64_t>(table));
        ldrOffset(3, Reg::Stack, Reg::Ctx, CTX(stackHost));
        mov32(Reg::RamLimit, m_layout.ramBytes - 8);
        mov(false, 0, 1);

        // lookup: w0 = next pc. Jumps to its compiled block, or leaves with LookupMiss.
        bind(lookup);
        stubs.lookup = current();
        andImm(false, 1, 0, kTableMask << 2);
        add(true, 2, Reg::Table, 1, Shift::LSL, 2);
        ldp(3, 4, 2, 0);
        cmp(false, 3, 0);
        b(NE, miss);
        br(4);
        bind(miss);
        stubs.miss = current();
        storeContext(0, CTX(exitPc));
        storeContext(CTX(reason), code(ExitReason::LookupMiss));

        // exit: back to the interpreter; the reason fields are already stored.
        bind(exit);
        stubs.exit = current();
        strOffset(3, Reg::Retired, Reg::Ctx, CTX(retired));
        ldp(19, 20, SP, 16);
        ldp(21, 22, SP, 32);
        ldp(23, 24, SP, 48);
        ldp(25, 26, SP, 64);
        ldp(27, 28, SP, 80);
        ldpPost(FP, A64::LR, SP, 96);
        ret();

        // calloutExit: w0 = the call-out's ExitReason; blockPc and blockStores are stored.
        stubs.calloutExit = current();
        storeContext(0, CTX(reason));
        cmpImm12(false, 0, code(ExitReason::Done));
        b(NE, exit);
        loadField(1, m_layout.nextPc);
        storeContext(1, CTX(exitPc));
        b(exit);

        // spinExit: w0 = next pc of a block without stores that reached the spin threshold.
        stubs.spinExit = current();
        storeContext(0, CTX(exitPc));
        storeContext(CTX(reason), code(ExitReason::Done));
        storeContext(ZR, CTX(blockStores));
        b(exit);

        // budgetExit: w0 = pc of a block a due service tick stops.
        stubs.budgetExit = current();
        storeContext(0, CTX(exitPc));
        storeContext(CTX(reason), code(ExitReason::Budget));
        b(exit);

        // exitBefore, exitAfter: the instructions from the one that left (or after it) did not retire.
        const auto leaveStub = [&](const bool after) {
            const std::uint8_t *at = current();
            lsr(false, 3, 2, 15);
            storeContext(3, CTX(blockStores));
            andImm(false, 2, 2, 0x7FFF);
            if (after) {
                addImm12(false, 0, 0, 1);
            } else {
                storeContext(1, CTX(blockPc));
                storeContext(0, CTX(index));
            }
            sub(false, 2, 2, 0);
            sub(true, Reg::Retired, Reg::Retired, 2);
            add(false, 1, 1, 0, Shift::LSL, 2);
            storeContext(1, CTX(exitPc));
            storeContext(CTX(reason), code(after ? ExitReason::Done : ExitReason::Suffix));
            b(exit);
            return at;
        };
        stubs.exitBefore = leaveStub(false);
        stubs.exitAfter = leaveStub(true);

        for (const unsigned bytes: {1u, 2u, 4u, 8u}) {
            stubs.load[loadStub(bytes, false)] = current();
            emitLoadStub(bytes, false);
            stubs.store[storeStub(bytes)] = current();
            emitStoreStub(bytes);
        }
        stubs.load[loadStub(2, true)] = current();
        emitLoadStub(2, true);

        // hook: w0 = a hooked pc, reached through the lookup table. A due service tick leaves
        // first, as in the interpreter loop. The hook returns to LR (m_pc).
        Label hookLeft;
        stubs.hook = current();
        cmpImm12(true, Reg::Retired, 0);
        b(GE, miss);
        mov(false, 1, 0);
        addSigned64(0, Reg::State, m_layout.cpu);
        callHost(reinterpret_cast<const void *>(&runHook));
        cbnz(false, 0, hookLeft);
        loadField(0, m_layout.pc);
        b(lookup);
        bind(hookLeft);
        storeContext(0, CTX(reason));
        loadField(1, m_layout.pc);
        storeContext(1, CTX(exitPc));
        b(exit);
    }

    // --- Blocks -----------------------------------------------------------------------------------

    void Emitter::emitBlock(const std::uint32_t pc, const std::span<const GuestInstruction> instrs, const bool stores, BlockSlot *slot)
    {
        m_blockPc = pc;
        m_count = static_cast<std::uint32_t>(instrs.size());
        m_stores = stores;
        Label budget;

        // The interpreter loop's service-tick check before a block (x21 counts up to the slice
        // limit at zero, see Arm64Jit::run).
        cmpImm12(true, Reg::Retired, 0);
        b(GE, budget);
        addImm12(true, Reg::Retired, Reg::Retired, m_count);
        if (m_layout.profile) {
            mov64(1, reinterpret_cast<std::uint64_t>(&slot->executions));
            ldrOffset(3, 2, 1, 0);
            addImm12(true, 2, 2, 1);
            strOffset(3, 2, 1, 0);
        }

        bool terminated = false;
        for (m_index = 0; m_index < m_count; ++m_index) {
            m_instructionOffsets.push_back(size());
            m_pc = pc + m_index * kInstructionBytes;
            m_current = instrs[m_index];
            m_flagsLive = std::exchange(m_flagsSet, {});
            const EncodedInstruction ei(m_current.raw);
            const InstructionID id = m_current.id;
            m_stackBased = ei.ra == 1;
            const std::uint32_t mask = m_layout.nativeMask;
            if ((mask & FamilyBranch) && emitBranch(ei, id)) {
                terminated = true;
                break;
            }
            if ((mask & (FamilyInteger | FamilyCompare)) && emitInteger(ei, id))
                continue;
            const bool native = ((mask & FamilySystem) && emitSystem(ei, id)) || ((mask & (FamilyLoad | FamilyStore)) && emitMemory(ei, id)) ||
                                ((mask & FamilyFloat) && emitFloat(ei, id)) || ((mask & FamilyPaired) && emitPaired(ei, id));
            if (!native) {
                ++m_callouts;
                calloutCall(m_current, m_pc, m_index);
                if (endsBlock(m_current.raw)) {
                    loadField(0, m_layout.nextPc);
                    exitIndirect();
                    terminated = true;
                }
            }
        }
        if (!terminated)
            exitTo(pc + m_count * kInstructionBytes);

        m_coldOffset = size();
        bind(budget);
        mov32(0, pc);
        b(m_stubs.budgetExit);
        m_outOfLine = true;
        for (std::size_t i = 0; i < m_cold.size(); ++i)
            m_cold[i]();
    }

    void Emitter::calloutCall(const GuestInstruction &instr, const std::uint32_t pc, const std::uint32_t index)
    {
        Label &failed = newLabel();
        if (!m_outOfLine)
            m_cache = {}; // the call clobbers the registers, and the handler may write their guests
        addSigned64(0, Reg::State, m_layout.cpu);
        mov32(1, instr.raw);
        mov32(2, pc);
        callHost(reinterpret_cast<const void *>(callout(instr.id)));
        cbnz(false, 0, failed);
        cold([this, &failed, skipped = m_count - index - 1] {
            bind(failed);
            // Instructions after the one that left did not retire.
            if (skipped)
                subImm12(true, Reg::Retired, Reg::Retired, skipped);
            storeContext(CTX(blockPc), m_blockPc);
            storeContext(CTX(blockStores), m_stores ? 1 : 0);
            b(m_stubs.calloutExit);
        });
    }

    void Emitter::spinCheck(const std::optional<std::uint32_t> target)
    {
        // The interpreter's noteBlockRetired after a whole block: blocks with stores record the
        // retired count, the others leave once the spin threshold is reached (w0 = next pc).
        const std::uint64_t threshold = m_layout.spinThreshold;
        if (threshold == ~std::uint64_t{0})
            return;
        if (m_stores) {
            if (threshold < 4096) {
                addImm12(true, 5, Reg::Retired, static_cast<std::uint32_t>(threshold));
            } else {
                mov64(5, threshold);
                add(true, 5, 5, Reg::Retired);
            }
            strOffset(3, 5, Reg::Ctx, CTX(spinDeadline));
            return;
        }
        ldrOffset(3, 5, Reg::Ctx, CTX(spinDeadline));
        cmp(true, Reg::Retired, 5);
        if (!target) {
            branchFar(GE, m_stubs.spinExit);
            return;
        }
        Label &spin = newLabel();
        b(GE, spin);
        cold([this, &spin, next = *target] {
            bind(spin);
            mov32(0, next);
            b(m_stubs.spinExit);
        });
    }

    void Emitter::exitTo(const std::uint32_t target)
    {
        spinCheck(target);
        // Direct B, patched to the target block once compiled; until then through the lookup.
        Label &jump = newLabel();
        Label &fallback = newLabel();
        bind(jump);
        b(fallback);
        m_pendingLinks.push_back({target, &jump, &fallback});
        cold([this, &fallback, target] {
            bind(fallback);
            mov32(0, target);
            b(m_stubs.lookup);
        });
    }

    void Emitter::exitIndirect()
    {
        // w0 = next pc. An inline lookup gives each indirect branch its own prediction.
        spinCheck(std::nullopt);
        andImm(false, 1, 0, kTableMask << 2);
        add(true, 2, Reg::Table, 1, Shift::LSL, 2);
        ldp(3, 4, 2, 0);
        cmp(false, 3, 0);
        branchFar(NE, m_stubs.miss);
        br(4);
    }

    std::vector<Link> Emitter::links() const
    {
        std::vector<Link> out;
        out.reserve(m_pendingLinks.size());
        for (const auto &link: m_pendingLinks)
            out.push_back({link.target, const_cast<std::uint8_t *>(address(*link.jump)), address(*link.fallback)});
        return out;
    }

    void Emitter::leave(const unsigned index, const bool after)
    {
        Label *&shared = m_leave[after];
        if (!shared) {
            shared = &newLabel();
            cold([this, &tail = *shared, after] {
                bind(tail);
                mov32(1, m_blockPc);
                mov32(2, m_count | (m_stores ? 1u << 15 : 0u));
                b(after ? m_stubs.exitAfter : m_stubs.exitBefore);
            });
        }
        mov32(0, index);
        b(*shared);
    }

    // --- Condition register and carry -------------------------------------------------------------

    void Emitter::recordCr0(const A64::Reg value)
    {
        // Interpreter::updateCR0: LT/GT/EQ of the signed result, SO copied from XER.
        cmpImm12(false, value, 0);
        movz(false, 1, 4);
        movz(false, 2, 8);
        csel(false, 1, 2, 1, LT);
        movz(false, 2, 2);
        csel(false, 1, 2, 1, EQ);
        loadField(2, m_layout.xer);
        bfi(false, 1, 2, 0, 1);
        setCrField(0, 1);
        m_flagsSet = {0, true};
    }

    void Emitter::setCrField(const unsigned field, const A64::Reg value)
    {
        loadCr();
        bfi(false, Reg::Cr, value, (7 - field) * 4, 4);
        storeCr();
    }

    void Emitter::setCarry(const Cond c)
    {
        cset(false, 1, c);
        loadField(2, m_layout.xer);
        bfi(false, 2, 1, 2, 1);
        storeField(2, m_layout.xer);
    }

    void Emitter::loadCarry()
    {
        loadField(2, m_layout.xer);
        ubfx(false, 3, 2, 2, 1);
        cmpImm12(false, 3, 1); // C = CA
    }

    // --- Memory -----------------------------------------------------------------------------------

    void Emitter::effectiveAddress(const EncodedInstruction &i, const bool indexed, const bool update)
    {
        // Update forms always add RA, even RA=0, as the interpreter does.
        if (indexed) {
            if (update || i.ra) {
                const A64::Reg index = useGpr(i.rb);
                add(false, 1, index, useGpr(i.ra));
            } else {
                loadGpr(1, i.rb);
            }
            return;
        }
        const auto displacement = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(i.d)));
        if (update || i.ra) {
            addConst(1, useGpr(i.ra), displacement);
        } else {
            mov32(1, displacement);
        }
    }

    void Emitter::stackCheck(const unsigned bytes, Label &miss, const Access &access)
    {
        // w3 = EA - STACK_BASE; the whole access must fit (64-bit add: no wrap).
        mov32(3, Memory::STACK_BASE);
        sub(false, 3, 1, 3);
        addImm12(true, 4, 3, bytes);
        cmpImm12(true, 4, Memory::STACK_SIZE >> 12, true);
        b(HI, miss);
        access(Reg::Stack, 3);
    }

    void Emitter::stackFirst(const unsigned bytes, Label &done, const Access &access)
    {
        // Accesses based on r1 almost always hit the stack, which the main-RAM check sends out of
        // line: test it first, inline.
        if (!m_stackBased)
            return;
        Label &notStack = newLabel();
        stackCheck(bytes, notStack, access);
        b(done);
        bind(notStack);
    }

    void Emitter::overlayArena(const unsigned bytes, Label &miss, const Access &access)
    {
        if (!m_layout.overlayArena) {
            b(miss);
            return;
        }
        mov32(3, Memory::OVERLAY_ARENA_BASE);
        sub(false, 3, 1, 3);
        cmpConst(3, Memory::OVERLAY_ARENA_SIZE - bytes);
        b(HI, miss);
        ldrOffset(3, 4, Reg::Ctx, CTX(overlayArena));
        access(4, 3);
    }

    void Emitter::lockedCache(const unsigned bytes, Label &miss, const Access &access)
    {
        // The cores' caches sit `stride` apart in guest space and back to back on the host.
        constexpr std::uint32_t stride = Memory::LOCKED_CACHE_BASES[1] - Memory::LOCKED_CACHE_BASES[0];
        static_assert(Memory::LOCKED_CACHE_BASES[2] - Memory::LOCKED_CACHE_BASES[1] == stride && (stride & (stride - 1)) == 0);
        constexpr unsigned strideShift = std::countr_zero(stride);
        constexpr unsigned sizeShift = std::countr_zero(Memory::LOCKED_CACHE_SIZE);
        static_assert((1u << sizeShift) == Memory::LOCKED_CACHE_SIZE);
        mov32(3, Memory::LOCKED_CACHE_BASES[0]);
        sub(false, 3, 1, 3);
        cmpConst(3, static_cast<std::uint32_t>((Memory::LOCKED_CACHE_BASES.size() - 1) * stride + Memory::LOCKED_CACHE_SIZE - bytes));
        b(HI, miss);
        logicConst('&', 4, 3, stride - 1);
        cmpConst(4, Memory::LOCKED_CACHE_SIZE - bytes);
        b(HI, miss);
        lsr(false, 3, 3, strideShift);
        lsl(false, 3, 3, sizeShift);
        add(false, 3, 3, 4);
        ldrOffset(3, 4, Reg::Ctx, CTX(lockedCache));
        access(4, 3);
    }

    Emitter::Access Emitter::loadAccess(const unsigned bytes, const bool signExtend)
    {
        return [this, bytes, signExtend](const A64::Reg base, const A64::Reg index) {
            switch (bytes) {
                case 1:
                    ldrUxtw(0, 0, base, index);
                    break;
                case 2:
                    ldrUxtw(1, 0, base, index);
                    rev16(0, 0);
                    if (signExtend)
                        sxth(0, 0);
                    break;
                case 4:
                    ldrUxtw(2, 0, base, index);
                    rev(false, 0, 0);
                    break;
                default:
                    ldrUxtw(3, 0, base, index);
                    rev(true, 0, 0);
                    break;
            }
        };
    }

    Emitter::Access Emitter::storeAccess(const unsigned bytes)
    {
        // The value stays in w0/x0 for the helper.
        return [this, bytes](const A64::Reg base, const A64::Reg index) {
            switch (bytes) {
                case 1:
                    strUxtw(0, 0, base, index);
                    break;
                case 2:
                    rev16(5, 0);
                    strUxtw(1, 5, base, index);
                    break;
                case 4:
                    rev(false, 5, 0);
                    strUxtw(2, 5, base, index);
                    break;
                default:
                    rev(true, 5, 0);
                    strUxtw(3, 5, base, index);
                    break;
            }
        };
    }

    void Emitter::enterHelper()
    {
        stpPre(FP, A64::LR, SP, -80);
        stp(Reg::Cr, 10, SP, 16);
        stp(11, 12, SP, 32);
        stp(13, 14, SP, 48);
        stp(15, 17, SP, 64);
    }

    void Emitter::leaveHelper()
    {
        ldp(Reg::Cr, 10, SP, 16);
        ldp(11, 12, SP, 32);
        ldp(13, 14, SP, 48);
        ldp(15, 17, SP, 64);
        ldpPost(FP, A64::LR, SP, 80);
    }

    void Emitter::emitLoadStub(const unsigned bytes, const bool signExtend)
    {
        const Access access = loadAccess(bytes, signExtend);
        Label done, notStack, notOverlay, helper;
        stackCheck(bytes, notStack, access);
        bind(done);
        cmp(false, ZR, ZR); // EQ
        ret();
        bind(notStack);
        overlayArena(bytes, notOverlay, access);
        b(done);
        bind(notOverlay);
        lockedCache(bytes, helper, access);
        b(done);
        bind(helper);
        enterHelper();
        mov(true, Reg::SavedEa, 1);
        mov64(0, reinterpret_cast<std::uint64_t>(m_layout.memory));
        movz(false, 2, bytes);
        callHost(reinterpret_cast<const void *>(&loadSlow));
        cmpImm12(true, 1, 0); // NE: unmapped
        if (bytes == 2 && signExtend)
            sxth(0, 0);
        mov(false, 1, Reg::SavedEa);
        leaveHelper();
        ret();
    }

    void Emitter::emitStoreStub(const unsigned bytes)
    {
        constexpr unsigned pageShift = Memory::kCodePageShift;
        constexpr std::uint32_t pageMask = (1u << pageShift) - 1;
        const Access access = storeAccess(bytes);
        Label done, notRam, notStack, notOverlay, helper;
        // A watched page without decoded code: store, then advance its write counter as
        // Memory::noteStore does. Code pages and page-crossing stores take the helper.
        cmp(false, 2, Reg::RamLimit);
        b(HI, notRam);
        lsr(false, 3, 2, pageShift);
        if (bytes > 1) {
            andImm(false, 4, 2, pageMask);
            cmpImm12(false, 4, (1u << pageShift) - bytes);
            b(HI, helper);
        }
        ldrOffset(3, 4, Reg::Ctx, CTX(codePages));
        lsr(false, 6, 2, pageShift + 6);
        ldrX(3, 4, 4, 6, true);
        lsrv(true, 4, 4, 3);
        tbnz(4, 0, helper);
        access(Reg::Ram, 2);
        ldrOffset(3, 4, Reg::Ctx, CTX(pageWrites));
        add(true, 4, 4, 3, Shift::LSL, 2);
        movz(false, 6, 1);
        ldaddal(6, 6, 4); // fetch_add(1, acq_rel)
        bind(done);
        cmp(false, ZR, ZR); // EQ
        ret();
        bind(notRam);
        stackCheck(bytes, notStack, access);
        b(done);
        bind(notStack);
        overlayArena(bytes, notOverlay, access);
        b(done);
        bind(notOverlay);
        lockedCache(bytes, helper, access);
        b(done);
        bind(helper);
        enterHelper();
        mov(true, Reg::SavedEa, 1);
        mov(true, 2, 0);
        mov64(0, reinterpret_cast<std::uint64_t>(m_layout.memory));
        movz(false, 3, bytes);
        callHost(reinterpret_cast<const void *>(&storeSlow));
        cmpImm12(false, 0, 0);
        mov(false, 1, Reg::SavedEa);
        leaveHelper();
        ret();
    }

    void Emitter::load(const unsigned bytes, const bool signExtend)
    {
        Label &other = newLabel();
        Label &done = newLabel();
        const Access access = loadAccess(bytes, signExtend);
        stackFirst(bytes, done, access);
        sub(false, 2, 1, Reg::App);
        cmp(false, 2, Reg::RamLimit);
        b(HI, other);
        access(Reg::Ram, 2);
        bind(done);
        cold([this, &other, &done, stub = m_stubs.load[loadStub(bytes, signExtend)], index = m_index] {
            bind(other);
            callHost(stub);
            b(EQ, done);
            leave(index, false);
        });
    }

    void Emitter::store(const unsigned bytes, const std::function<void()> &tail, const bool replayOnCodeWrite)
    {
        constexpr unsigned pageShift = Memory::kCodePageShift;
        constexpr std::uint32_t pageMask = (1u << pageShift) - 1;
        Label &slow = newLabel();
        Label &done = newLabel();
        const Access access = storeAccess(bytes);
        stackFirst(bytes, done, access);
        sub(false, 2, 1, Reg::App);
        cmp(false, 2, Reg::RamLimit);
        b(HI, slow);
        // Code and watched pages need Memory's tracking; a store crossing a page takes the helper.
        lsr(false, 3, 2, pageShift);
        lsr(false, 4, 2, pageShift + 6);
        ldrX(3, 4, Reg::SlowPages, 4, true);
        lsrv(true, 4, 4, 3);
        tstImm(true, 4, 1);
        b(NE, slow); // TBNZ reaches only 32 KiB, the out-of-line code may be farther
        if (bytes > 1) {
            andImm(false, 4, 2, pageMask);
            cmpImm12(false, 4, (1u << pageShift) - bytes);
            b(HI, slow);
        }
        access(Reg::Ram, 2);
        bind(done);
        if (tail)
            tail();
        cold([this, &slow, &done, stub = m_stubs.store[storeStub(bytes)], tail, replayOnCodeWrite, index = m_index] {
            bind(slow);
            callHost(stub);
            b(EQ, done);
            if (!replayOnCodeWrite) {
                Label fault;
                cmpImm12(false, 0, 1);
                b(HI, fault);
                // Decoded code was written: finish the instruction, then leave right after it.
                if (tail)
                    tail();
                leave(index, true);
                bind(fault);
            }
            leave(index, false);
        });
    }
} // namespace Core::Jit::Arm64
