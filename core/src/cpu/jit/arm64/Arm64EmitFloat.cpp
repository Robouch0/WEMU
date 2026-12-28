/*
** EPITECH PROJECT, 2026
** core
** File description:
** Arm64EmitFloat -- floating-point and paired-single instructions for the AArch64 recompiler
*/

#include "Arm64Emitter.hpp"

namespace Core::Jit::Arm64 {
    using namespace A64;

    namespace {
        constexpr std::uint64_t kSignBit = 0x8000000000000000ull;

        enum class Lane : std::uint8_t { Ps0, Ps1 };

        // Paired-single arithmetic applied to both lanes (Interpreter pairLanes).
        constexpr bool pairedArithmetic(const InstructionID id)
        {
            switch (id) {
                case E_PS_ADD:
                case E_PS_SUB:
                case E_PS_MUL:
                case E_PS_DIV:
                case E_PS_MADD:
                case E_PS_MSUB:
                case E_PS_NMADD:
                case E_PS_NMSUB:
                case E_PS_RES:
                case E_PS_RSQRTE:
                    return true;
                default:
                    return false;
            }
        }
    } // namespace

    void Emitter::loadFpr(const A64::Reg d, const std::int32_t offset)
    {
        if (offset >= 0 && ldrDOffset(d, Reg::State, offset))
            return;
        addSigned64(Reg::Tmp, Reg::State, offset);
        ldrDOffset(d, Reg::Tmp, 0);
    }

    void Emitter::storeFpr(const A64::Reg d, const std::int32_t offset)
    {
        if (offset >= 0 && strDOffset(d, Reg::State, offset))
            return;
        addSigned64(Reg::Tmp, Reg::State, offset);
        strDOffset(d, Reg::Tmp, 0);
    }

    void Emitter::loadBits(const A64::Reg x, const std::int32_t offset)
    {
        if (offset >= 0 && ldrOffset(3, x, Reg::State, offset))
            return;
        addSigned64(Reg::Tmp, Reg::State, offset);
        ldrOffset(3, x, Reg::Tmp, 0);
    }

    void Emitter::storeBits(const A64::Reg x, const std::int32_t offset)
    {
        if (offset >= 0 && strOffset(3, x, Reg::State, offset))
            return;
        addSigned64(Reg::Tmp, Reg::State, offset);
        strOffset(3, x, Reg::Tmp, 0);
    }

    void Emitter::recordCr1(const EncodedInstruction &i)
    {
        // Interpreter::updateCR1: FX, FEX, VX, OX are FPSCR's top four bits, in CR order.
        if (!i.rc)
            return;
        loadField(1, m_layout.fpscr);
        lsr(false, 1, 1, 28);
        setCrField(1, 1);
    }

    void Emitter::roundToSingle(const A64::Reg d)
    {
        fcvtSFromD(d, d);
        fcvtDFromS(d, d);
    }

    // d0 = op(a, b, c) for one lane, as the interpreter computes it in double precision.
    void Emitter::arithmetic(const InstructionID id, const std::int32_t a, const std::int32_t rb, const std::int32_t c)
    {
        switch (id) {
            case E_FADD:
            case E_FADDS:
            case E_PS_ADD:
                loadFpr(0, a);
                loadFpr(1, rb);
                faddD(0, 0, 1);
                break;
            case E_FSUB:
            case E_FSUBS:
            case E_PS_SUB:
                loadFpr(0, a);
                loadFpr(1, rb);
                fsubD(0, 0, 1);
                break;
            case E_FMUL:
            case E_FMULS:
            case E_PS_MUL:
                loadFpr(0, a);
                loadFpr(1, c);
                fmulD(0, 0, 1);
                break;
            case E_FDIV:
            case E_FDIVS:
            case E_PS_DIV:
                loadFpr(0, a);
                loadFpr(1, rb);
                fdivD(0, 0, 1);
                break;
            case E_FSQRT:
                loadFpr(0, rb);
                fsqrtD(0, 0);
                break;
            case E_FRSQRTE:
            case E_PS_RSQRTE:
                loadFpr(1, rb);
                fsqrtD(1, 1);
                fmovDOne(0);
                fdivD(0, 0, 1);
                break;
            case E_FRES:
            case E_PS_RES:
                loadFpr(1, rb);
                fmovDOne(0);
                fdivD(0, 0, 1);
                break;
            default: {
                // Fused forms: std::fma(a, c, +-b), optionally negated. Negations are separate
                // sign flips, as in the interpreter, so directed rounding modes agree too. NaN
                // results replay the interpreter's handler (guardNaN).
                const bool negateAddend = id == E_FMSUB || id == E_FMSUBS || id == E_FNMSUB || id == E_FNMSUBS || id == E_PS_MSUB || id == E_PS_NMSUB;
                const bool negateResult =
                        id == E_FNMADD || id == E_FNMADDS || id == E_FNMSUB || id == E_FNMSUBS || id == E_PS_NMADD || id == E_PS_NMSUB;
                loadFpr(0, a);
                loadFpr(1, c);
                loadFpr(2, rb);
                if (negateAddend)
                    fnegD(2, 2);
                fmaddD(0, 0, 1, 2); // a * c + b
                if (negateResult)
                    fnegD(0, 0);
                break;
            }
        }
    }

    Assembler::Label &Emitter::guardNaN(const std::initializer_list<A64::Reg> results)
    {
        // Which NaN an operation returns depends on the host and on how the compiler ordered the
        // interpreter's operands, so a NaN result replays the instruction through its handler.
        // Nothing is written before this check.
        Label &replay = newLabel();
        Label &done = newLabel();
        for (const auto d: results) {
            fcmpD(d, d);
            b(VS, replay);
        }
        cold([this, &replay, &done, instr = m_current, pc = m_pc, index = m_index] {
            bind(replay);
            calloutCall(instr, pc, index);
            reload(done);
            b(done);
        });
        return done;
    }

    bool Emitter::emitFloat(const EncodedInstruction &i, const InstructionID id)
    {
        const auto single = [&] {
            roundToSingle(0);
            storeFpr(0, fpr(i.frt));
            storeFpr(0, ps1(i.frt));
        };
        switch (id) {
            case E_FADD:
            case E_FSUB:
            case E_FMUL:
            case E_FDIV:
            case E_FSQRT:
            case E_FRSQRTE:
            case E_FMADD:
            case E_FMSUB:
            case E_FNMADD:
            case E_FNMSUB: {
                arithmetic(id, fpr(i.fra), fpr(i.frb), fpr(i.frc));
                Label &done = guardNaN({0});
                storeFpr(0, fpr(i.frt));
                recordCr1(i);
                rejoin(done);
                return true;
            }
            case E_FADDS:
            case E_FSUBS:
            case E_FMULS:
            case E_FDIVS:
            case E_FRES:
            case E_FMADDS:
            case E_FMSUBS:
            case E_FNMADDS:
            case E_FNMSUBS: {
                // Single results fill both paired-single lanes.
                arithmetic(id, fpr(i.fra), fpr(i.frb), fpr(i.frc));
                Label &done = guardNaN({0});
                single();
                recordCr1(i);
                rejoin(done);
                return true;
            }
            case E_FRSP:
                loadFpr(0, fpr(i.frb));
                single();
                recordCr1(i);
                return true;
            case E_FMR:
            case E_FNEG:
            case E_FABS:
            case E_FNABS:
                loadBits(0, fpr(i.frb));
                if (id == E_FNEG)
                    eorImm(true, 0, 0, kSignBit);
                else if (id == E_FABS)
                    andImm(true, 0, 0, ~kSignBit);
                else if (id == E_FNABS)
                    orrImm(true, 0, 0, kSignBit);
                storeBits(0, fpr(i.frt));
                recordCr1(i);
                return true;
            case E_FSEL:
                // FRT = (FRA >= 0 and not NaN) ? FRC : FRB.
                loadFpr(0, fpr(i.fra));
                loadBits(1, fpr(i.frb));
                loadBits(2, fpr(i.frc));
                fcmpZeroD(0);
                csel(true, 1, 2, 1, GE); // GE is false when unordered
                storeBits(1, fpr(i.frt));
                recordCr1(i);
                return true;
            case E_FCTIW:
            case E_FCTIWZ:
                // toInt32Clamped: NaN gives 0x80000000; the conversion saturates out-of-range
                // values to INT_MIN / INT_MAX like the interpreter's clamp.
                loadFpr(0, fpr(i.frb));
                if (id == E_FCTIW) {
                    frintiD(1, 0); // round in the current mode, as std::nearbyint
                    fcvtzsWFromD(2, 1);
                } else {
                    fcvtzsWFromD(2, 0);
                }
                fcmpD(0, 0);
                mov32(3, 0x80000000u);
                csel(false, 2, 3, 2, VS);
                orrImm(true, 2, 2, 0xFFF8000000000000ull);
                storeBits(2, fpr(i.frt));
                recordCr1(i);
                return true;
            case E_FCMPU:
                compareFloat(fpr(i.fra), fpr(i.frb), i.bf, false);
                return true;
            default:
                return emitFloatMemory(i, id);
        }
    }

    // CR[bf] and FPSCR[FPCC] from a compare; NaN operands set SO and FPSCR[VXSNAN] (and VXVC
    // for ordered compares), as Interpreter's FCMPU and PS_CMPO0.
    void Emitter::compareFloat(const std::int32_t lhs, const std::int32_t rhs, const unsigned field, const bool ordered)
    {
        Label &unordered = newLabel();
        Label &done = newLabel();
        loadFpr(0, lhs);
        loadFpr(1, rhs);
        fcmpD(0, 1);
        b(VS, unordered);
        movz(false, 1, 2);
        movz(false, 2, 4);
        csel(false, 1, 2, 1, GT);
        movz(false, 2, 8);
        csel(false, 1, 2, 1, MI);
        bind(done);
        loadField(2, m_layout.fpscr);
        bfi(false, 2, 1, 12, 4);
        storeField(2, m_layout.fpscr);
        setCrField(field, 1);
        cold([this, &unordered, &done, lhs, rhs, ordered] {
            bind(unordered);
            // Signalling NaN: all-ones exponent, quiet bit clear, non-zero fraction. Shifted left
            // by one: strictly between 0xFFE0... and 0xFFF0....
            mov64(5, 0xFFE0000000000000ull);
            mov64(6, 0xFFF0000000000000ull);
            const auto signalling = [this](const std::int32_t value, const A64::Reg out) {
                loadBits(3, value);
                lsl(true, 3, 3, 1);
                cmp(true, 3, 5);
                cset(false, out, HI);
                cmp(true, 3, 6);
                cset(false, 4, LO);
                andr(false, out, out, 4);
            };
            signalling(lhs, 7);
            signalling(rhs, 8);
            orr(false, 7, 7, 8);
            loadField(2, m_layout.fpscr);
            bfi(false, 2, 7, 24, 1); // VXSNAN
            if (ordered)
                orrImm(false, 2, 2, 1u << 19); // VXVC
            storeField(2, m_layout.fpscr);
            movz(false, 1, 1);
            b(done);
        });
    }

    bool Emitter::emitFloatMemory(const EncodedInstruction &i, const InstructionID id)
    {
        bool isLoad = true, isDouble = false, indexed = false, update = false;
        switch (id) {
            case E_LFS: break;
            case E_LFSU: update = true; break;
            case E_LFSX: indexed = true; break;
            case E_LFSUX: indexed = update = true; break;
            case E_LFD: isDouble = true; break;
            case E_LFDU: isDouble = update = true; break;
            case E_LFDX: isDouble = indexed = true; break;
            case E_LFDUX: isDouble = indexed = update = true; break;
            case E_STFS: isLoad = false; break;
            case E_STFSU: isLoad = false; update = true; break;
            case E_STFSX: isLoad = false; indexed = true; break;
            case E_STFSUX: isLoad = false; indexed = update = true; break;
            case E_STFD: isLoad = false; isDouble = true; break;
            case E_STFDU: isLoad = false; isDouble = update = true; break;
            case E_STFDX: isLoad = false; isDouble = indexed = true; break;
            case E_STFDUX: isLoad = false; isDouble = indexed = update = true; break;
            case E_STFIWX:
                // Low word of the FPR bits.
                effectiveAddress(i, true, false);
                loadField(0, fpr(i.frt));
                store(4);
                return true;
            default:
                return false;
        }
        effectiveAddress(i, indexed, update);
        const auto finish = [this, ra = i.ra, update] {
            if (update)
                storeGpr(1, ra);
        };
        if (isLoad) {
            if (isDouble) {
                load(8, false);
                storeBits(0, fpr(i.frt));
            } else {
                load(4, false);
                fmovSFromW(0, 0);
                fcvtDFromS(0, 0);
                storeFpr(0, fpr(i.frt));
                storeFpr(0, ps1(i.frt));
            }
            finish();
            return true;
        }
        if (isDouble) {
            loadBits(0, fpr(i.frt));
        } else {
            loadFpr(0, fpr(i.frt));
            fcvtSFromD(0, 0);
            fmovWFromS(0, 0);
        }
        if (update)
            store(isDouble ? 8 : 4, finish);
        else
            store(isDouble ? 8 : 4);
        return true;
    }

    bool Emitter::emitPaired(const EncodedInstruction &i, const InstructionID id)
    {
        const auto lane = [&](const Lane l, const unsigned r) { return l == Lane::Ps0 ? fpr(r) : ps1(r); };
        if (pairedArithmetic(id)) {
            // Both lanes are computed before either is written: FRT may be a source.
            arithmetic(id, fpr(i.fra), fpr(i.frb), fpr(i.frc));
            fmovXFromD(8, 0);
            arithmetic(id, ps1(i.fra), ps1(i.frb), ps1(i.frc));
            fmovDFromX(4, 8);
            Label &done = guardNaN({4, 0});
            roundToSingle(4);
            roundToSingle(0);
            storeFpr(4, fpr(i.frt));
            storeFpr(0, ps1(i.frt));
            recordCr1(i);
            rejoin(done);
            return true;
        }
        switch (id) {
            case E_PS_MULS0:
            case E_PS_MULS1:
            case E_PS_MADDS0:
            case E_PS_MADDS1: {
                // Both lanes scaled by one lane of FRC, read first.
                const bool fused = id == E_PS_MADDS0 || id == E_PS_MADDS1;
                loadFpr(3, (id == E_PS_MULS0 || id == E_PS_MADDS0) ? fpr(i.frc) : ps1(i.frc));
                for (const Lane l: {Lane::Ps0, Lane::Ps1}) {
                    const A64::Reg out = l == Lane::Ps0 ? 4 : 0;
                    loadFpr(out, lane(l, i.fra));
                    if (fused) {
                        loadFpr(2, lane(l, i.frb));
                        fmaddD(out, out, 3, 2); // a * s + b
                    } else {
                        fmulD(out, out, 3);
                    }
                }
                Label &done = guardNaN({4, 0});
                roundToSingle(4);
                roundToSingle(0);
                storeFpr(4, fpr(i.frt));
                storeFpr(0, ps1(i.frt));
                recordCr1(i);
                rejoin(done);
                return true;
            }
            case E_PS_SUM0:
            case E_PS_SUM1: {
                // sum0: ps0 = single(a.ps0 + b.ps1), ps1 = c.ps1; sum1: ps0 = c.ps0, ps1 = the sum.
                loadFpr(0, fpr(i.fra));
                loadFpr(1, ps1(i.frb));
                faddD(0, 0, 1);
                Label &done = guardNaN({0});
                roundToSingle(0);
                if (id == E_PS_SUM0) {
                    loadBits(2, ps1(i.frc));
                    storeBits(2, ps1(i.frt));
                    storeFpr(0, fpr(i.frt));
                } else {
                    loadBits(2, fpr(i.frc));
                    storeBits(2, fpr(i.frt));
                    storeFpr(0, ps1(i.frt));
                }
                recordCr1(i);
                rejoin(done);
                return true;
            }
            case E_PS_SEL:
                for (const Lane l: {Lane::Ps0, Lane::Ps1}) {
                    const A64::Reg out = l == Lane::Ps0 ? 6 : 7;
                    loadFpr(0, lane(l, i.fra));
                    loadBits(out, lane(l, i.frb));
                    loadBits(2, lane(l, i.frc));
                    fcmpZeroD(0);
                    csel(true, out, 2, out, GE);
                }
                storeBits(6, fpr(i.frt));
                storeBits(7, ps1(i.frt));
                recordCr1(i);
                return true;
            case E_PS_MR:
            case E_PS_NEG:
            case E_PS_ABS:
            case E_PS_NABS:
                loadBits(6, fpr(i.frb));
                loadBits(7, ps1(i.frb));
                for (const A64::Reg r: {A64::Reg{6}, A64::Reg{7}}) {
                    if (id == E_PS_NEG)
                        eorImm(true, r, r, kSignBit);
                    else if (id == E_PS_ABS)
                        andImm(true, r, r, ~kSignBit);
                    else if (id == E_PS_NABS)
                        orrImm(true, r, r, kSignBit);
                }
                storeBits(6, fpr(i.frt));
                storeBits(7, ps1(i.frt));
                recordCr1(i);
                return true;
            case E_PS_MERGE00:
            case E_PS_MERGE01:
            case E_PS_MERGE10:
            case E_PS_MERGE11:
                loadBits(6, (id == E_PS_MERGE00 || id == E_PS_MERGE01) ? fpr(i.fra) : ps1(i.fra));
                loadBits(7, (id == E_PS_MERGE00 || id == E_PS_MERGE10) ? fpr(i.frb) : ps1(i.frb));
                storeBits(6, fpr(i.frt));
                storeBits(7, ps1(i.frt));
                recordCr1(i);
                return true;
            case E_PS_CMPO0:
                compareFloat(fpr(i.fra), fpr(i.frb), i.bf, true);
                return true;
            case E_PSQ_L:
            case E_PSQ_ST:
            case E_PSQ_LU:
            case E_PSQ_STU:
                quantized(i, id);
                return true;
            default:
                return false;
        }
    }

    // psq_l / psq_st. Float GQR types (0-3) run inline; integer types go through the
    // interpreter's handler from cold code.
    void Emitter::quantized(const EncodedInstruction &i, const InstructionID id)
    {
        Label &integer = newLabel();
        Label &done = newLabel();
        const auto displacement = (i.psd & 0x800) ? static_cast<std::int32_t>(i.psd) - 0x1000 : static_cast<std::int32_t>(i.psd);
        const bool loading = id == E_PSQ_L || id == E_PSQ_LU;
        const bool updating = id == E_PSQ_LU || id == E_PSQ_STU;
        // The type is bits 16-18 for loads, bits 0-2 for stores.
        loadField(0, m_layout.gqr + static_cast<std::int32_t>(i.psI * 4));
        tstImm(false, 0, loading ? 0x40000u : 0x4u);
        b(NE, integer);
        if (i.ra) {
            addConst(1, useGpr(i.ra), static_cast<std::uint32_t>(displacement));
        } else {
            mov32(1, static_cast<std::uint32_t>(displacement));
        }
        if (loading) {
            if (i.psW) {
                load(4, false);
                fmovSFromW(0, 0);
                fmovDOne(1);
            } else {
                // One 8-byte read: ps0 in the high word, ps1 in the low word.
                load(8, false);
                fmovSFromW(1, 0);
                lsr(true, 0, 0, 32);
                fmovSFromW(0, 0);
                fcvtDFromS(1, 1);
            }
            fcvtDFromS(0, 0);
            storeFpr(0, fpr(i.frt));
            storeFpr(1, ps1(i.frt));
            if (updating)
                storeGpr(1, i.ra);
        } else {
            const auto single = [this](const std::int32_t lane) {
                loadFpr(0, lane);
                fcvtSFromD(0, 0);
                fmovWFromS(0, 0);
            };
            const auto updateBase = [this, i] { storeGpr(1, i.ra); };
            if (i.psW) {
                single(fpr(i.frt));
                store(4, updating ? std::function<void()>{updateBase} : std::function<void()>{}, true);
            } else {
                // Both lanes at once, ps0 in the high word.
                Label &lanes = newLabel();
                Label &stored = newLabel();
                directPage(Reg::StorePages, lanes);
                single(fpr(i.frt));
                loadFpr(1, ps1(i.frt));
                fcvtSFromD(1, 1);
                fmovWFromS(5, 1);
                orr(true, 0, 5, 0, Shift::LSL, 32);
                storeAccess(8)(3, 1);
                bind(stored);
                if (updating)
                    updateBase();
                // Lane by lane, as the interpreter writes them, where stores are tracked; a code
                // write in the first lane replays the whole instruction in the interpreter.
                cold([this, &lanes, &stored, i, updating, single, index = m_index] {
                    m_index = index;
                    bind(lanes);
                    single(fpr(i.frt));
                    store(4, {}, true);
                    addImm12(false, 1, 1, 4);
                    single(ps1(i.frt));
                    store(4, updating ? std::function<void()>{[this, i] {
                              subImm12(false, 2, 1, 4);
                              storeGpr(2, i.ra);
                          }}
                                      : std::function<void()>{});
                    subImm12(false, 1, 1, 4);
                    b(stored);
                });
            }
        }
        rejoin(done);
        cold([this, &integer, &done, instr = m_current, pc = m_pc, index = m_index] {
            bind(integer);
            calloutCall(instr, pc, index);
            reload(done);
            b(done);
        });
    }
} // namespace Core::Jit::Arm64
