/*
** EPITECH PROJECT, 2026
** core
** File description:
** CodeBuffer -- executable memory for the x86-64 recompiler
*/

#include "CodeBuffer.hpp"

#include <cstdlib>
#include <initializer_list>
#ifdef _WIN32
#include <windows.h>
#undef near
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace Core::Jit {
    namespace {
        std::size_t pageSize() noexcept
        {
#ifdef _WIN32
            SYSTEM_INFO info{};
            GetSystemInfo(&info);
            return info.dwPageSize;
#else
            static const auto size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
            return size;
#endif
        }

        // Tries reservations below and above `near`, within the +-2 GiB a rel32 call reaches, before
        // accepting any address.
        void *reserve(const std::size_t bytes, const void *near) noexcept
        {
            constexpr std::uintptr_t kStep = std::uintptr_t{1} << 28;
            const auto anchor = reinterpret_cast<std::uintptr_t>(near) & ~(kStep - 1);
            for (std::uintptr_t distance = kStep; near && distance + bytes + kStep < (std::uintptr_t{1} << 31); distance += kStep) {
                for (const auto hint: {anchor - distance - bytes, anchor + distance}) {
                    if (hint > anchor + distance || hint < kStep) // wrapped below zero
                        continue;
                    void *const address = reinterpret_cast<void *>(hint); // NOLINT(performance-no-int-to-ptr)
#ifdef _WIN32
                    if (void *at = VirtualAlloc(address, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
                        return at;
#else
                    void *at = mmap(address, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
                    if (at != MAP_FAILED)
                        return at;
#endif
                }
            }
#ifdef _WIN32
            return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
            void *at = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            return at == MAP_FAILED ? nullptr : at;
#endif
        }
    } // namespace

    CodeBuffer::CodeBuffer(const std::size_t codeBytes, const std::size_t dataBytes, const void *near) noexcept
    {
        const std::size_t page = pageSize();
        const std::size_t code = (codeBytes + page - 1) & ~(page - 1);
        const std::size_t data = (dataBytes + page - 1) & ~(page - 1);
        auto *base = static_cast<std::uint8_t *>(reserve(code + data, near));
        if (!base)
            return;
#ifdef _WIN32
        DWORD old;
        if (!VirtualProtect(base, code, PAGE_EXECUTE_READ, &old)) {
            VirtualFree(base, 0, MEM_RELEASE);
            return;
        }
#else
        // Read/write/execute code (WEMU_JIT_WX=1 or a host refusing it: W^X, switched per compile)
        // on huge pages: thousands of hot blocks span tens of megabytes, more than 4 KiB pages
        // keep in the TLB, and changing protections would split huge pages again.
        const char *wx = std::getenv("WEMU_JIT_WX");
        m_writeExecute = !(wx && wx[0] == '1') && mprotect(base, code, PROT_READ | PROT_WRITE | PROT_EXEC) == 0;
        if (m_writeExecute) {
            madvise(base, code, MADV_HUGEPAGE);
        } else if (mprotect(base, code, PROT_READ | PROT_EXEC) != 0) {
            munmap(base, code + data);
            return;
        }
        // The lookup table is probed on every register branch: huge pages keep it TLB-resident.
        madvise(base + code, data, MADV_HUGEPAGE);
#endif
        m_base = base;
        m_codeBytes = code;
        m_dataBytes = data;
    }

    CodeBuffer::~CodeBuffer()
    {
        if (m_base)
#ifdef _WIN32
            VirtualFree(m_base, 0, MEM_RELEASE);
#else
            munmap(m_base, m_codeBytes + m_dataBytes);
#endif
    }

    bool CodeBuffer::writable(const std::uint8_t *begin, const std::size_t bytes) noexcept
    {
#ifdef _WIN32
        DWORD old;
        return VirtualProtect(const_cast<std::uint8_t *>(begin), bytes, PAGE_READWRITE, &old);
#else
        if (m_writeExecute)
            return true;
        const std::size_t page = pageSize();
        const auto offset = reinterpret_cast<std::uintptr_t>(begin) & (page - 1);
        const std::size_t length = (offset + bytes + page - 1) & ~(page - 1);
        return mprotect(const_cast<std::uint8_t *>(begin) - offset, length, PROT_READ | PROT_WRITE) == 0;
#endif
    }

    bool CodeBuffer::executable(const std::uint8_t *begin, const std::size_t bytes) noexcept
    {
#ifdef _WIN32
        DWORD old;
        return VirtualProtect(const_cast<std::uint8_t *>(begin), bytes, PAGE_EXECUTE_READ, &old) &&
               FlushInstructionCache(GetCurrentProcess(), begin, bytes);
#else
        if (m_writeExecute)
            return true;
        const std::size_t page = pageSize();
        const auto offset = reinterpret_cast<std::uintptr_t>(begin) & (page - 1);
        const std::size_t length = (offset + bytes + page - 1) & ~(page - 1);
        return mprotect(const_cast<std::uint8_t *>(begin) - offset, length, PROT_READ | PROT_EXEC) == 0;
#endif
    }
} // namespace Core::Jit
