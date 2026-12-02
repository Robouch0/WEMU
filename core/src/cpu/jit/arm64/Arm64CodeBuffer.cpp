/*
** EPITECH PROJECT, 2026
** core
** File description:
** Arm64CodeBuffer -- executable memory for the AArch64 recompiler (macOS)
*/

#include "Arm64CodeBuffer.hpp"

#include <initializer_list>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

namespace Core::Jit::Arm64 {
    namespace {
        constexpr std::intptr_t kBranchReach = std::intptr_t{128} << 20;

        void *map(const std::size_t bytes, void *hint) noexcept
        {
            void *p = mmap(hint, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
            return p == MAP_FAILED ? nullptr : p;
        }

        bool reaches(const void *from, const std::size_t bytes, const void *to) noexcept
        {
            const auto lo = reinterpret_cast<std::intptr_t>(from);
            const auto target = reinterpret_cast<std::intptr_t>(to);
            return target - lo < kBranchReach && lo + static_cast<std::intptr_t>(bytes) - target < kBranchReach;
        }
    } // namespace

    CodeBuffer::CodeBuffer(const std::size_t bytes, const void *near) noexcept : m_bytes(bytes)
    {
        // Try a few hints around `near` (the host's code) so host helpers are BL-reachable;
        // anywhere will do otherwise, as calls then load the address.
        const auto anchor = reinterpret_cast<std::uintptr_t>(near) & ~std::uintptr_t{0x3FFF};
        for (const std::intptr_t delta: {std::intptr_t{32} << 20, std::intptr_t{8} << 20, -(std::intptr_t{160} << 20)}) {
            auto *hint = reinterpret_cast<void *>(anchor + static_cast<std::uintptr_t>(delta)); // NOLINT(performance-no-int-to-ptr)
            void *p = map(bytes, hint);
            if (!p)
                continue;
            if (reaches(p, bytes, near)) {
                m_base = static_cast<std::uint8_t *>(p);
                return;
            }
            munmap(p, bytes);
        }
        m_base = static_cast<std::uint8_t *>(map(bytes, nullptr));
    }

    CodeBuffer::~CodeBuffer()
    {
        if (m_base)
            munmap(m_base, m_bytes);
    }

    void CodeBuffer::writable() noexcept { pthread_jit_write_protect_np(0); }

    void CodeBuffer::executable(const std::uint8_t *begin, const std::size_t bytes) noexcept
    {
        pthread_jit_write_protect_np(1);
        sys_icache_invalidate(const_cast<std::uint8_t *>(begin), bytes);
    }
} // namespace Core::Jit::Arm64
