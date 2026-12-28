/*
** EPITECH PROJECT, 2026
** core
** File description:
** LagLog -- the pictures a session showed too late, and what the emulator was doing meanwhile
*/

#include "utils/LagLog.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <format>
#include <mutex>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace Core::LagLog {
    namespace {
        using Milliseconds = std::chrono::duration<double, std::milli>;
        constexpr std::size_t kUsual = 64; // pictures the usual time is taken from
        constexpr std::size_t kDetails = 8; // lines under a picture
        constexpr std::size_t kSpans = 65536;
        constexpr off_t kFileBytes = 1 << 20;

        struct Done {
                Work work;
                Clock::time_point from, to;
                std::string detail;
        };
        struct State {
                std::mutex mutex;
                int file{-1};
                std::vector<Done> done; // since the previous picture
                Clock::time_point started, previous;
                bool havePrevious{};
                std::array<double, kUsual> times{}; // milliseconds
                std::size_t pictures{}, late{};
                double lost{};
        };
        State &state()
        {
            static State value;
            return value;
        }
        std::atomic<bool> g_active{};

        constexpr std::array<std::string_view, std::size_t(Work::Count)> kNames{
                "shaders",     "pipelines", "waiting for a pipeline", "waiting for the GPU", "game waiting for the drawing", "drawing waiting for the game",
                "files",       "recompiler emptied"};

        void write(int file, const std::string &text)
        {
            for (std::string_view left = text; !left.empty();) {
                const auto count = ::write(file, left.data(), left.size());
                if (count <= 0)
                    return;
                left.remove_prefix(std::size_t(count));
            }
        }

        // Time during which at least one of these was under way.
        double covered(std::vector<std::pair<Clock::time_point, Clock::time_point>> spans)
        {
            std::ranges::sort(spans);
            Clock::duration total{};
            Clock::time_point end{};
            for (const auto &[from, to]: spans)
                if (to > end) {
                    total += to - std::max(from, end);
                    end = to;
                }
            return Milliseconds(total).count();
        }

        std::string describe(State &s, double time, double usual, Clock::time_point now)
        {
            const auto wall = std::time(nullptr);
            std::tm local{};
            ::localtime_r(&wall, &local);
            const auto played = std::chrono::duration<double>(now - s.started).count();
            auto text = std::format("{:02}:{:02}:{:02}  {:7.1f} s  picture {:6}  {:5.0f} ms instead of {:.0f}", local.tm_hour, local.tm_min, local.tm_sec,
                                    played, s.pictures, time, usual);
            std::array<std::vector<std::pair<Clock::time_point, Clock::time_point>>, std::size_t(Work::Count)> spans;
            for (const auto &work: s.done)
                if (work.to > s.previous && work.from < now)
                    spans[std::size_t(work.work)].emplace_back(std::max(work.from, s.previous), std::min(work.to, now));
            bool first = true;
            for (std::size_t i = 0; i < spans.size(); ++i)
                if (const auto count = spans[i].size())
                    if (const auto taken = covered(std::move(spans[i])); taken >= 1)
                        text += std::format("{} {} {:.0f} ms{}", std::exchange(first, false) ? " |" : ",", kNames[i], taken,
                                            count > 1 ? std::format(" ({})", count) : "");
            text += std::format(" | {} late so far, {:.1f} s lost\n", s.late, s.lost / 1000);
            std::vector<const Done *> details;
            for (const auto &work: s.done)
                if (!work.detail.empty() && work.to > s.previous && work.from < now)
                    details.push_back(&work);
            std::ranges::sort(details, [](const auto *a, const auto *b) { return a->to - a->from > b->to - b->from; });
            for (std::size_t i = 0; i < std::min(details.size(), kDetails); ++i)
                text += std::format("            {:5.0f} ms  {}\n", Milliseconds(details[i]->to - details[i]->from).count(), details[i]->detail);
            if (details.size() > kDetails)
                text += std::format("            and {} more\n", details.size() - kDetails);
            return text;
        }
    } // namespace

    void start(const std::string &path, const std::string &game)
    {
        const char *setting = std::getenv("WEMU_LAG_LOG");
        if (setting && *setting == '0')
            return;
        struct stat info{};
        if (!::lstat(path.c_str(), &info) && info.st_size > kFileBytes)
            std::rename(path.c_str(), (path + ".old").c_str());
        auto &s = state();
        const std::lock_guard lock(s.mutex);
        if (s.file >= 0)
            ::close(s.file);
        s.file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
        s.done.clear();
        s.started = Clock::now();
        s.havePrevious = false;
        s.pictures = s.late = 0;
        s.lost = 0;
        g_active = s.file >= 0;
        if (s.file < 0)
            return;
        const auto wall = std::time(nullptr);
        std::tm local{};
        ::localtime_r(&wall, &local);
        write(s.file, std::format("\n=== {:04}-{:02}-{:02} {:02}:{:02}  {}\n", local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour,
                                  local.tm_min, game));
    }

    bool active() noexcept { return g_active.load(std::memory_order_relaxed); }

    void add(Work work, Clock::time_point from, Clock::time_point to, std::string detail)
    {
        if (!active() || to - from < std::chrono::milliseconds(1))
            return;
        auto &s = state();
        const std::lock_guard lock(s.mutex);
        if (s.done.size() < kSpans) // a game that shows no picture for minutes
            s.done.push_back({work, from, to, std::move(detail)});
    }

    void picture(Clock::time_point now)
    {
        if (!active())
            return;
        auto &s = state();
        const std::lock_guard lock(s.mutex);
        if (s.havePrevious) {
            const auto time = Milliseconds(now - s.previous).count();
            const auto known = std::min(s.pictures, kUsual);
            if (known >= 8) {
                auto sorted = s.times;
                std::nth_element(sorted.begin(), sorted.begin() + std::ptrdiff_t(known / 2), sorted.begin() + std::ptrdiff_t(known));
                const auto usual = sorted[known / 2];
                if (time > std::max(usual * 1.5, usual + 12)) {
                    ++s.late;
                    s.lost += time - usual;
                    write(s.file, describe(s, time, usual, now));
                }
            }
            s.times[s.pictures++ % kUsual] = time;
        }
        s.previous = now;
        s.havePrevious = true;
        s.done.clear();
    }

    void restart()
    {
        auto &s = state();
        const std::lock_guard lock(s.mutex);
        s.havePrevious = false;
        s.done.clear();
    }
} // namespace Core::LagLog
