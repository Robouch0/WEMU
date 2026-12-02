/*
** EPITECH PROJECT, 2026
** core
** File description:
** Arm64CodeBuffer -- executable memory for the AArch64 recompiler (macOS)
*/

#pragma once

#include <cstddef>
#include <cstdint>

namespace Core::Jit::Arm64 {
    // One MAP_JIT reservation for generated code. Apple Silicon switches such pages between
    // writable and executable per thread with pthread_jit_write_protect_np, a register write instead
    // of an mprotect system call and TLB shootdown, so compiling and linking blocks stays cheap.
    // The reservation is at most 128 MiB so every block reaches the stubs and every other block
    // with one B instruction, and is placed near `near` when possible so host calls use BL.
    class CodeBuffer {
        public:
            CodeBuffer(std::size_t bytes, const void *near) noexcept;
            ~CodeBuffer();
            CodeBuffer(const CodeBuffer &) = delete;
            CodeBuffer &operator=(const CodeBuffer &) = delete;

            [[nodiscard]] bool valid() const noexcept { return m_base != nullptr; }
            [[nodiscard]] std::uint8_t *code() const noexcept { return m_base; }
            [[nodiscard]] std::size_t bytes() const noexcept { return m_bytes; }

            // The calling thread may write the code (and not run it) until executable().
            static void writable() noexcept;
            // Back to executable; makes [begin, begin + bytes) visible to instruction fetch.
            static void executable(const std::uint8_t *begin, std::size_t bytes) noexcept;

        private:
            std::uint8_t *m_base{};
            std::size_t m_bytes{};
    };
} // namespace Core::Jit::Arm64
