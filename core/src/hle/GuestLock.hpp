/*
** EPITECH PROJECT, 2026
** core
** File description:
** GuestLock -- what the emulated cores take around everything they share
*/

#pragma once

#include <atomic>
#include <cstdint>

#if defined(__x86_64__) || defined(__i386__)
    #include <immintrin.h>
#endif

namespace Core {
    inline void relaxHostCpu() noexcept
    {
#if defined(__x86_64__) || defined(__i386__)
        _mm_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("isb");
#endif
    }

    // With one host thread per emulated core (WEMU_PARALLEL_CORES), guest code runs without any lock
    // and HLE calls, the scheduler and the services run under this one: they stay atomic towards each
    // other, as they are when one host thread runs every core. Held for well under a microsecond most
    // of the time, so waiting starts by spinning.
    class GuestLock {
        public:
            void lock() noexcept
            {
                std::uint32_t expected = Free;
                if (!m_state.compare_exchange_strong(expected, Held, std::memory_order_acquire, std::memory_order_relaxed))
                    lockContended();
            }
            void unlock() noexcept
            {
                if (m_state.exchange(Free, std::memory_order_release) == Waited)
                    m_state.notify_one();
            }

        private:
            enum : std::uint32_t { Free, Held, Waited };
            [[gnu::noinline]] void lockContended() noexcept
            {
                for (int i = 0; i < 400; ++i) {
                    relaxHostCpu();
                    std::uint32_t expected = Free;
                    if (m_state.load(std::memory_order_relaxed) == Free &&
                        m_state.compare_exchange_weak(expected, Held, std::memory_order_acquire, std::memory_order_relaxed))
                        return;
                }
                while (m_state.exchange(Waited, std::memory_order_acquire) != Free)
                    m_state.wait(Waited, std::memory_order_relaxed);
            }
            alignas(128) std::atomic<std::uint32_t> m_state{Free}; // alone on its cache line
    };
} // namespace Core
