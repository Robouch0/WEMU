#pragma once

// A stream-output pass that runs on other threads while the replay goes on (see
// docs/features/parallel-replay.md). Everything it reads is copied or kept when it starts, so later
// commands may change the replayer, guest memory and the render targets at will.

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <optional>

#include "gfx/Depth.hpp"
#include "gfx/Gx2Replayer.hpp"
#include "gfx/LatteVsInterp.hpp"

namespace Core::Gfx {

    // Texels of one version of an image: bytes nothing changes any more, or a copy the GPU is still making.
    struct Gx2Replayer::FrozenTexels {
            std::shared_ptr<RasterReadback> version; // resolved: it holds the bytes
            std::shared_ptr<const std::vector<std::uint8_t>> guest;
            std::shared_ptr<StagedReadback> staged;
            // Waits for the GPU when needed. Any thread.
            std::span<const std::uint8_t> bytes()
            {
                if (staged)
                    std::call_once(m_arrived, [&] { m_bytes = staged->pixels(); });
                return m_bytes;
            }
            void hold(std::span<const std::uint8_t> bytes) { m_bytes = bytes; }

        private:
            std::once_flag m_arrived;
            std::span<const std::uint8_t> m_bytes;
    };

    // A bound texture as sampleVertexTexture() and fetchVertexTexture() read it.
    struct Gx2Replayer::FrozenTexture {
            struct View {
                    Surface surface;
                    std::shared_ptr<FrozenTexels> texels;
                    bool rendered{}, depth{};
                    bool exists{}; // false: a layer without a surface, which samples the border
            };
            bool bound{}; // the program reads this unit
            Surface surface;
            std::vector<View> views; // base level, by layer
            std::shared_ptr<const VolumeSnapshot> volume;
            std::shared_ptr<const MipSnapshot> levels;
            [[nodiscard]] std::array<float, 4> sample(const TextureSampler &sampler, float u, float v, float layer, bool gather) const;
    };

    struct Gx2Replayer::StreamOutPass {
            std::shared_ptr<ShaderProgram> shader;
            std::shared_ptr<const Latte::Program> program;
            AttributeFetch fetch;
            std::vector<std::uint8_t> attributes; // the bytes `fetch` points to
            std::array<float, 256> registers{};
            std::array<std::vector<std::uint32_t>, 16> blocks;
            std::array<TextureSampler, 18> samplers;
            std::array<FrozenTexture, 18> textures;
            unsigned first{}, count{}, inputCount{};
            std::array<std::uint32_t, 4> strides{}, addresses{}, sizes{};
            // The output buffers' records, holding their prior bytes until the pass writes them.
            std::array<std::vector<std::uint8_t>, 4> buffers;
            unsigned bufferMask{};
            // What the replay thread computed for the same pass, when it is verified.
            struct Reference {
                    bool completed{};
                    unsigned written{};
                    std::array<std::vector<std::uint8_t>, 4> buffers;
            };
            std::optional<Reference> reference;

            // Vertices are shaded in chunks, taken by whichever thread is free.
            static constexpr unsigned kChunk = 4;
            [[nodiscard]] unsigned chunks() const { return (count + kChunk - 1) / kChunk; }
            // Shades chunks until none is left to take. Any thread.
            void shade() noexcept;
            // Shades what no thread has taken, waits for the others and rethrows their errors. Tells
            // whether the program ran to its end for every vertex.
            bool finish();
            // Buffers a vertex wrote, once finished.
            [[nodiscard]] unsigned written() const { return m_written; }

        private:
            bool shade(unsigned begin, unsigned end, unsigned &written);
            std::atomic<unsigned> m_next{};
            std::mutex m_mutex;
            std::condition_variable m_finished;
            unsigned m_done{}, m_written{};
            bool m_failed{};
            std::exception_ptr m_error;
    };

    // What a vertex program's texture fetch returns. `sample(u, v, layer, gather)` reads the base
    // level, `levels()` the whole chain or null.
    template<class Sample, class Levels>
    bool Gx2Replayer::fetchVertexView(const Surface &surface, const TextureSampler &sampler, const LatteVsInterp::TextureRequest &request,
                                      std::array<float, 4> &rgba, Sample &&sample, Levels &&levels)
    {
        if (request.resourceInfo) {
            if (!surface.width || !surface.height || surface.dimension != 1 || surface.aa)
                return false;
            const auto count = std::max(1u, surface.mipCount);
            if (surface.firstMip >= count)
                return false;
            const auto view = std::min(surface.viewMipCount ? surface.viewMipCount : count, count - surface.firstMip);
            const auto level = std::bit_cast<unsigned>(request.coords[0]);
            const auto shift = std::min(31u, surface.firstMip + level);
            rgba = {std::bit_cast<float>(level < view ? std::max(1u, surface.width >> shift) : 0u),
                    std::bit_cast<float>(level < view ? std::max(1u, surface.height >> shift) : 0u), std::bit_cast<float>(1u),
                    std::bit_cast<float>(view)};
            return true;
        }
        const auto &coord = request.coords;
        if (request.gather) {
            if ((surface.dimension != 1 && surface.dimension != 5) || surface.firstMip)
                return false;
            rgba = sample(coord[0], coord[1], coord[2], true);
            return true;
        }
        if (request.compare) {
            // Same filtering as the GPU lowering: compare each texel, then blend the results.
            if ((surface.dimension != 1 && surface.dimension != 5) || surface.firstMip)
                return false;
            const auto function = (sampler.regs[0] >> 26) & 7;
            const auto passes = [&](float texel) { return depthCompare(coord[3], texel, function) ? 1.f : 0.f; };
            const bool layered = surface.dimension == 5;
            float value;
            if (!std::isfinite(coord[0]) || !std::isfinite(coord[1]) || (layered && !std::isfinite(coord[2])))
                value = passes(sampler.border()[0]);
            else if (sampler.baseFilter() != 1)
                value = passes(sample(coord[0], coord[1], coord[2], false)[0]);
            else {
                const auto taps = sample(coord[0], coord[1], coord[2], true);
                const auto fraction = [](float position, unsigned size) {
                    const auto texel = position * float(size) - .5f;
                    return texel - std::floor(texel);
                };
                const auto x = fraction(coord[0], surface.width), y = fraction(coord[1], surface.height);
                value = std::lerp(std::lerp(passes(taps[3]), passes(taps[2]), x), std::lerp(passes(taps[0]), passes(taps[1]), x), y);
            }
            rgba = {value, value, value, value};
            return true;
        }
        if (surface.mipCount <= 1 && !surface.firstMip && surface.dimension != 3) {
            rgba = sample(coord[0], coord[1], coord[2], false);
            return true;
        }
        const MipSnapshot *chain = levels();
        return chain && sampleMipSnapshot(*chain, sampler, coord, request.cubeIndex, true, rgba);
    }

} // namespace Core::Gfx
