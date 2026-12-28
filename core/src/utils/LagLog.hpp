/*
** EPITECH PROJECT, 2026
** core
** File description:
** LagLog -- the pictures a session showed too late, and what the emulator was doing meanwhile
*/

#pragma once

#include <chrono>
#include <cstdint>
#include <string>

// One text file per game, for the player and whoever looks into a lag met in a real session. A
// picture much longer than the ones before it gets a line with its cause. Nothing is written while
// the game runs smoothly, and the file never leaves the machine.
namespace Core::LagLog {
    using Clock = std::chrono::steady_clock;

    enum class Work {
        Shader, // a shader translated: the game had never used it, and nothing prepared it
        Pipeline, // a pipeline compiled by the driver
        PipelineWait, // drawing stopped until a pipeline was compiled
        Gpu, // waiting for the GPU to finish
        ReplayLate, // the game waited for its previous picture to be drawn
        GameLate, // nothing to draw: the game had not finished its picture
        File, // a file read for the game
        Recompiler, // all the translated PowerPC code thrown away: its buffer was full
        Count
    };

    // From now on, writes to this file, after what it holds. WEMU_LAG_LOG=0 prevents it.
    void start(const std::string &path, const std::string &game);
    bool active() noexcept;
    // The game showed a picture.
    void picture(Clock::time_point now = Clock::now());
    // Time stopped for another reason, like a pause: the next picture is not late.
    void restart();
    // Work of a millisecond or more. The detail is written for shaders and pipelines only.
    void add(Work work, Clock::time_point from, Clock::time_point to, std::string detail = {});

    // Times the work done during its life.
    class Span {
        public:
            explicit Span(Work work, bool measured = true) : m_work(work), m_active(measured && active())
            {
                if (m_active)
                    m_from = Clock::now();
            }
            ~Span()
            {
                if (m_active)
                    add(m_work, m_from, Clock::now(), std::move(m_detail));
            }
            Span(const Span &) = delete;
            Span &operator=(const Span &) = delete;
            // `make` gives the detail, and is called only when it can be written.
            template<typename Make>
            void describe(Make &&make)
            {
                if (m_active && Clock::now() - m_from >= std::chrono::milliseconds(1))
                    m_detail = make();
            }

        private:
            Work m_work;
            bool m_active;
            Clock::time_point m_from;
            std::string m_detail;
    };
} // namespace Core::LagLog
