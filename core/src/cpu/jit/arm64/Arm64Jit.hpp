/*
** EPITECH PROJECT, 2026
** core
** File description:
** Arm64Jit -- PowerPC to AArch64 block recompiler (macOS on Apple Silicon)
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "cpu/jit/JitTypes.hpp"

namespace Core {
    class Interpreter;
}

namespace Core::Jit {
    // Compiles the interpreter's decoded blocks to AArch64 and runs them chained, returning to the
    // interpreter loop only for what it has to handle (service ticks, hooks, sentinels, HLE, code
    // writes, faults). Guest state stays in the Interpreter. Single emulation thread.
    class Arm64Jit {
        public:
            struct Exit {
                    ExitReason reason;
                    std::uint32_t pc; // memory-relative, see ExitReason
                    std::uint32_t blockPc; // Suffix: block start
                    std::uint32_t index; // Suffix: first instruction left to the interpreter
                    bool stores; // Done, Fatal and Suffix: the exited block may write memory
            };
            struct Stats {
                    std::uint64_t compiled{}, flushes{}, revalidated{}, recompiled{}, generations{}, entries{}, links{};
                    std::uint64_t instructions{}, callouts{}; // compiled, and how many of them call out
                    std::uint64_t exits[8]{};
                    std::uint64_t compileNanoseconds{}, codeBytes{};
            };

            // Null when the host lacks LSE atomics or MAP_JIT memory cannot be mapped.
            // `profile` counts block executions for report().
            static std::unique_ptr<Arm64Jit> create(Interpreter &cpu, bool profile = false);
            ~Arm64Jit();
            Arm64Jit(const Arm64Jit &) = delete;
            Arm64Jit &operator=(const Arm64Jit &) = delete;

            // Spin-yield: a block without stores leaves once this many instructions retired since
            // the last block with stores.
            void setSpinThreshold(std::uint64_t instructions);
            // Called before entering: after a code write every block is unlinked and revalidated by
            // prepare() before it runs again; a different hook count drops all code.
            void sync(std::uint64_t codeEpoch, std::size_t hookCount);
            // True when a compiled block for pc exists with the words now in memory; it is then the
            // target of the next run().
            bool prepare(std::uint32_t pc);
            bool compile(std::uint32_t pc, std::span<const GuestInstruction> instrs, bool stores);
            // Lets generated code reach the HLE hook at pc without leaving.
            void installHook(std::uint32_t pc);
            // Runs from the interpreter's m_pc until an exit. Rethrows parked host exceptions.
            Exit run(std::uint64_t &retired, std::uint64_t retireLimit, std::uint64_t &lastStoreRetired);
            void flush();

            [[nodiscard]] const Stats &stats() const noexcept;
            // WEMU_JIT_PROFILE: logs and resets the per-interval counters.
            void report();

        private:
            struct Impl;
            explicit Arm64Jit(std::unique_ptr<Impl> impl);
            std::unique_ptr<Impl> m_impl;
    };
} // namespace Core::Jit
