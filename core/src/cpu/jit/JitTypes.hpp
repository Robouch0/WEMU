/*
** EPITECH PROJECT, 2026
** core
** File description:
** JitTypes -- types shared by the host recompilers and their call-outs
*/

#pragma once

#include <atomic>
#include <cstdint>

#include "cpu/types/InstructionID.hpp"

namespace Core::Jit {
    // Why generated code returned to the interpreter loop. Call-outs return Continue (zero) to let
    // the block go on; the other values are shared with the emitted exit stubs.
    enum class ExitReason : std::uint32_t {
        Continue = 0,
        Budget, // the next block would start at or after the service tick: m_pc = pc
        LookupMiss, // no compiled block at pc (not compiled yet, hook, sentinel, ...): m_pc = pc
        Done, // the block left early (code write, HLE) or hit the spin threshold: m_pc = pc, note it
        Fatal, // a guest exception killed the thread or stopped the interpreter; m_pc already moved
        Rethrow, // a host exception must leave the interpreter
        Suffix, // the interpreter finishes the block from instruction `index`: m_pc = pc
    };

    // State shared with generated code, which keeps its address in a register. Standard layout: emitted
    // code addresses the fields with offsetof.
    struct Context {
            std::uint64_t retired{}; // kept in a register while generated code runs
            std::uint64_t retireLimit{};
            std::uint64_t spinDeadline{~std::uint64_t{0}}; // last store's retired count + the spin threshold
            std::uint8_t *gprBase{}; // &Interpreter::m_gpr[0]
            std::uint8_t *ramBias{}; // host address of guest address 0 in main RAM
            const void *slowPages{}; // Memory's slow-page bitmap
            std::uint8_t *stackHost{}; // host address of Memory::STACK_BASE
            std::uint8_t *lockedCache{}; // host address of core 0's locked cache; the others follow
            const std::atomic<std::uint64_t> *codePages{}; // Memory's decoded-code page bits
            std::atomic<std::uint32_t> *pageWrites{}; // Memory's per-page write counters
            std::uint8_t *overlayArena{}; // host address of Memory::OVERLAY_ARENA_BASE, or null (AArch64)
            std::atomic<std::uint32_t> *overlayWrites{}; // write counters of its 4 KiB pages
            const void *loadPages{}, *storePages{}; // Memory's direct pages (AArch64)
            std::uint64_t scratch{}; // spill slot of slow paths
            ExitReason reason{};
            std::uint32_t exitPc{};
            std::uint32_t blockPc{};
            std::uint32_t index{};
            std::uint32_t blockStores{};
    };

    struct GuestInstruction {
            std::uint32_t raw;
            InstructionID id;
    };

} // namespace Core::Jit
