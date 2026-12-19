#include "cpu/memory/Memory.hpp"

#include <windows.h>

namespace Core {
    void Memory::WindowsRam::allocate(std::size_t bytes)
    {
        if (!bytes)
            return;
        auto *address = VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!address)
            throw std::bad_alloc();
        base.reset(static_cast<char *>(address));
        length = bytes;
    }

    void Memory::WindowsRam::Release::operator()(char *address) const noexcept
    {
        VirtualFree(address, 0, MEM_RELEASE);
    }
} // namespace Core
