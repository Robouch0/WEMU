#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace Core::Gfx {

    // Threads that run jobs in the order they were pushed, while the caller goes on. A job must own
    // everything it uses and report its own errors.
    class BackgroundWorkers {
        public:
            explicit BackgroundWorkers(unsigned count);
            // Drops the jobs that have not started and waits for the others.
            ~BackgroundWorkers();
            BackgroundWorkers(const BackgroundWorkers &) = delete;
            BackgroundWorkers &operator=(const BackgroundWorkers &) = delete;
            void push(std::function<void()> job);
            [[nodiscard]] unsigned count() const noexcept { return unsigned(m_threads.size()); }

        private:
            void work();
            std::mutex m_mutex;
            std::condition_variable m_ready;
            std::deque<std::function<void()>> m_jobs;
            std::vector<std::thread> m_threads;
            bool m_stop{};
    };

} // namespace Core::Gfx
