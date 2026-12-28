/*
** EPITECH PROJECT, 2026
** core
** File description:
** Arm64Emitter -- AArch64 code generation for one PowerPC block (internal to the recompiler)
*/

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <initializer_list>
#include <optional>
#include <span>
#include <vector>

#include "cpu/jit/JitTypes.hpp"
#include "cpu/jit/arm64/A64Assembler.hpp"
#include "cpu/types/EncodedInstruction.hpp"

namespace Core::Jit::Arm64 {
    constexpr std::uint32_t kInstructionBytes = 4;
    constexpr unsigned kTableBits = 20;
    constexpr std::uint32_t kTableMask = (1u << kTableBits) - 1;

    // pc -> code cache probed by the lookup stub. Empty slots hold an unaligned pc and the miss
    // stub, so even a stray match exits cleanly.
    struct TableEntry {
            std::uint32_t pc;
            std::uint32_t reserved;
            const void *code;
    };
    static_assert(sizeof(TableEntry) == 16, "the lookup scales the slot index by 16");
    constexpr std::uint32_t kEmptyPc = ~0u;

    struct BlockSlot {
            std::uint64_t executions;
    };

    // A direct B to the block at `target`, patched once that block is compiled. `fallback` reaches
    // it through the lookup table.
    struct Link {
            std::uint32_t target;
            std::uint8_t *jump;
            const std::uint8_t *fallback;
    };

    // Shared code at the start of the buffer, kept across flushes.
    struct Stubs {
            void (*enter)(Context *, std::uint32_t){};
            const std::uint8_t *lookup{}, *exit{}, *miss{}, *calloutExit{}, *spinExit{}, *hook{}, *budgetExit{};
            // Exits around one instruction: w0 = its index, w1 = block pc, w2 = instruction count | stores << 15.
            const std::uint8_t *exitBefore{}, *exitAfter{};
            // Accesses outside plain main RAM, reached by BL with the EA in w1, which they keep. Loads
            // (by width, then 16-bit sign-extended) leave the value in x0 and EQ, or NE when unmapped.
            // Stores take x0 and leave EQ, or NE with storeSlow's status in w0.
            std::array<const std::uint8_t *, 5> load{};
            std::array<const std::uint8_t *, 4> store{};
    };

    // Displacements of the guest state from the State register (&Interpreter::m_gpr[0] - bias, so the
    // FPRs are 8-byte aligned from it), and the guest memory map.
    struct GuestLayout {
            std::int32_t gpr{}, cpu{}, pc{}, nextPc{}, cr{}, xer{}, lr{}, ctr{}, fpr{}, ps1{}, gqr{}, fpscr{};
            std::uint32_t ramBytes{};
            const TableEntry *table{};
            const void *memory{}; // Core::Memory, for slow-path helpers
            bool profile{};
            bool parallel{}; // other cores run on other host threads: barriers matter
            bool overlayArena{}; // Context::overlayArena is mapped
            std::uint64_t spinThreshold{~std::uint64_t{0}}; // ~0: spin-yield disabled
            std::uint32_t nativeMask{~0u}; // Family bits allowed to compile natively (WEMU_JIT_CALLOUT)
    };

    enum Family : std::uint32_t {
        FamilyInteger = 1u << 0,
        FamilyCompare = 1u << 1,
        FamilyLoad = 1u << 2,
        FamilyStore = 1u << 3,
        FamilyBranch = 1u << 4,
        FamilySystem = 1u << 5,
        FamilyFloat = 1u << 6,
        FamilyPaired = 1u << 7,
    };

    // Register assignment while generated code runs (all callee-saved, kept across host calls):
    //   x19 guest state (m_gpr - bias) x20 host address of main RAM   x21 retired - slice limit
    //   x22 Memory's direct pages for stores           x25 those for loads
    //   x23 Context*    x24 lookup table
    //   x26 Memory::ApplicationCode                    x27 main RAM bytes - 8   x28 saved EA
    // w9 caches CR and w10-w15, w17 guest GPRs within a block (see GuestCache); w0-w8 and w16 are
    // scratch. x18 is reserved by the platform and never touched.
    namespace Reg {
        constexpr A64::Reg State = 19, Ram = 20, Retired = 21, StorePages = 22, Ctx = 23, Table = 24, LoadPages = 25, App = 26, RamLimit = 27,
                           SavedEa = 28, Cr = 9, Tmp = 16;
    }

    // Guest registers a block holds in host registers. Writes also go to the guest state at once, so
    // memory is always current: exits store nothing and a host call only needs reload().
    struct GuestCache {
            static constexpr std::array<A64::Reg, 7> hosts{10, 11, 12, 13, 14, 15, 17};
            static constexpr std::uint8_t none = 0xFF;
            std::array<std::uint8_t, hosts.size()> gprs{none, none, none, none, none, none, none};
            std::array<std::uint32_t, hosts.size()> used{}; // for least-recently-used replacement
            bool cr{}; // Reg::Cr holds CR
    };

    class Emitter : public A64::Assembler {
        public:
            Emitter(std::uint8_t *at, std::size_t capacity, const GuestLayout &layout, const Stubs &stubs);

            void emitStubs(Stubs &stubs, const TableEntry *table);
            void emitBlock(std::uint32_t pc, std::span<const GuestInstruction> instrs, bool stores, BlockSlot *slot);

            [[nodiscard]] std::vector<Link> links() const;
            [[nodiscard]] std::uint32_t callouts() const { return m_callouts; }
            [[nodiscard]] const std::vector<std::size_t> &instructionOffsets() const { return m_instructionOffsets; }
            [[nodiscard]] std::size_t coldOffset() const { return m_coldOffset; }

        private:
            using Access = std::function<void(A64::Reg base, A64::Reg index)>;

            bool emitInteger(const EncodedInstruction &i, InstructionID id);
            bool emitSystem(const EncodedInstruction &i, InstructionID id);
            bool emitMemory(const EncodedInstruction &i, InstructionID id);
            bool emitBranch(const EncodedInstruction &i, InstructionID id);
            bool emitFloat(const EncodedInstruction &i, InstructionID id);
            bool emitFloatMemory(const EncodedInstruction &i, InstructionID id);
            bool emitPaired(const EncodedInstruction &i, InstructionID id);
            // Float helpers (FPR lanes as doubles, d0-d7 scratch).
            void loadFpr(A64::Reg d, std::int32_t offset);
            void storeFpr(A64::Reg d, std::int32_t offset);
            void loadBits(A64::Reg x, std::int32_t offset);
            void storeBits(A64::Reg x, std::int32_t offset);
            [[nodiscard]] std::int32_t fpr(unsigned r) const { return m_layout.fpr + static_cast<std::int32_t>(r * 8); }
            [[nodiscard]] std::int32_t ps1(unsigned r) const { return m_layout.ps1 + static_cast<std::int32_t>(r * 8); }
            void arithmetic(InstructionID id, std::int32_t a, std::int32_t b, std::int32_t c); // d0 = result
            void roundToSingle(A64::Reg d);
            void recordCr1(const EncodedInstruction &i);
            A64::Assembler::Label &guardNaN(std::initializer_list<A64::Reg> results);
            void compareFloat(std::int32_t a, std::int32_t b, unsigned field, bool ordered);
            void quantized(const EncodedInstruction &i, InstructionID id);
            void calloutCall(const GuestInstruction &instr, std::uint32_t pc, std::uint32_t index);

            // Guest state.
            void loadGpr(A64::Reg w, unsigned r); // copies the guest register to w
            void storeGpr(A64::Reg w, unsigned r);
            A64::Reg useGpr(unsigned r); // the host register that caches it, read-only for the caller
            A64::Reg defGpr(unsigned r); // the host register to compute its new value in, before commitGpr
            void commitGpr(unsigned r);
            void loadGprMemory(A64::Reg w, unsigned r) { ldrOffset(2, w, Reg::State, m_layout.gpr + static_cast<std::int32_t>(r * 4)); }
            void storeGprMemory(A64::Reg w, unsigned r) { strOffset(2, w, Reg::State, m_layout.gpr + static_cast<std::int32_t>(r * 4)); }
            void forgetGpr(unsigned r);
            void loadCr(); // to Reg::Cr
            void storeCr(); // from Reg::Cr
            // Binds a label that out-of-line code reaches after a host call; that code restores the
            // cached registers with reload().
            void rejoin(A64::Assembler::Label &label);
            void reload(const A64::Assembler::Label &label);
            void loadField(A64::Reg w, std::int32_t offset);
            void storeField(A64::Reg w, std::int32_t offset);
            void storeContext(A64::Reg w, std::size_t offset) { strOffset(2, w, Reg::Ctx, static_cast<std::int64_t>(offset)); }
            void storeContext(std::size_t offset, std::uint32_t value);

            // Constants and immediates (w16 holds constants that have no immediate form).
            void addConst(A64::Reg rd, A64::Reg rn, std::uint32_t value);
            void addSigned64(A64::Reg xd, A64::Reg xn, std::int64_t value);
            void logicConst(char op, A64::Reg rd, A64::Reg rn, std::uint32_t value); // '&', '|', '^'
            void cmpConst(A64::Reg rn, std::uint32_t value);

            void recordCr0(A64::Reg value = 0); // CR0 from a result and XER[SO]; clobbers w1, w2
            void setCrField(unsigned field, A64::Reg value); // also leaves CR in w9
            void setCarry(A64::Cond c); // XER[CA] = host condition; clobbers w1, w2
            void loadCarry(); // host C = XER[CA]; clobbers w2, w3

            // EA in w1, kept across every path. Loads leave the value in w0.
            void effectiveAddress(const EncodedInstruction &i, bool indexed, bool update);
            [[nodiscard]] Access loadAccess(unsigned bytes, bool signExtend);
            [[nodiscard]] Access storeAccess(unsigned bytes);
            void emitLoadStub(unsigned bytes, bool signExtend);
            void emitStoreStub(unsigned bytes);
            void enterHelper(); // saves LR and the registers GuestCache uses around a stub's host call
            void leaveHelper();
            void load(unsigned bytes, bool signExtend);
            void store(unsigned bytes, const std::function<void()> &tail = {}, bool replayOnCodeWrite = false);
            void multiple(const EncodedInstruction &i, bool isStore);
            void directPage(A64::Reg pages, A64::Assembler::Label &miss); // x3 = host address - EA; clobbers nothing else
            void stackCheck(unsigned bytes, A64::Assembler::Label &miss, const Access &access); // w3 = stack offset
            void lockedCache(unsigned bytes, A64::Assembler::Label &miss, const Access &access);
            void overlayArena(unsigned bytes, A64::Assembler::Label &miss, const Access &access);

            void spinCheck(std::optional<std::uint32_t> target);
            void exitTo(std::uint32_t target);
            void exitIndirect(); // next pc in w0
            void branchFar(A64::Cond c, const void *target); // conditional branch to a stub
            void callHost(const void *fn);

            void leave(unsigned index, bool after); // to the interpreter, before or after an instruction
            A64::Assembler::Label &newLabel() { return m_labels.emplace_back(); }
            void cold(std::function<void()> code) { m_cold.push_back(std::move(code)); }

            const GuestLayout &m_layout;
            const Stubs &m_stubs;
            std::deque<A64::Assembler::Label> m_labels;
            std::deque<std::function<void()>> m_cold;
            struct PendingLink {
                    std::uint32_t target;
                    const A64::Assembler::Label *jump, *fallback;
            };
            std::vector<PendingLink> m_pendingLinks;
            std::array<A64::Assembler::Label *, 2> m_leave{}; // leave()'s code shared by the block: before, after
            std::vector<std::size_t> m_instructionOffsets;
            std::size_t m_coldOffset{};
            std::uint32_t m_blockPc{}, m_pc{}, m_index{}, m_count{}, m_callouts{};
            GuestInstruction m_current{};
            GuestCache m_cache;
            std::uint32_t m_cacheClock{};
            bool m_outOfLine{}; // emitting out-of-line code, which does not follow the cache
            std::vector<std::pair<const A64::Assembler::Label *, GuestCache>> m_rejoins;
            // The host flags still hold the comparison that set this CR field (until the next instruction).
            struct FlagsField {
                    unsigned field{8};
                    bool isSigned{};
            };
            FlagsField m_flagsSet, m_flagsLive;
            bool m_stores{};
            bool m_stackBased{};
    };
} // namespace Core::Jit::Arm64
