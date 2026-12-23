#pragma once

#include <memory>
#include <span>

namespace Core::Audio {
    // Pitch-preserving tempo conversion of stereo samples in PCM16 amplitude
    // units. Processing belongs to the producer, never the SDL callback.
    class TimeStretcher {
        public:
            static constexpr double minimumTempo = .25, maximumTempo = 1.25;
            // For a game that runs faster than it should.
            static constexpr double fastForwardTempo = 4;
            TimeStretcher();
            ~TimeStretcher();
            void reset();
            void setTempo(double tempo);
            void submit(std::span<const float> stereo);
            unsigned receive(std::span<float> stereo);

        private:
            struct Impl;
            std::unique_ptr<Impl> impl;
    };
} // namespace Core::Audio
