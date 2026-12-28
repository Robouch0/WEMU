/*
** EPITECH PROJECT, 2026
** core
** File description:
** A64Assembler -- minimal AArch64 instruction encoder for the PowerPC recompiler
*/

#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <stdexcept>
#include <vector>

namespace Core::Jit::A64 {
    // Register numbers. 31 is the zero register or the stack pointer depending on the instruction.
    using Reg = unsigned;
    constexpr Reg ZR = 31, SP = 31;
    constexpr Reg X16 = 16, X17 = 17, FP = 29, LR = 30;

    enum Cond : unsigned { EQ = 0, NE, HS, LO, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE, AL };
    constexpr Cond invert(const Cond c) { return static_cast<Cond>(c ^ 1); }

    enum class Shift : unsigned { LSL = 0, LSR = 1, ASR = 2, ROR = 3 };

    // Fails with std::length_error when the buffer is full, std::logic_error on an encoding bug.
    struct Error : std::runtime_error {
            using std::runtime_error::runtime_error;
    };

    // AArch64 logical (bitmask) immediate: N:immr:imms, or false when `value` has no encoding.
    inline bool logicalImmediate(std::uint64_t value, const unsigned width, std::uint32_t &encoding)
    {
        if (width == 32) {
            value &= 0xFFFFFFFFull;
            if (value == 0 || value == 0xFFFFFFFFull)
                return false;
            value |= value << 32;
        } else if (value == 0 || value == ~0ull) {
            return false;
        }
        const auto isMask = [](std::uint64_t v) { return v && ((v + 1) & v) == 0; };
        const auto isShiftedMask = [&](std::uint64_t v) { return v && isMask((v - 1) | v); };
        unsigned size = 64;
        do {
            size /= 2;
            const std::uint64_t mask = (std::uint64_t{1} << size) - 1;
            if ((value & mask) != ((value >> size) & mask)) {
                size *= 2;
                break;
            }
        } while (size > 2);
        const std::uint64_t mask = ~std::uint64_t{0} >> (64 - size);
        value &= mask;
        unsigned rotation, ones;
        if (isShiftedMask(value)) {
            rotation = static_cast<unsigned>(std::countr_zero(value));
            ones = static_cast<unsigned>(std::countr_one(value >> rotation));
        } else {
            value |= ~mask;
            if (!isShiftedMask(~value))
                return false;
            const auto leading = static_cast<unsigned>(std::countl_one(value));
            rotation = 64 - leading;
            ones = leading + static_cast<unsigned>(std::countr_one(value)) - (64 - size);
        }
        const unsigned immr = (size - rotation) & (size - 1);
        std::uint64_t nimms = ~std::uint64_t(size - 1) << 1;
        nimms |= ones - 1;
        const unsigned n = ((nimms >> 6) & 1) ^ 1;
        encoding = n << 12 | immr << 6 | static_cast<std::uint32_t>(nimms & 0x3F);
        return true;
    }

    class Assembler {
        public:
            // A branch target. Branches to an unbound label are fixed when it is bound.
            struct Label {
                    std::ptrdiff_t offset{-1};
                    struct Use {
                            std::size_t at;
                            unsigned kind; // 26: B/BL, 19: B.cond/CBZ, 14: TBZ
                    };
                    std::vector<Use> uses;
            };

            Assembler(std::uint8_t *at, const std::size_t capacity) : m_base(at), m_capacity(capacity) {}

            [[nodiscard]] std::size_t size() const noexcept { return m_size; }
            [[nodiscard]] std::uint8_t *base() const noexcept { return m_base; }
            [[nodiscard]] std::uint8_t *current() const noexcept { return m_base + m_size; }
            [[nodiscard]] const std::uint8_t *address(const Label &l) const { return m_base + l.offset; }

            void emit(const std::uint32_t word)
            {
                if (m_size + 4 > m_capacity)
                    throw Error("A64 code buffer full");
                std::memcpy(m_base + m_size, &word, 4);
                m_size += 4;
            }

            void bind(Label &l)
            {
                l.offset = static_cast<std::ptrdiff_t>(m_size);
                for (const auto &use: l.uses)
                    fix(use.at, use.kind, l.offset);
                l.uses.clear();
            }

            // --- Branches ---------------------------------------------------------------------
            void b(Label &l) { branch(0x14000000, l, 26); }
            void bl(Label &l) { branch(0x94000000, l, 26); }
            void b(const Cond c, Label &l) { branch(0x54000000 | c, l, 19); }
            void cbz(const bool x, const Reg rt, Label &l) { branch(0x34000000 | sf(x) | rt, l, 19); }
            void cbnz(const bool x, const Reg rt, Label &l) { branch(0x35000000 | sf(x) | rt, l, 19); }
            void tbz(const Reg rt, const unsigned bit, Label &l) { branch(0x36000000 | (bit >> 5) << 31 | (bit & 31) << 19 | rt, l, 14); }
            void tbnz(const Reg rt, const unsigned bit, Label &l) { branch(0x37000000 | (bit >> 5) << 31 | (bit & 31) << 19 | rt, l, 14); }
            // Unconditional branch to an absolute address within +-128 MiB.
            void b(const void *target) { emit(0x14000000 | imm26To(target)); }
            void br(const Reg rn) { emit(0xD61F0000 | rn << 5); }
            void blr(const Reg rn) { emit(0xD63F0000 | rn << 5); }
            void ret() { emit(0xD65F03C0); }
            [[nodiscard]] std::uint32_t imm26To(const void *target) const { return encodeB(current(), target); }
            // The word of `B target` placed at `at`.
            static std::uint32_t encodeB(const std::uint8_t *at, const void *target)
            {
                const auto delta = reinterpret_cast<std::intptr_t>(target) - reinterpret_cast<std::intptr_t>(at);
                if ((delta & 3) || delta < -(std::intptr_t{1} << 27) || delta >= (std::intptr_t{1} << 27))
                    throw Error("A64 branch out of range");
                return 0x14000000 | (static_cast<std::uint32_t>(delta >> 2) & 0x03FFFFFF);
            }

            // --- Moves ------------------------------------------------------------------------
            void movz(const bool x, const Reg rd, const std::uint32_t imm16, const unsigned hw = 0)
            {
                emit(0x52800000 | sf(x) | hw << 21 | (imm16 & 0xFFFF) << 5 | rd);
            }
            void movk(const bool x, const Reg rd, const std::uint32_t imm16, const unsigned hw = 0)
            {
                emit(0x72800000 | sf(x) | hw << 21 | (imm16 & 0xFFFF) << 5 | rd);
            }
            void movn(const bool x, const Reg rd, const std::uint32_t imm16, const unsigned hw = 0)
            {
                emit(0x12800000 | sf(x) | hw << 21 | (imm16 & 0xFFFF) << 5 | rd);
            }
            // Shortest sequence loading a 32-bit constant into Wd.
            void mov32(const Reg rd, const std::uint32_t value)
            {
                std::uint32_t enc;
                if ((value & 0xFFFF0000u) == 0) {
                    movz(false, rd, value);
                } else if ((value & 0xFFFF) == 0) {
                    movz(false, rd, value >> 16, 1);
                } else if ((~value & 0xFFFF0000u) == 0) {
                    movn(false, rd, ~value & 0xFFFF);
                } else if ((~value & 0xFFFF) == 0) {
                    movn(false, rd, (~value >> 16) & 0xFFFF, 1);
                } else if (logicalImmediate(value, 32, enc)) {
                    emit(0x32000000 | enc << 10 | ZR << 5 | rd); // orr wd, wzr, #imm
                } else {
                    movz(false, rd, value & 0xFFFF);
                    movk(false, rd, value >> 16, 1);
                }
            }
            void mov64(const Reg rd, const std::uint64_t value)
            {
                if (value >> 32 == 0) {
                    mov32(rd, static_cast<std::uint32_t>(value));
                    return;
                }
                bool first = true;
                for (unsigned hw = 0; hw < 4; ++hw) {
                    const auto part = static_cast<std::uint32_t>(value >> (hw * 16)) & 0xFFFF;
                    if (!part)
                        continue;
                    if (first)
                        movz(true, rd, part, hw);
                    else
                        movk(true, rd, part, hw);
                    first = false;
                }
            }
            void mov(const bool x, const Reg rd, const Reg rm) { orr(x, rd, ZR, rm); } // not for SP
            void movFromSp(const Reg rd) { addImm12(true, rd, SP, 0); }

            // --- Arithmetic -------------------------------------------------------------------
            // imm12, optionally shifted by 12. Rd/Rn 31 is SP for add/sub, ZR for the flag forms' Rd.
            void addImm12(const bool x, const Reg rd, const Reg rn, const std::uint32_t imm, const bool shift12 = false)
            {
                check(imm < 4096);
                emit(0x11000000 | sf(x) | (shift12 ? 1u << 22 : 0) | imm << 10 | rn << 5 | rd);
            }
            void subImm12(const bool x, const Reg rd, const Reg rn, const std::uint32_t imm, const bool shift12 = false)
            {
                check(imm < 4096);
                emit(0x51000000 | sf(x) | (shift12 ? 1u << 22 : 0) | imm << 10 | rn << 5 | rd);
            }
            void addsImm12(const bool x, const Reg rd, const Reg rn, const std::uint32_t imm)
            {
                check(imm < 4096);
                emit(0x31000000 | sf(x) | imm << 10 | rn << 5 | rd);
            }
            void subsImm12(const bool x, const Reg rd, const Reg rn, const std::uint32_t imm, const bool shift12 = false)
            {
                check(imm < 4096);
                emit(0x71000000 | sf(x) | (shift12 ? 1u << 22 : 0) | imm << 10 | rn << 5 | rd);
            }
            void cmpImm12(const bool x, const Reg rn, const std::uint32_t imm, const bool shift12 = false) { subsImm12(x, ZR, rn, imm, shift12); }
            void cmnImm12(const bool x, const Reg rn, const std::uint32_t imm) { addsImm12(x, ZR, rn, imm); }

            void add(const bool x, const Reg rd, const Reg rn, const Reg rm, const Shift s = Shift::LSL, const unsigned amount = 0)
            {
                emit(0x0B000000 | sf(x) | static_cast<unsigned>(s) << 22 | rm << 16 | amount << 10 | rn << 5 | rd);
            }
            void adds(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x2B000000 | sf(x) | rm << 16 | rn << 5 | rd); }
            void sub(const bool x, const Reg rd, const Reg rn, const Reg rm, const Shift s = Shift::LSL, const unsigned amount = 0)
            {
                emit(0x4B000000 | sf(x) | static_cast<unsigned>(s) << 22 | rm << 16 | amount << 10 | rn << 5 | rd);
            }
            void subs(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x6B000000 | sf(x) | rm << 16 | rn << 5 | rd); }
            void cmp(const bool x, const Reg rn, const Reg rm) { subs(x, ZR, rn, rm); }
            void neg(const bool x, const Reg rd, const Reg rm) { sub(x, rd, ZR, rm); }
            // Xd = Xn + UXTW(Wm) << amount.
            void addUxtw(const Reg rd, const Reg rn, const Reg rm, const unsigned amount = 0)
            {
                emit(0x8B200000 | rm << 16 | 0b010u << 13 | amount << 10 | rn << 5 | rd);
            }
            void adcs(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x3A000000 | sf(x) | rm << 16 | rn << 5 | rd); }
            void madd(const bool x, const Reg rd, const Reg rn, const Reg rm, const Reg ra)
            {
                emit(0x1B000000 | sf(x) | rm << 16 | ra << 10 | rn << 5 | rd);
            }
            void mul(const bool x, const Reg rd, const Reg rn, const Reg rm) { madd(x, rd, rn, rm, ZR); }
            void smull(const Reg rd, const Reg rn, const Reg rm) { emit(0x9B200000 | rm << 16 | ZR << 10 | rn << 5 | rd); }
            void umull(const Reg rd, const Reg rn, const Reg rm) { emit(0x9BA00000 | rm << 16 | ZR << 10 | rn << 5 | rd); }
            void sdiv(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x1AC00C00 | sf(x) | rm << 16 | rn << 5 | rd); }
            void udiv(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x1AC00800 | sf(x) | rm << 16 | rn << 5 | rd); }

            // --- Logic ------------------------------------------------------------------------
            void andr(const bool x, const Reg rd, const Reg rn, const Reg rm, const Shift s = Shift::LSL, const unsigned amount = 0)
            {
                emit(0x0A000000 | sf(x) | static_cast<unsigned>(s) << 22 | rm << 16 | amount << 10 | rn << 5 | rd);
            }
            void bic(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x0A200000 | sf(x) | rm << 16 | rn << 5 | rd); }
            void orr(const bool x, const Reg rd, const Reg rn, const Reg rm, const Shift s = Shift::LSL, const unsigned amount = 0)
            {
                emit(0x2A000000 | sf(x) | static_cast<unsigned>(s) << 22 | rm << 16 | amount << 10 | rn << 5 | rd);
            }
            void orn(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x2A200000 | sf(x) | rm << 16 | rn << 5 | rd); }
            void eor(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x4A000000 | sf(x) | rm << 16 | rn << 5 | rd); }
            void eon(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x4A200000 | sf(x) | rm << 16 | rn << 5 | rd); }
            void ands(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x6A000000 | sf(x) | rm << 16 | rn << 5 | rd); }
            void mvn(const bool x, const Reg rd, const Reg rm) { orn(x, rd, ZR, rm); }
            void tst(const bool x, const Reg rn, const Reg rm) { ands(x, ZR, rn, rm); }
            // Logical immediates; false when the value has no bitmask encoding.
            bool andImm(const bool x, const Reg rd, const Reg rn, const std::uint64_t v) { return logical(0x12000000, x, rd, rn, v); }
            bool orrImm(const bool x, const Reg rd, const Reg rn, const std::uint64_t v) { return logical(0x32000000, x, rd, rn, v); }
            bool eorImm(const bool x, const Reg rd, const Reg rn, const std::uint64_t v) { return logical(0x52000000, x, rd, rn, v); }
            bool andsImm(const bool x, const Reg rd, const Reg rn, const std::uint64_t v) { return logical(0x72000000, x, rd, rn, v); }
            bool tstImm(const bool x, const Reg rn, const std::uint64_t v) { return andsImm(x, ZR, rn, v); }

            // --- Shifts and bitfields ---------------------------------------------------------
            void ubfm(const bool x, const Reg rd, const Reg rn, const unsigned immr, const unsigned imms)
            {
                emit(0x53000000 | sf(x) | (x ? 1u << 22 : 0) | immr << 16 | imms << 10 | rn << 5 | rd);
            }
            void sbfm(const bool x, const Reg rd, const Reg rn, const unsigned immr, const unsigned imms)
            {
                emit(0x13000000 | sf(x) | (x ? 1u << 22 : 0) | immr << 16 | imms << 10 | rn << 5 | rd);
            }
            void bfm(const bool x, const Reg rd, const Reg rn, const unsigned immr, const unsigned imms)
            {
                emit(0x33000000 | sf(x) | (x ? 1u << 22 : 0) | immr << 16 | imms << 10 | rn << 5 | rd);
            }
            void lsl(const bool x, const Reg rd, const Reg rn, const unsigned s)
            {
                const unsigned w = x ? 64 : 32;
                ubfm(x, rd, rn, (w - s) % w, w - 1 - s);
            }
            void lsr(const bool x, const Reg rd, const Reg rn, const unsigned s) { ubfm(x, rd, rn, s, x ? 63 : 31); }
            void asr(const bool x, const Reg rd, const Reg rn, const unsigned s) { sbfm(x, rd, rn, s, x ? 63 : 31); }
            void ubfx(const bool x, const Reg rd, const Reg rn, const unsigned lsb, const unsigned width) { ubfm(x, rd, rn, lsb, lsb + width - 1); }
            void bfi(const bool x, const Reg rd, const Reg rn, const unsigned lsb, const unsigned width)
            {
                const unsigned w = x ? 64 : 32;
                bfm(x, rd, rn, (w - lsb) % w, width - 1);
            }
            void sxtb(const Reg rd, const Reg rn) { sbfm(false, rd, rn, 0, 7); }
            void sxth(const Reg rd, const Reg rn) { sbfm(false, rd, rn, 0, 15); }
            void uxth(const Reg rd, const Reg rn) { ubfm(false, rd, rn, 0, 15); }
            void ror(const bool x, const Reg rd, const Reg rn, const unsigned s)
            {
                emit(0x13800000 | sf(x) | (x ? 1u << 22 : 0) | rn << 16 | s << 10 | rn << 5 | rd); // extr
            }
            void lslv(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x1AC02000 | sf(x) | rm << 16 | rn << 5 | rd); }
            void lsrv(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x1AC02400 | sf(x) | rm << 16 | rn << 5 | rd); }
            void asrv(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x1AC02800 | sf(x) | rm << 16 | rn << 5 | rd); }
            void rorv(const bool x, const Reg rd, const Reg rn, const Reg rm) { emit(0x1AC02C00 | sf(x) | rm << 16 | rn << 5 | rd); }
            void clz(const bool x, const Reg rd, const Reg rn) { emit(0x5AC01000 | sf(x) | rn << 5 | rd); }
            void rev(const bool x, const Reg rd, const Reg rn) { emit((x ? 0xDAC00C00 : 0x5AC00800) | rn << 5 | rd); }
            void rev16(const Reg rd, const Reg rn) { emit(0x5AC00400 | rn << 5 | rd); }

            // --- Conditional select -----------------------------------------------------------
            void csel(const bool x, const Reg rd, const Reg rn, const Reg rm, const Cond c)
            {
                emit(0x1A800000 | sf(x) | rm << 16 | c << 12 | rn << 5 | rd);
            }
            void csinc(const bool x, const Reg rd, const Reg rn, const Reg rm, const Cond c)
            {
                emit(0x1A800400 | sf(x) | rm << 16 | c << 12 | rn << 5 | rd);
            }
            void cset(const bool x, const Reg rd, const Cond c) { csinc(x, rd, ZR, ZR, invert(c)); }

            // --- Loads and stores (size: 0 byte, 1 half, 2 word, 3 double word) ---------------
            // Unsigned scaled offset; false when it does not fit.
            bool ldrOffset(const unsigned size, const Reg rt, const Reg rn, const std::int64_t offset) { return memOffset(size, 1, rt, rn, offset); }
            bool strOffset(const unsigned size, const Reg rt, const Reg rn, const std::int64_t offset) { return memOffset(size, 0, rt, rn, offset); }
            bool ldrshOffset(const Reg rt, const Reg rn, const std::int64_t offset) { return memOffset(1, 3, rt, rn, offset); } // to W
            // Unscaled signed 9-bit offset.
            void ldur(const unsigned size, const Reg rt, const Reg rn, const std::int32_t offset) { unscaled(size, 1, rt, rn, offset); }
            void stur(const unsigned size, const Reg rt, const Reg rn, const std::int32_t offset) { unscaled(size, 0, rt, rn, offset); }
            // [Xn, Wm, UXTW] and [Xn, Xm].
            void ldrUxtw(const unsigned size, const Reg rt, const Reg rn, const Reg rm) { regOffset(size, 1, rt, rn, rm, 0b010); }
            void strUxtw(const unsigned size, const Reg rt, const Reg rn, const Reg rm) { regOffset(size, 0, rt, rn, rm, 0b010); }
            void ldrX(const unsigned size, const Reg rt, const Reg rn, const Reg rm, const bool scaled = false)
            {
                regOffset(size, 1, rt, rn, rm, 0b011, scaled);
            }
            void strX(const unsigned size, const Reg rt, const Reg rn, const Reg rm, const bool scaled = false)
            {
                regOffset(size, 0, rt, rn, rm, 0b011, scaled);
            }
            // Pairs of X registers: pre-index store, post-index load, signed offset (multiple of 8).
            void stpPre(const Reg a, const Reg b2, const Reg rn, const std::int32_t offset) { pair(0xA9800000, a, b2, rn, offset); }
            void ldpPost(const Reg a, const Reg b2, const Reg rn, const std::int32_t offset) { pair(0xA8C00000, a, b2, rn, offset); }
            void stp(const Reg a, const Reg b2, const Reg rn, const std::int32_t offset) { pair(0xA9000000, a, b2, rn, offset); }
            void ldp(const Reg a, const Reg b2, const Reg rn, const std::int32_t offset) { pair(0xA9400000, a, b2, rn, offset); }
            void dmbIsh() { emit(0xD5033BBF); }
            // Atomic add with acquire-release ordering (ARMv8.1 LSE): [Xn] += Ws, old value in Wt.
            void ldaddal(const Reg rs, const Reg rt, const Reg rn) { emit(0xB8E00000 | rs << 16 | rn << 5 | rt); }

            // --- Floating point / SIMD scalars ------------------------------------------------
            bool ldrDOffset(const Reg dt, const Reg rn, const std::int64_t offset) { return fpOffset(3, 1, dt, rn, offset); }
            bool strDOffset(const Reg dt, const Reg rn, const std::int64_t offset) { return fpOffset(3, 0, dt, rn, offset); }
            void fmovSFromW(const Reg sd, const Reg wn) { emit(0x1E270000 | wn << 5 | sd); }
            void fmovWFromS(const Reg wd, const Reg sn) { emit(0x1E260000 | sn << 5 | wd); }
            void fmovDFromX(const Reg dd, const Reg xn) { emit(0x9E670000 | xn << 5 | dd); }
            void fmovXFromD(const Reg xd, const Reg dn) { emit(0x9E660000 | dn << 5 | xd); }
            void fcvtDFromS(const Reg dd, const Reg sn) { emit(0x1E22C000 | sn << 5 | dd); }
            void fcvtSFromD(const Reg sd, const Reg dn) { emit(0x1E624000 | dn << 5 | sd); }

            // Double-precision arithmetic, compares and conversions.
            void faddD(const Reg d, const Reg n, const Reg m) { emit(0x1E602800 | m << 16 | n << 5 | d); }
            void fsubD(const Reg d, const Reg n, const Reg m) { emit(0x1E603800 | m << 16 | n << 5 | d); }
            void fmulD(const Reg d, const Reg n, const Reg m) { emit(0x1E600800 | m << 16 | n << 5 | d); }
            void fdivD(const Reg d, const Reg n, const Reg m) { emit(0x1E601800 | m << 16 | n << 5 | d); }
            void fsqrtD(const Reg d, const Reg n) { emit(0x1E61C000 | n << 5 | d); }
            void fnegD(const Reg d, const Reg n) { emit(0x1E614000 | n << 5 | d); }
            void fmaddD(const Reg d, const Reg n, const Reg m, const Reg a) { emit(0x1F400000 | m << 16 | a << 10 | n << 5 | d); } // a + n * m
            void fcmpD(const Reg n, const Reg m) { emit(0x1E602000 | m << 16 | n << 5); }
            void fcmpZeroD(const Reg n) { emit(0x1E602008 | n << 5); }
            void frintiD(const Reg d, const Reg n) { emit(0x1E67C000 | n << 5 | d); } // current rounding mode
            void fcvtzsWFromD(const Reg wd, const Reg dn) { emit(0x1E780000 | dn << 5 | wd); }
            void fmovDOne(const Reg d) { emit(0x1E6E1000 | d); } // fmov dd, #1.0

        private:
            static constexpr std::uint32_t sf(const bool x) { return x ? 0x80000000u : 0; }
            static void check(const bool ok)
            {
                if (!ok)
                    throw Error("A64 operand out of range");
            }
            void branch(const std::uint32_t word, Label &l, const unsigned kind)
            {
                const std::size_t at = m_size;
                emit(word);
                if (l.offset >= 0)
                    fix(at, kind, l.offset);
                else
                    l.uses.push_back({at, kind});
            }
            void fix(const std::size_t at, const unsigned kind, const std::ptrdiff_t target)
            {
                const std::ptrdiff_t delta = (target - static_cast<std::ptrdiff_t>(at)) >> 2;
                const std::ptrdiff_t limit = std::ptrdiff_t{1} << (kind - 1);
                if (delta < -limit || delta >= limit)
                    throw Error("A64 label out of range");
                std::uint32_t word;
                std::memcpy(&word, m_base + at, 4);
                const auto field = static_cast<std::uint32_t>(delta) & ((1u << kind) - 1);
                if (kind == 26)
                    word |= field;
                else if (kind == 19)
                    word |= field << 5;
                else
                    word |= field << 5;
                std::memcpy(m_base + at, &word, 4);
            }
            bool logical(const std::uint32_t op, const bool x, const Reg rd, const Reg rn, const std::uint64_t value)
            {
                std::uint32_t enc;
                if (!logicalImmediate(value, x ? 64 : 32, enc))
                    return false;
                if (!x && (enc >> 12))
                    return false; // N must be 0 for 32-bit forms
                emit(op | sf(x) | enc << 10 | rn << 5 | rd);
                return true;
            }
            bool memOffset(const unsigned size, const unsigned opc, const Reg rt, const Reg rn, const std::int64_t offset)
            {
                const std::int64_t scale = std::int64_t{1} << size;
                if (offset < 0 || offset % scale || offset / scale >= 4096)
                    return false;
                emit(size << 30 | 0x39000000 | opc << 22 | static_cast<std::uint32_t>(offset / scale) << 10 | rn << 5 | rt);
                return true;
            }
            bool fpOffset(const unsigned size, const unsigned opc, const Reg rt, const Reg rn, const std::int64_t offset)
            {
                const std::int64_t scale = std::int64_t{1} << size;
                if (offset < 0 || offset % scale || offset / scale >= 4096)
                    return false;
                emit(size << 30 | 0x3D000000 | opc << 22 | static_cast<std::uint32_t>(offset / scale) << 10 | rn << 5 | rt);
                return true;
            }
            void unscaled(const unsigned size, const unsigned opc, const Reg rt, const Reg rn, const std::int32_t offset)
            {
                check(offset >= -256 && offset < 256);
                emit(size << 30 | 0x38000000 | opc << 22 | (static_cast<std::uint32_t>(offset) & 0x1FF) << 12 | rn << 5 | rt);
            }
            void regOffset(const unsigned size, const unsigned opc, const Reg rt, const Reg rn, const Reg rm, const unsigned option,
                           const bool scaled = false)
            {
                emit(size << 30 | 0x38200800 | opc << 22 | rm << 16 | option << 13 | (scaled ? 1u << 12 : 0) | rn << 5 | rt);
            }
            void pair(const std::uint32_t op, const Reg a, const Reg b2, const Reg rn, const std::int32_t offset)
            {
                check(offset % 8 == 0 && offset >= -512 && offset < 512);
                emit(op | (static_cast<std::uint32_t>(offset / 8) & 0x7F) << 15 | b2 << 10 | rn << 5 | a);
            }

            std::uint8_t *m_base;
            std::size_t m_capacity;
            std::size_t m_size{};
    };
} // namespace Core::Jit::A64
