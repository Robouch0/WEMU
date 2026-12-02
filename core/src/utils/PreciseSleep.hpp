#pragma once

#include <chrono>
#include <thread>

#ifdef __APPLE__
    #include <cstdint>
    #include <sys/event.h>
    #include <unistd.h>
#endif

namespace Utils {
    // Sleeps for `duration` without the timer slack the host would add for a throughput thread.
    //
    // macOS gives ordinary threads a timer leeway of about a quarter of the interval (a 6.9 ms
    // sleep returns ~1.7 ms late), which made a 60 Hz frame budget last ~18.5 ms. A one-shot
    // kqueue timer marked NOTE_CRITICAL is exempt from that coalescing; it still blocks, so no
    // CPU time is spent spinning. Elsewhere this is std::this_thread::sleep_for.
    template<class Rep, class Period>
    void preciseSleepFor(const std::chrono::duration<Rep, Period> &duration)
    {
#ifdef __APPLE__
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
        if (ns <= 0)
            return;
        static thread_local const int queue = kqueue();
        if (queue >= 0) {
            struct kevent change;
            EV_SET(&change, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS | NOTE_CRITICAL, static_cast<std::intptr_t>(ns), nullptr);
            struct kevent fired;
            if (kevent(queue, &change, 1, &fired, 1, nullptr) == 1)
                return;
        }
        std::this_thread::sleep_for(duration); // no kqueue: the plain sleep
#else
        std::this_thread::sleep_for(duration);
#endif
    }
} // namespace Utils
