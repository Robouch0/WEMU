/*
** EPITECH PROJECT, 2026
** core
** File description:
** HostJit -- the block recompiler for the host CPU, when the build has one
*/

#pragma once

// One interface, one implementation per host: x86-64 on Linux (WEMU_HAS_X64_JIT), AArch64 on
// macOS / Apple Silicon (WEMU_HAS_ARM64_JIT). The build defines at most one of them.
#if defined(WEMU_HAS_X64_JIT)
    #include "cpu/jit/X64Jit.hpp"
    #define WEMU_HAS_HOST_JIT 1
namespace Core::Jit {
    using HostJit = X64Jit;
    inline constexpr const char *kHostJitName = "X64JIT";
    inline constexpr const char *kHostJitEnv = "WEMU_X64_JIT";
} // namespace Core::Jit
#elif defined(WEMU_HAS_ARM64_JIT)
    #include "cpu/jit/arm64/Arm64Jit.hpp"
    #define WEMU_HAS_HOST_JIT 1
namespace Core::Jit {
    using HostJit = Arm64Jit;
    inline constexpr const char *kHostJitName = "ARM64JIT";
    inline constexpr const char *kHostJitEnv = "WEMU_ARM64_JIT";
} // namespace Core::Jit
#endif
