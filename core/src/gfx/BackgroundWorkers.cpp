#include "BackgroundWorkers.hpp"

#include <system_error>
#include <utility>

#if defined(__APPLE__)
#include <pthread.h>
#endif

namespace Core::Gfx {

    BackgroundWorkers::BackgroundWorkers(unsigned count)
    {
        try {
            for (unsigned i = 0; i < count; ++i)
                m_threads.emplace_back([this] { work(); });
        } catch (const std::system_error &) {
            // Fewer threads: the caller finishes what they did not start.
        }
    }

    BackgroundWorkers::~BackgroundWorkers()
    {
        {
            std::lock_guard lock(m_mutex);
            m_stop = true;
        }
        m_ready.notify_all();
        for (auto &thread: m_threads)
            thread.join();
    }

    void BackgroundWorkers::push(std::function<void()> job)
    {
        {
            std::lock_guard lock(m_mutex);
            m_jobs.push_back(std::move(job));
        }
        m_ready.notify_one();
    }

    void BackgroundWorkers::work()
    {
#if defined(__APPLE__)
        pthread_setname_np("wemu-streamout");
#endif
        std::unique_lock lock(m_mutex);
        for (;;) {
            m_ready.wait(lock, [&] { return m_stop || !m_jobs.empty(); });
            if (m_stop)
                return;
            auto job = std::move(m_jobs.front());
            m_jobs.pop_front();
            lock.unlock();
            job();
            job = {}; // what it owned goes before the lock is taken again
            lock.lock();
        }
    }

} // namespace Core::Gfx
