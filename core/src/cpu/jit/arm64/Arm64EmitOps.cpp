/*
** EPITECH PROJECT, 2026
** core
** File description:
** Arm64EmitOps -- integer, branch, system and memory instructions for the AArch64 recompiler
*/

#include "Arm64Emitter.hpp"
#include "cpu/memory/Memory.hpp"

namespace Core::Jit::Arm64 {
    using namespace A64;

    namespace {
        // Interpreter's rotlMask: bits mb..me inclusive, wrapping when mb > me.
        constexpr std::uint32_t rotateMask(const std::uint32_t mb, const std::uint32_t me)
        {
            std::uint32_t mask = 0;
            for (std::uint32_t i = mb; i != me; i = (i + 1) % 32)
                mask |= 1u << (31 - i);
            return mask | 1u << (31 - me);
        }

        // XO-form arithmetic whose OE variant updates XER[OV]/[SO]: kept on the call-out.
        constexpr bool overflowForm(const InstructionID id)
        {
            switch (id) {
                case E_ADD:
                case E_ADDC:
                case E_ADDE:
                case E_ADDZE:
                case E_ADDME:
                case E_SUBF:
                case E_SUBFC:
                case E_SUBFE:
                case E_SUBFZE:
                case E_SUBFME:
                case E_NEG:
                case E_MULLW:
                case E_MULHW:
                case E_MULHWU:
                case E_DIVW:
                case E_DIVWU:
                    return true;
                default:
                    return false;
            }
        }

        struct MemoryForm {
                unsigned bytes;
                bool indexed, update, signExtend = false, byteReverse = false;
        };

        constexpr bool lookupLoad(const InstructionID id, MemoryForm &a)
        {
            switch (id) {
                case E_LBZ: a = {1, false, false}; return true;
                case E_LBZU: a = {1, false, true}; return true;
                case E_LBZX: a = {1, true, false}; return true;
                case E_LBZUX: a = {1, true, true}; return true;
                case E_LHZ: a = {2, false, false}; return true;
                case E_LHZU: a = {2, false, true}; return true;
                case E_LHZX: a = {2, true, false}; return true;
                case E_LHZUX: a = {2, true, true}; return true;
                case E_LHA: a = {2, false, false, true}; return true;
                case E_LHAU: a = {2, false, true, true}; return true;
                case E_LHAX: a = {2, true, false, true}; return true;
                case E_LHAUX: a = {2, true, true, true}; return true;
                case E_LWZ: a = {4, false, false}; return true;
                case E_LWZU: a = {4, false, true}; return true;
                case E_LWZX: a = {4, true, false}; return true;
                case E_LWZUX: a = {4, true, true}; return true;
                case E_LWBRX: a = {4, true, false, false, true}; return true;
                case E_LHBRX: a = {2, true, false, false, true}; return true;
                default: return false;
            }
        }

        constexpr bool lookupStore(const InstructionID id, MemoryForm &a)
        {
            switch (id) {
                case E_STB: a = {1, false, false}; return true;
                case E_STBU: a = {1, false, true}; return true;
                case E_STBX: a = {1, true, false}; return true;
                case E_STBUX: a = {1, true, true}; return true;
                case E_STH: a = {2, false, false}; return true;
                case E_STHU: a = {2, false, true}; return true;
                case E_STHX: a = {2, true, false}; return true;
                case E_STHUX: a = {2, true, true}; return true;
                case E_STW: a = {4, false, false}; return true;
                case E_STWU: a = {4, false, true}; return true;
                case E_STWX: a = {4, true, false}; return true;
                case E_STWUX: a = {4, true, true}; return true;
                case E_STWBRX: a = {4, true, false, false, true}; return true;
                case E_STHBRX: a = {2, true, false, false, true}; return true;
                default: return false;
            }
        }
    } // namespace

    // --- Integer ----------------------------------------------------------------------------------

    bool Emitter::emitInteger(const EncodedInstruction &i, const InstructionID id)
    {
        if (overflowForm(id) && i.oe)
            return false;
        const auto simm = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<std::int16_t>(i.si)));
        const bool alu = m_layout.nativeMask & FamilyInteger;
        const bool compare = m_layout.nativeMask & FamilyCompare;
        // Result in w0: store it in `rd`, then CR0 for record forms.
        const auto result = [&](const unsigned rd, const bool record) {
            storeGpr(0, rd);
            if (record)
                recordCr0();
        };
        // One host instruction from cached sources to the cached result, which may be one of them.
        const auto direct = [&](const unsigned rd, const bool record, const auto &emitTo) {
            const A64::Reg d = defGpr(rd);
            emitTo(d);
            commitGpr(rd);
            if (record)
                recordCr0(d);
        };

        switch (id) {
            case E_CMP:
            case E_CMPL:
            case E_CMPI:
            case E_CMPLI: {
                if (!compare)
                    return false;
                const bool isSigned = id == E_CMP || id == E_CMPI;
                const A64::Reg a = useGpr(i.ra);
                if (id == E_CMP || id == E_CMPL)
                    cmp(false, a, useGpr(i.rb));
                else
                    cmpConst(a, id == E_CMPI ? simm : i.si & 0xFFFFu);
                movz(false, 1, 4);
                movz(false, 2, 8);
                csel(false, 1, 2, 1, isSigned ? LT : LO);
                movz(false, 2, 2);
                csel(false, 1, 2, 1, EQ);
                loadField(2, m_layout.xer);
                bfi(false, 1, 2, 0, 1);
                setCrField(i.rt >> 2, 1);
                m_flagsSet = {unsigned(i.rt) >> 2, isSigned};
                return true;
            }
            default:
                break;
        }
        if (!alu)
            return false;

        switch (id) {
            case E_ADDI:
            case E_ADDIS: {
                const std::uint32_t imm = id == E_ADDI ? simm : i.si << 16;
                if (i.ra == 0) {
                    mov32(defGpr(i.rt), imm);
                } else {
                    const A64::Reg a = useGpr(i.ra);
                    addConst(defGpr(i.rt), a, imm);
                }
                commitGpr(i.rt);
                return true;
            }
            case E_ADD: {
                const A64::Reg a = useGpr(i.ra), b = useGpr(i.rb);
                direct(i.rt, i.rc, [&](const A64::Reg d) { add(false, d, a, b); });
                return true;
            }
            case E_ADDC: {
                const A64::Reg a = useGpr(i.ra);
                adds(false, 0, a, useGpr(i.rb));
                setCarry(HS);
                result(i.rt, i.rc);
                return true;
            }
            case E_ADDE:
            case E_ADDZE:
            case E_ADDME:
            case E_SUBFE:
            case E_SUBFZE:
            case E_SUBFME: {
                const bool sub = id == E_SUBFE || id == E_SUBFZE || id == E_SUBFME;
                loadGpr(0, i.ra);
                if (sub)
                    mvn(false, 0, 0);
                A64::Reg other = ZR;
                if (id == E_ADDE || id == E_SUBFE) {
                    loadGpr(4, i.rb);
                    other = 4;
                } else if (id == E_ADDME || id == E_SUBFME) {
                    movn(false, 4, 0);
                    other = 4;
                }
                loadCarry();
                adcs(false, 0, 0, other);
                setCarry(HS);
                result(i.rt, i.rc);
                return true;
            }
            case E_ADDIC:
            case E_ADDIC_:
                loadGpr(0, i.ra);
                mov32(1, simm);
                adds(false, 0, 0, 1);
                setCarry(HS);
                result(i.rt, id == E_ADDIC_);
                return true;
            case E_SUBF: {
                const A64::Reg a = useGpr(i.ra), b = useGpr(i.rb);
                direct(i.rt, i.rc, [&](const A64::Reg d) { sub(false, d, b, a); });
                return true;
            }
            case E_SUBFC: {
                const A64::Reg a = useGpr(i.ra);
                subs(false, 0, useGpr(i.rb), a);
                setCarry(HS); // CA is the absence of a borrow, as AArch64's C
                result(i.rt, i.rc);
                return true;
            }
            case E_SUBFIC:
                mov32(0, simm);
                loadGpr(1, i.ra);
                subs(false, 0, 0, 1);
                setCarry(HS);
                result(i.rt, false);
                return true;
            case E_NEG: {
                const A64::Reg a = useGpr(i.ra);
                direct(i.rt, i.rc, [&](const A64::Reg d) { neg(false, d, a); });
                return true;
            }
            case E_MULLI: {
                const A64::Reg a = useGpr(i.ra);
                mov32(1, simm);
                direct(i.rt, false, [&](const A64::Reg d) { mul(false, d, a, 1); });
                return true;
            }
            case E_MULLW: {
                const A64::Reg a = useGpr(i.ra), b = useGpr(i.rb);
                direct(i.rt, i.rc, [&](const A64::Reg d) { mul(false, d, a, b); });
                return true;
            }
            case E_MULHW:
            case E_MULHWU:
                loadGpr(0, i.ra);
                loadGpr(1, i.rb);
                if (id == E_MULHW)
                    smull(0, 0, 1);
                else
                    umull(0, 0, 1);
                lsr(true, 0, 0, 32);
                result(i.rt, i.rc);
                return true;
            case E_DIVW:
            case E_DIVWU: {
                // Division by zero (and INT_MIN / -1) leaves RT unchanged, as in the interpreter.
                Label &skip = newLabel();
                Label &divide = newLabel();
                loadGpr(0, i.ra);
                loadGpr(1, i.rb);
                cbz(false, 1, skip);
                if (id == E_DIVW) {
                    cmnImm12(false, 1, 1);
                    b(NE, divide);
                    cmpConst(0, 0x80000000u);
                    b(EQ, skip);
                    bind(divide);
                    sdiv(false, 0, 0, 1);
                } else {
                    bind(divide);
                    udiv(false, 0, 0, 1);
                }
                storeGprMemory(0, i.rt);
                bind(skip);
                forgetGpr(i.rt); // its cached value is the old one on one path
                if (i.rc) {
                    loadGpr(0, i.rt);
                    recordCr0();
                }
                return true;
            }
            case E_AND:
            case E_ANDC:
            case E_OR:
            case E_ORC:
            case E_NOR:
            case E_NAND:
            case E_XOR:
            case E_EQV: {
                const A64::Reg s = useGpr(i.rs), b = useGpr(i.rb);
                direct(i.ra, i.rc, [&](const A64::Reg d) {
                    switch (id) {
                        case E_AND:
                            andr(false, d, s, b);
                            break;
                        case E_ANDC:
                            bic(false, d, s, b);
                            break;
                        case E_OR:
                            orr(false, d, s, b);
                            break;
                        case E_ORC:
                            orn(false, d, s, b);
                            break;
                        case E_NOR:
                            orr(false, d, s, b);
                            mvn(false, d, d);
                            break;
                        case E_NAND:
                            andr(false, d, s, b);
                            mvn(false, d, d);
                            break;
                        case E_XOR:
                            eor(false, d, s, b);
                            break;
                        default:
                            eon(false, d, s, b);
                            break;
                    }
                });
                return true;
            }
            case E_ORI:
            case E_ORIS:
            case E_XORI:
            case E_XORIS:
            case E_ANDI:
            case E_ANDIS: {
                const std::uint32_t imm = (id == E_ORIS || id == E_XORIS || id == E_ANDIS) ? i.ui << 16 : i.ui;
                if ((id == E_ORI || id == E_ORIS || id == E_XORI || id == E_XORIS) && !imm && i.rs == i.ra)
                    return true; // nop
                const A64::Reg s = useGpr(i.rs);
                const char op = (id == E_ORI || id == E_ORIS) ? '|' : (id == E_XORI || id == E_XORIS) ? '^' : '&';
                direct(i.ra, id == E_ANDI || id == E_ANDIS, [&](const A64::Reg d) { logicConst(op, d, s, imm); });
                return true;
            }
            case E_EXTSB:
            case E_EXTSH:
            case E_CNTLZW: {
                const A64::Reg s = useGpr(i.rt);
                direct(i.ra, i.rc, [&](const A64::Reg d) {
                    if (id == E_EXTSB)
                        sxtb(d, s);
                    else if (id == E_EXTSH)
                        sxth(d, s);
                    else
                        clz(false, d, s);
                });
                return true;
            }
            case E_SLW:
            case E_SRW:
                // 64-bit shift of the zero-extended source by RB mod 64: amounts 32-63 give zero.
                loadGpr(0, i.rs);
                loadGpr(1, i.rb);
                if (id == E_SLW)
                    lslv(true, 0, 0, 1);
                else
                    lsrv(true, 0, 0, 1);
                result(i.ra, i.rc);
                return true;
            case E_SRAW:
                // 64-bit arithmetic shift of the sign-extended source by RB mod 64; amounts 32-63
                // give the sign. CA = negative source with one bits shifted out, i.e. shifting the
                // result back does not give the source.
                loadGpr(0, i.rs);
                loadGpr(1, i.rb);
                sbfm(true, 2, 0, 0, 31); // sxtw x2, w0
                asrv(true, 0, 2, 1);
                lslv(true, 3, 0, 1);
                cmp(true, 3, 2);
                cset(false, 4, NE);
                andr(false, 4, 4, 2, Shift::LSR, 31);
                loadField(2, m_layout.xer);
                bfi(false, 2, 4, 2, 1);
                storeField(2, m_layout.xer);
                result(i.ra, i.rc);
                return true;
            case E_SRAWI: {
                const unsigned n = i.sh;
                loadGpr(0, i.rs);
                if (n) {
                    tstImm(false, 0, (1u << n) - 1);
                    cset(false, 4, NE);
                    andr(false, 4, 4, 0, Shift::LSR, 31);
                    asr(false, 0, 0, n);
                } else {
                    movz(false, 4, 0);
                }
                loadField(2, m_layout.xer);
                bfi(false, 2, 4, 2, 1);
                storeField(2, m_layout.xer);
                result(i.ra, i.rc);
                return true;
            }
            case E_RLWINM:
            case E_RLWNM:
            case E_RLWIMI: {
                const std::uint32_t mask = rotateMask(i.mb, i.me);
                if (id == E_RLWINM && i.mb <= i.me && (i.sh == 31 - i.me || (i.me == 31 && i.mb >= 32 - i.sh))) {
                    // A plain field: shifted left into place (slwi, clrlwi) or extracted (srwi, extrwi).
                    const A64::Reg s = useGpr(i.rs);
                    const unsigned width = i.me - i.mb + 1;
                    direct(i.ra, i.rc,
                           [&](const A64::Reg d) { ubfm(false, d, s, (32 - i.sh) & 31, i.sh == 31 - i.me ? width - 1 : 32 - i.sh + width - 1); });
                    return true;
                }
                loadGpr(0, i.rs);
                if (id == E_RLWNM) {
                    loadGpr(1, i.rb);
                    neg(false, 1, 1);
                    rorv(false, 0, 0, 1); // rotate left by RB mod 32
                } else if (i.sh) {
                    ror(false, 0, 0, (32 - i.sh) & 31);
                }
                logicConst('&', 0, 0, mask);
                if (id == E_RLWIMI) {
                    loadGpr(1, i.ra);
                    logicConst('&', 1, 1, ~mask);
                    orr(false, 0, 0, 1);
                }
                result(i.ra, i.rc);
                return true;
            }
            default:
                return false;
        }
    }

    // --- System -----------------------------------------------------------------------------------

    bool Emitter::emitSystem(const EncodedInstruction &i, const InstructionID id)
    {
        // The SPR field holds the number with its two 5-bit halves swapped.
        const std::uint32_t spr = ((i.spr >> 5) & 0x1F) | ((i.spr & 0x1F) << 5);
        switch (id) {
            case E_SYNC:
            case E_ISYNC:
            case E_EIEIO:
            case E_DCBST:
            case E_DCBF:
            case E_DCBI:
            case E_DCBT:
            case E_ICBI:
                return true;
            case E_MFCR:
                loadCr();
                storeGpr(Reg::Cr, i.rt);
                return true;
            case E_MTCRF: {
                std::uint32_t mask = 0;
                for (unsigned bit = 0; bit < 8; ++bit)
                    if ((i.fxm >> bit) & 1)
                        mask |= 0xFu << (bit * 4);
                loadGpr(0, i.rs);
                loadCr();
                logicConst('&', 0, 0, mask);
                logicConst('&', 1, Reg::Cr, ~mask);
                orr(false, Reg::Cr, 0, 1);
                storeCr();
                return true;
            }
            case E_MFSPR:
            case E_MTSPR: {
                // XER, LR, CTR and the GQRs inline; every other SPR (time base, ...) keeps its call-out.
                std::int32_t reg = m_layout.xer;
                if ((spr >= 896 && spr <= 903) || (spr >= 912 && spr <= 919))
                    reg = m_layout.gqr + static_cast<std::int32_t>((spr & 7) * 4);
                else if (spr == 8)
                    reg = m_layout.lr;
                else if (spr == 9)
                    reg = m_layout.ctr;
                else if (spr != 1)
                    return false;
                if (id == E_MFSPR) {
                    loadField(0, reg);
                    storeGpr(0, i.rt);
                } else {
                    loadGpr(0, i.rs);
                    storeField(0, reg);
                }
                return true;
            }
            case E_MCRF: {
                const unsigned from = (i.raw >> 18) & 7;
                loadCr();
                ubfx(false, 1, Reg::Cr, (7 - from) * 4, 4);
                setCrField((i.raw >> 23) & 7, 1);
                return true;
            }
            case E_CRAND:
            case E_CROR:
            case E_CRXOR:
            case E_CRNAND:
            case E_CRNOR:
            case E_CRANDC:
            case E_CRORC:
            case E_CREQV: {
                // CR bit n lives at raw bit 31 - n.
                loadCr();
                ubfx(false, 1, Reg::Cr, 31 - i.ra, 1);
                ubfx(false, 2, Reg::Cr, 31 - i.rb, 1);
                switch (id) {
                    case E_CRAND: andr(false, 1, 1, 2); break;
                    case E_CROR: orr(false, 1, 1, 2); break;
                    case E_CRXOR: eor(false, 1, 1, 2); break;
                    case E_CRNAND: andr(false, 1, 1, 2); eorImm(false, 1, 1, 1); break;
                    case E_CRNOR: orr(false, 1, 1, 2); eorImm(false, 1, 1, 1); break;
                    case E_CRANDC: bic(false, 1, 1, 2); break;
                    case E_CRORC: orn(false, 1, 1, 2); andImm(false, 1, 1, 1); break;
                    default: eor(false, 1, 1, 2); eorImm(false, 1, 1, 1); break;
                }
                bfi(false, Reg::Cr, 1, 31 - i.rt, 1);
                storeCr();
                return true;
            }
            default:
                return false;
        }
    }

    // --- Branches ---------------------------------------------------------------------------------

    // Ends the block on every path. Mirrors the interpreter's LR quirks: bc and bclr set LR only
    // when taken, bcctr sets it before evaluating the condition.
    bool Emitter::emitBranch(const EncodedInstruction &i, const InstructionID id)
    {
        const std::uint32_t next = m_pc + kInstructionBytes;
        if (id == E_B || id == E_BA || id == E_BL || id == E_BLA) {
            const std::int32_t offset = static_cast<std::int32_t>(i.li << 8) >> 6;
            const bool absolute = id == E_BA || id == E_BLA;
            if (id == E_BL || id == E_BLA) {
                mov32(5, next);
                storeField(5, m_layout.lr);
            }
            exitTo(absolute ? static_cast<std::uint32_t>(offset) - Memory::ApplicationCode : m_pc + static_cast<std::uint32_t>(offset));
            return true;
        }
        if (id != E_BC && id != E_BCLR && id != E_BCTR)
            return false;

        const std::uint32_t bo = i.rt;
        const std::uint32_t bi = i.ra;
        const bool testCtr = !(bo & 4), ctrZero = bo & 2, testCr = !(bo & 16), crValue = bo & 8;
        Label &notTaken = newLabel();
        if (id == E_BCTR) {
            // An import sentinel (CTR after the optional decrement) dispatches HLE through the
            // interpreter's handler.
            Label &import = newLabel();
            loadField(0, m_layout.ctr);
            if (testCtr)
                subImm12(false, 0, 0, 1);
            mov32(1, 0xC0000000u);
            cmp(false, 0, 1);
            b(HS, import);
            cold([this, &import, instr = m_current, pc = m_pc, index = m_index] {
                bind(import);
                calloutCall(instr, pc, index);
                loadField(0, m_layout.nextPc);
                exitIndirect();
            });
            if (i.lk) {
                mov32(5, next);
                storeField(5, m_layout.lr);
            }
        }
        if (id == E_BCLR)
            loadField(8, m_layout.lr);
        if (testCtr) {
            loadField(5, m_layout.ctr);
            subsImm12(false, 5, 5, 1);
            storeField(5, m_layout.ctr);
            b(ctrZero ? NE : EQ, notTaken);
        }
        if (testCr) {
            const unsigned bit = bi & 3; // LT, GT, EQ, SO
            if (id != E_BCTR && !testCtr && bi >> 2 == m_flagsLive.field && bit != 3) {
                // The previous instruction compared: its host flags decide, without waiting for CR.
                const bool isSigned = m_flagsLive.isSigned;
                const Cond holds = bit == 2 ? EQ : bit == 1 ? (isSigned ? GT : HI) : (isSigned ? LT : LO);
                b(crValue ? invert(holds) : holds, notTaken);
            } else {
                loadCr();
                if (crValue)
                    tbz(Reg::Cr, 31 - bi, notTaken);
                else
                    tbnz(Reg::Cr, 31 - bi, notTaken);
            }
        }
        // Taken.
        if (id != E_BCTR && i.lk) {
            mov32(5, next);
            storeField(5, m_layout.lr);
        }
        if (id == E_BC) {
            const auto displacement = static_cast<std::int32_t>(static_cast<std::int16_t>(i.raw & 0xFFFC));
            exitTo(i.aa ? static_cast<std::uint32_t>(displacement) - Memory::ApplicationCode : m_pc + static_cast<std::uint32_t>(displacement));
        } else {
            if (id == E_BCLR) {
                mov(false, 0, 8);
            } else {
                loadField(0, m_layout.ctr);
                mov32(1, Memory::ApplicationCode);
                sub(false, 0, 0, 1);
            }
            exitIndirect();
        }
        bind(notTaken);
        if (testCtr || testCr)
            exitTo(next);
        return true;
    }

    // --- Memory dispatch --------------------------------------------------------------------------

    void Emitter::multiple(const EncodedInstruction &i, const bool isStore)
    {
        // lmw / stmw: registers RT..r31 from or to consecutive words. A range wholly in main RAM
        // (and, for stores, outside code and watched pages) or on the stack moves inline; anything
        // else runs the interpreter's handler, which also covers faults part-way through.
        const unsigned first = i.rt;
        const unsigned bytes = (32 - first) * 4;
        Label &body = newLabel();
        Label &stack = newLabel();
        Label &handler = newLabel();
        Label &done = newLabel();
        effectiveAddress(i, false, false);
        sub(false, 2, 1, Reg::App);
        addImm12(true, 3, 2, bytes);
        addImm12(true, 4, Reg::RamLimit, 8);
        cmp(true, 3, 4);
        b(HI, stack);
        if (isStore) {
            // At most 128 bytes: the first and last pages cover the range.
            for (const unsigned end: {0u, bytes - 1}) {
                addImm12(false, 3, 2, end);
                lsr(false, 4, 3, Memory::kCodePageShift);
                lsr(false, 5, 3, Memory::kCodePageShift + 6);
                ldrX(3, 5, Reg::SlowPages, 5, true);
                lsrv(true, 5, 5, 4);
                tstImm(true, 5, 1);
                b(NE, handler);
            }
        }
        add(true, 8, Reg::Ram, 2);
        bind(body);
        for (unsigned r = first, offset = 0; r < 32; ++r, offset += 4) {
            if (isStore) {
                loadGprMemory(0, r);
                rev(false, 0, 0);
                strOffset(2, 0, 8, offset);
            } else {
                ldrOffset(2, 0, 8, offset);
                rev(false, 0, 0);
                storeGprMemory(0, r);
                forgetGpr(r);
            }
        }
        rejoin(done);
        cold([this, &stack, &body, &handler, &done, bytes, instr = m_current, pc = m_pc, index = m_index] {
            bind(stack);
            mov32(3, Memory::STACK_BASE);
            sub(false, 3, 1, 3);
            addImm12(true, 4, 3, bytes);
            cmpImm12(true, 4, Memory::STACK_SIZE >> 12, true);
            b(HI, handler);
            add(true, 8, Reg::Stack, 3);
            b(body);
            bind(handler);
            calloutCall(instr, pc, index);
            reload(done);
            b(done);
        });
    }

    bool Emitter::emitMemory(const EncodedInstruction &i, const InstructionID id)
    {
        MemoryForm a{};
        if ((m_layout.nativeMask & FamilyLoad) && lookupLoad(id, a)) {
            effectiveAddress(i, a.indexed, a.update);
            load(a.bytes, a.signExtend);
            if (a.byteReverse) {
                if (a.bytes == 2)
                    rev16(0, 0);
                else
                    rev(false, 0, 0);
            }
            storeGpr(0, i.rt);
            if (a.update)
                storeGpr(1, i.ra);
            return true;
        }
        if ((id == E_LMW && (m_layout.nativeMask & FamilyLoad)) || (id == E_STMW && (m_layout.nativeMask & FamilyStore))) {
            multiple(i, id == E_STMW);
            return true;
        }
        if ((m_layout.nativeMask & FamilyStore) && lookupStore(id, a)) {
            effectiveAddress(i, a.indexed, a.update);
            loadGpr(0, i.rs); // read before the update: RS may be RA
            if (a.byteReverse) {
                if (a.bytes == 2)
                    rev16(0, 0);
                else
                    rev(false, 0, 0);
            }
            if (a.update)
                store(a.bytes, [this, ra = i.ra] { storeGpr(1, ra); });
            else
                store(a.bytes);
            return true;
        }
        return false;
    }
} // namespace Core::Jit::Arm64
