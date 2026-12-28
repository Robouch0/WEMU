// Stream-output passes the CPU shades on other threads (see docs/features/parallel-replay.md).

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <stdexcept>

#include "cpu/memory/Memory.hpp"
#include "gfx/StreamOutPass.hpp"
#include "gfx/TextureFormat.hpp"
#include "gfx/UniformBufferFetch.hpp"
#include "utils/FrameProfiler.hpp"
#include "utils/Logger.hpp"

namespace Core::Gfx {

    namespace {

        bool overlap(std::uint64_t first, std::uint64_t firstBytes, std::uint64_t second, std::uint64_t secondBytes)
        {
            return first < second + secondBytes && second < first + firstBytes;
        }

        bool parallelReplayRequested()
        {
            static const bool requested = [] {
                const auto *value = std::getenv("WEMU_PARALLEL_REPLAY");
                return value && value[0] == '1';
            }();
            return requested;
        }

    } // namespace

    const Gx2Replayer::StreamOutTraits &Gx2Replayer::streamOutTraits(ShaderProgram &program)
    {
        if (program.streamOut)
            return *program.streamOut;
        auto &traits = program.streamOut.emplace();
        const auto &words = program.words;
        for (std::size_t cf = 0; cf + 1 < words.size(); cf += 2) {
            const auto w0 = words[cf], w1 = words[cf + 1];
            if (Latte::isAluClause(w1))
                continue;
            const auto op = Latte::cfInst(w1);
            if (op >= 0x20 && op <= 0x23)
                traits.buffers |= 1u << (op - 0x20);
            if (op == Latte::CF_TEX || op == Latte::CF_VTX || op == Latte::CF_VTX_TC) {
                const auto slots = (((w1 >> 10) & 7) | ((w1 >> 16) & 8)) + 1;
                for (unsigned slot = 0; slot < slots; ++slot) {
                    const auto offset = std::uint64_t(w0) * 2 + std::uint64_t(slot) * 4;
                    if (offset + 3 >= words.size()) {
                        traits.uniformOnly = traits.known = false;
                        continue;
                    }
                    if (Latte::decodeUniformBufferFetch(words[offset], words[offset + 1], words[offset + 2]))
                        continue;
                    traits.uniformOnly = false;
                    const auto fetch = words[offset] & 31, unit = (words[offset] >> 8) & 255;
                    if (!fetch || unit >= 18)
                        traits.known = false;
                    else if (fetch == 0x11) // SAMPLE_L
                        traits.levels |= 1u << unit;
                    else if (fetch == 4) // GET_TEXTURE_RESINFO
                        traits.sizes |= 1u << unit;
                    else
                        traits.texels |= 1u << unit;
                }
            }
            if (Latte::cfEop(w1) || op == Latte::CF_RETURN)
                break;
        }
        return traits;
    }

    bool Gx2Replayer::storeStreamWrites(const LatteVsInterp::Output &result, unsigned vertex, const std::array<std::uint32_t, 4> &strides,
                                        std::array<std::vector<std::uint8_t>, 4> &buffers, unsigned &written)
    {
        for (const auto &write: result.streamWrites) {
            auto &bytes = buffers[write.buffer];
            written |= 1u << write.buffer;
            for (unsigned channel = 0; channel < 4; ++channel) {
                if (!(write.mask & (1u << channel)))
                    continue;
                const auto offset = std::uint64_t(vertex) * strides[write.buffer] + (std::uint64_t(write.offset) + channel) * 4;
                if (offset + 4 > bytes.size() || (write.offset + channel + 1) * 4 > strides[write.buffer])
                    return false;
                const auto bits = std::bit_cast<std::uint32_t>(write.value[channel]);
                for (unsigned b = 0; b < 4; ++b)
                    bytes[offset + b] = bits >> (b * 8);
            }
        }
        return true;
    }

    std::array<float, 4> Gx2Replayer::FrozenTexture::sample(const TextureSampler &sampler, float u, float v, float layer, bool gather) const
    {
        // Same choices as sampleTexture().
        if (surface.dimension == 2)
            return sampleVolumeSnapshot(volume.get(), surface, sampler, u, v, layer);
        std::size_t index = 0;
        if (surface.dimension == 5) {
            if (!std::isfinite(layer) || views.empty())
                return sampler.border();
            index = std::size_t(std::clamp(std::floor(double(layer) + 0.5), 0.0, double(views.size() - 1)));
        }
        const auto &view = views[index];
        if (!view.exists)
            return sampler.border();
        TexelSource source;
        const auto bytes = view.texels->bytes();
        if (view.depth)
            source.depth = {reinterpret_cast<const float *>(bytes.data()), bytes.size() / sizeof(float)};
        else if (view.rendered) {
            source.kind = TexelSource::Kind::Rendered;
            source.rendered = bytes;
        } else
            source.guest = bytes;
        return sampleTexels(view.surface, sampler, u, v, gather, source);
    }

    bool Gx2Replayer::StreamOutPass::shade(unsigned begin, unsigned end, unsigned &written)
    {
        const LatteVsInterp::KcacheFetch constants = [&](unsigned bank, unsigned index, unsigned channel) {
            const auto offset = std::uint64_t(index) * 4 + channel;
            return bank < blocks.size() && offset < blocks[bank].size() ? std::bit_cast<float>(blocks[bank][offset]) : 0.f;
        };
        const auto known = [&](unsigned resource, unsigned sampler) {
            return resource < textures.size() && sampler < samplers.size() && textures[resource].bound;
        };
        const LatteVsInterp::TextureSample sample = [&](unsigned resource, unsigned sampler, const std::array<float, 4> &coords,
                                                        std::array<float, 4> &rgba) {
            if (!known(resource, sampler))
                return false;
            rgba = textures[resource].sample(samplers[sampler], coords[0], coords[1], coords[2], false);
            return true;
        };
        const LatteVsInterp::TextureFetch fetchTexture = [&](const LatteVsInterp::TextureRequest &request, std::array<float, 4> &rgba) {
            if (!known(request.resource, request.sampler))
                return false;
            const auto &texture = textures[request.resource];
            const auto &sampler = samplers[request.sampler];
            return fetchVertexView(
                    texture.surface, sampler, request, rgba,
                    [&](float u, float v, float layer, bool gather) { return texture.sample(sampler, u, v, layer, gather); },
                    [&] { return texture.levels.get(); });
        };
        std::array<std::array<float, 4>, 32> values{};
        const auto inputs = std::span(values).first(inputCount);
        for (unsigned vertex = begin; vertex < end; ++vertex) {
            const auto index = first + vertex;
            if (!fetchAttributes(fetch, index, inputs, nullptr))
                return false;
            const auto result = LatteVsInterp::runVertex(*program, inputs, registers.data(), 64, constants, sample, fetch.vertexIndex(index),
                                                         fetchTexture, fetch.instanceIndex(index));
            if (!result.completed || !storeStreamWrites(result, vertex, strides, buffers, written))
                return false;
        }
        return true;
    }

    void Gx2Replayer::StreamOutPass::shade() noexcept
    {
        const auto total = chunks();
        for (;;) {
            const auto chunk = m_next.fetch_add(1, std::memory_order_relaxed);
            if (chunk >= total)
                return;
            unsigned written{};
            bool completed{};
            std::exception_ptr error;
            try {
                completed = shade(chunk * kChunk, std::min(count, (chunk + 1) * kChunk), written);
            } catch (...) {
                error = std::current_exception();
            }
            std::lock_guard lock(m_mutex);
            m_written |= written;
            m_failed |= !completed;
            if (error && !m_error)
                m_error = error;
            if (++m_done == total)
                m_finished.notify_all();
        }
    }

    bool Gx2Replayer::StreamOutPass::finish()
    {
        shade();
        std::unique_lock lock(m_mutex);
        m_finished.wait(lock, [&] { return m_done == chunks(); });
        if (m_error)
            std::rethrow_exception(m_error);
        return !m_failed;
    }

    std::shared_ptr<Gx2Replayer::FrozenTexels> Gx2Replayer::frozenVersion(const std::shared_ptr<RasterReadback> &version)
    {
        for (const auto &[known, texels]: m_frozenVersions)
            if (!known.owner_before(version) && !version.owner_before(known))
                return texels;
        auto texels = std::make_shared<FrozenTexels>();
        // A copy the GPU makes meanwhile, when it can: only a pass that samples the image waits for it.
        texels->staged = version->stage();
        if (!texels->staged) {
            texels->hold(version->resolve());
            texels->version = version;
        }
        m_frozenVersions.emplace_back(version, texels);
        return texels;
    }

    std::shared_ptr<Gx2Replayer::FrozenTexels> Gx2Replayer::frozenGuest(const Surface &surface)
    {
        const auto address = surface.imagePtr, bytes = surface.imageSize;
        if (!address || !surface.width || !surface.height)
            return std::make_shared<FrozenTexels>(); // unbound: nothing is read
        constexpr std::uint32_t largest = 8u * 1024 * 1024;
        const auto format = surface.format & 0x3F;
        const bool blocks = format >= 0x31 && format <= 0x35;
        const auto rows = blocks ? (surface.height + 3) / 4 : surface.height;
        const auto elementBytes = blocks ? (format == 0x31 || format == 0x34 ? 8u : 16u) : colorElementBytes(colorFormat(surface.format));
        // An image larger than it says is read past its end: leave it to the replay thread.
        if (!bytes || bytes > largest || (format != 2 && format != 1 && std::uint64_t(surface.pitch) * rows * elementBytes > bytes))
            return {};
        flushStreamOut(address, bytes);
        const auto *source = m_mem->hostPtr(address, bytes);
        if (!source)
            return {};
        const auto found = std::ranges::find_if(m_guestCopies, [&](const auto &copy) {
            return copy.address == address && copy.texels->guest->size() == bytes;
        });
        if (found != m_guestCopies.end()) {
            if (unchangedSinceValidation(found->writes, address, bytes, address >> 12))
                return found->texels;
            if (std::memcmp(found->texels->guest->data(), source, bytes) == 0) {
                validated(found->writes, address, bytes, true);
                return found->texels;
            }
        }
        auto texels = std::make_shared<FrozenTexels>();
        texels->guest = std::make_shared<const std::vector<std::uint8_t>>(source, source + bytes);
        texels->hold(*texels->guest);
        if (found == m_guestCopies.end() && m_guestCopies.size() >= 32)
            m_guestCopies.clear();
        auto &copy = found != m_guestCopies.end() ? *found : m_guestCopies.emplace_back();
        copy = {address, texels, {}};
        validated(copy.writes, address, bytes, false);
        return texels;
    }

    bool Gx2Replayer::freezeTexture(FrozenTexture &texture, const Surface &surface, bool texels, bool levels)
    {
        texture.surface = surface;
        texture.bound = true;
        const bool chain = surface.mipCount > 1 || surface.firstMip || surface.dimension == 3;
        if (chain && levels) {
            flushStreamOut(surface);
            texture.levels = mipSnapshot(surface, true);
        }
        if (!texels && (chain || !levels))
            return true;
        if (surface.dimension == 2) {
            flushStreamOut(surface);
            texture.volume = volumeSnapshot(surface);
            return true;
        }
        const auto layers = surface.dimension == 5 ? surface.sliceCount : 1u;
        if (layers > 16)
            return false;
        for (unsigned layer = 0; layer < layers; ++layer) {
            auto &view = texture.views.emplace_back();
            if (surface.dimension == 5) {
                const auto slice = arraySlice(surface, layer);
                if (!slice)
                    continue;
                view.surface = *slice;
            } else
                view.surface = surface;
            view.exists = true;
            // The order in which sampleTexture() looks for the texels.
            auto depthKey = makeSurfaceKey(view.surface);
            depthKey.format = view.surface.format;
            if (auto *backing = liveDepthBacking(depthKey) ? depthBacking(view.surface, false) : nullptr) {
                view.depth = true;
                view.texels = frozenVersion(backing->pending ? backing->pending : depthVersion(*backing));
                continue;
            }
            if (const auto *pending = renderedVersion(view.surface)) {
                view.rendered = true;
                view.texels = frozenVersion(*pending);
            } else if (const auto version = cpuBackingVersion(view.surface)) {
                view.rendered = true;
                view.texels = frozenVersion(version);
            } else
                view.texels = frozenGuest(view.surface);
            // Signed blocks are always read from guest memory.
            if (!view.texels || (view.rendered && (view.surface.format == 0x234 || view.surface.format == 0x235)))
                return false;
        }
        return true;
    }

    bool Gx2Replayer::startStreamOut(const AttributeFetch &fetch, unsigned first, unsigned count,
                                     std::array<std::vector<std::uint8_t>, 4> &buffers)
    {
        if (!m_parallelStreamOut.value_or(parallelReplayRequested()) || !useViewBacking() || m_vsShader->foregroundOnly || !fetch.valid ||
            m_vertexInputCount > 32)
            return false;
        const auto &traits = streamOutTraits(*m_vsShader);
        if (!traits.known || !traits.buffers)
            return false;
        auto pass = std::make_shared<StreamOutPass>();
        pass->bufferMask = traits.buffers;
        for (unsigned i = 0; i < 4; ++i) {
            if (!(traits.buffers & (1u << i)))
                continue;
            if (buffers[i].empty())
                return false;
            pass->addresses[i] = m_streamOutBuffers[i].address + m_streamOutBuffers[i].offset;
            pass->sizes[i] = std::uint32_t(buffers[i].size());
            // The replay thread reads and writes bound surfaces without asking for the pass's results.
            const auto uses = [&](const Surface &surface) {
                return overlap(surface.imagePtr, surface.imageSize, pass->addresses[i], pass->sizes[i]) ||
                       overlap(surface.mipImagePtr, surface.mipImageSize, pass->addresses[i], pass->sizes[i]);
            };
            if (std::ranges::any_of(m_vertexTextures, uses) || std::ranges::any_of(m_pixelTextures, uses) ||
                std::ranges::any_of(m_colorBuffers, uses) || uses(m_color) || uses(m_depth))
                return false;
        }

        // The attributes these vertices read. Elements of one buffer are interleaved: copy their bytes once.
        struct Range {
                const std::uint8_t *begin, *end;
                std::size_t offset;
        };
        std::vector<Range> ranges;
        pass->fetch = fetch;
        const auto bytesOf = [&](const AttributeFetch::Element &e) {
            const auto [low, high] = fetch.rows(e, first, first + count - 1);
            return std::pair{e.host + std::uint64_t(low) * e.stride,
                             e.host + std::uint64_t(high) * e.stride + unsigned(e.components) * e.bytes};
        };
        for (const auto &e: fetch.elements) {
            if (e.out >= m_vertexInputCount)
                continue;
            if (e.fails || !e.host || (e.stride && fetch.rows(e, first, first + count - 1).second >= e.count))
                return false;
            const auto [begin, end] = bytesOf(e);
            ranges.push_back({begin, end, 0});
        }
        std::ranges::sort(ranges, std::less<>{}, &Range::begin);
        std::size_t merged = 0, attributeBytes = 0;
        for (const auto &range: ranges) {
            if (merged && !std::less<>{}(ranges[merged - 1].end, range.begin))
                ranges[merged - 1].end = std::max(ranges[merged - 1].end, range.end, std::less<>{});
            else
                ranges[merged++] = range;
        }
        ranges.resize(merged);
        for (auto &range: ranges) {
            range.offset = attributeBytes;
            attributeBytes += std::size_t(range.end - range.begin);
        }
        if (attributeBytes > 16u * 1024 * 1024)
            return false;
        pass->attributes.resize(attributeBytes);
        for (const auto &range: ranges)
            std::memcpy(pass->attributes.data() + range.offset, range.begin, std::size_t(range.end - range.begin));
        for (auto &e: pass->fetch.elements) {
            if (e.out >= m_vertexInputCount)
                continue;
            const auto begin = bytesOf(e).first;
            const auto &range = *std::prev(std::ranges::upper_bound(ranges, begin, std::less<>{}, &Range::begin));
            // Rows are counted from the start of the buffer, which may lie before the copy.
            e.host = reinterpret_cast<const std::uint8_t *>(reinterpret_cast<std::uintptr_t>(pass->attributes.data() + range.offset) +
                                                            std::uintptr_t(begin - range.begin) - std::uintptr_t(begin - e.host));
        }

        for (auto units = traits.texels | traits.levels; units; units &= units - 1) {
            const auto unit = unsigned(std::countr_zero(units));
            if (!freezeTexture(pass->textures[unit], m_vertexTextures[unit], (traits.texels >> unit) & 1, (traits.levels >> unit) & 1))
                return false;
        }
        for (auto units = traits.sizes & ~(traits.texels | traits.levels); units; units &= units - 1) {
            const auto unit = unsigned(std::countr_zero(units));
            pass->textures[unit].surface = m_vertexTextures[unit];
            pass->textures[unit].bound = true;
        }
        pass->shader = m_vsShader;
        pass->program = declaration(m_vsShader);
        pass->samplers = m_vertexSamplers;
        std::copy_n(m_vsRegs, pass->registers.size(), pass->registers.begin());
        pass->blocks = m_vsBlocks;
        pass->strides = m_streamOutStrides;
        pass->first = first;
        pass->count = count;
        pass->inputCount = m_vertexInputCount;
        for (unsigned i = 0; i < 4; ++i) {
            if (!(traits.buffers & (1u << i)))
                continue;
            pass->buffers[i] = std::move(buffers[i]);
            m_streamOutWrites.emplace_back(pass->addresses[i], pass->sizes[i]);
            m_streamOutBuffers[i].offset += pass->sizes[i];
            const BackgroundOutput output{pass->addresses[i], std::uint64_t(pass->addresses[i]) + pass->sizes[i], pass.get()};
            m_backgroundOutputs.insert(std::ranges::upper_bound(m_backgroundOutputs, output.begin, {}, &BackgroundOutput::begin), output);
        }
        ++m_streamOutWriteEpoch;
        ++m_backgroundStreamOutPasses;
        if (!m_backgroundWorkers)
            m_backgroundWorkers = std::make_unique<BackgroundWorkers>(std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u));
        for (unsigned i = 0; i < std::min(m_backgroundWorkers->count(), pass->chunks()); ++i)
            m_backgroundWorkers->push([pass] { pass->shade(); });
        m_backgroundStreamOut.push_back(std::move(pass));
        return true;
    }

    void Gx2Replayer::finishStreamOut(StreamOutPass &pass) const
    {
        const bool completed = pass.finish();
        if (const auto &reference = pass.reference) {
            bool matched = completed == reference->completed && (!completed || pass.written() == reference->written);
            for (unsigned i = 0; i < 4; ++i)
                matched = matched && (!completed || !(pass.written() & (1u << i)) || pass.buffers[i] == reference->buffers[i]);
            ++m_comparedStreamOutPasses;
            Utils::Log::error("[STREAMOUT_VERIFY] frame={} pass={} count={} background=true matched={}", m_presentCount, m_comparedStreamOutPasses,
                              pass.count, matched);
            if (!matched)
                throw std::runtime_error("Background stream output verification mismatch");
        }
        if (!completed || pass.written() != pass.bufferMask) {
            // Its buffers advanced by records it did not write: let the replay thread, which knows
            // before it goes on, run this program from now on.
            if (!std::exchange(pass.shader->foregroundOnly, true))
                Utils::Log::error("[STREAMOUT] background pass of {} vertices {}: written={:X} expected={:X}", pass.count,
                                  completed ? "left buffers out" : "failed", pass.written(), pass.bufferMask);
        }
        if (!completed)
            return;
        for (unsigned i = 0; i < 4; ++i)
            if (pass.written() & (1u << i))
                std::memcpy(m_writableMem->hostPtr(pass.addresses[i], pass.sizes[i]), pass.buffers[i].data(), pass.sizes[i]);
    }

    void Gx2Replayer::flushStreamOut() const
    {
        flushDeferredStreamOut();
        if (m_backgroundStreamOut.empty())
            return;
        const auto start = Profile::enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        const auto passes = std::exchange(m_backgroundStreamOut, {});
        m_backgroundOutputs.clear();
        for (const auto &pass: passes)
            finishStreamOut(*pass);
        if (Profile::enabled())
            Utils::Log::error("[STREAMOUT_BACKGROUND] frame={} passes={} waited_us={}", m_presentCount, passes.size(),
                              std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    }

    void Gx2Replayer::flushStreamOut(std::uint32_t address, std::uint64_t bytes) const
    {
        if (std::ranges::any_of(m_pendingStreamOut, [&](const auto &pass) {
                for (unsigned i = 0; i < 4; ++i)
                    if ((pass.usedMask & (1u << i)) && overlap(address, bytes, pass.addresses[i], pass.sizes[i]))
                        return true;
                return false;
            }))
            flushDeferredStreamOut();
        // Every range that starts before the end of this one ends before the next starts: the last of
        // them overlaps it, or none does. The passes that do not go on.
        while (!m_backgroundOutputs.empty()) {
            const auto after = std::ranges::lower_bound(m_backgroundOutputs, std::uint64_t(address) + bytes, {}, &BackgroundOutput::begin);
            if (after == m_backgroundOutputs.begin() || std::prev(after)->end <= address)
                return;
            const auto found = std::ranges::find(m_backgroundStreamOut, std::prev(after)->pass, [](const auto &pass) { return pass.get(); });
            const auto pass = *found;
            m_backgroundStreamOut.erase(found);
            std::erase_if(m_backgroundOutputs, [&](const auto &output) { return output.pass == pass.get(); });
            finishStreamOut(*pass);
        }
    }

    void Gx2Replayer::flushStreamOut(const Surface &surface) const
    {
        flushStreamOut(surface.imagePtr, surface.imageSize);
        flushStreamOut(surface.mipImagePtr, surface.mipImageSize);
    }

    // Pure register and snapshot bindings can run ahead of skinning. Guest memory reads and writes
    // synchronize overlapping outputs; other commands form conservative barriers.
    void Gx2Replayer::flushStreamOutBefore(const Gx2Command &cmd, const Gx2CommandStream &stream) const
    {
        switch (cmd.type) {
            case Gx2Cmd::SetVertexShader:
            case Gx2Cmd::SetPixelShader:
                flushStreamOut(cmd.gpr[0], 0x140);
                break;
            case Gx2Cmd::SetVertexUniformBlock:
            case Gx2Cmd::SetPixelUniformBlock:
                flushStreamOut(cmd.gpr[2], std::uint64_t(stream.uniformBlock(cmd).size()) * 4);
                break;
            case Gx2Cmd::SetStreamOutContext:
            case Gx2Cmd::SaveStreamOutContext:
                if (cmd.payload.size() == 8 && cmd.payload[7])
                    flushStreamOut(cmd.payload[7], 4);
                break;
            case Gx2Cmd::SetContextState:
            case Gx2Cmd::SetFetchShader:
            case Gx2Cmd::SetAttribBuffer:
            case Gx2Cmd::SetStreamOutEnable:
            case Gx2Cmd::SetStreamOutBuffer:
            case Gx2Cmd::SetViewport:
            case Gx2Cmd::SetScissor:
            case Gx2Cmd::SetVertexUniformReg:
            case Gx2Cmd::SetPixelUniformReg:
            case Gx2Cmd::SetPolygonControl:
            case Gx2Cmd::SetAlphaTest:
            case Gx2Cmd::SetAlphaToMask:
            case Gx2Cmd::SetScanBuffer:
            case Gx2Cmd::SetRasterizerClipControl:
            case Gx2Cmd::SetPolygonOffset:
            case Gx2Cmd::SetBlendControl:
            case Gx2Cmd::SetBlendConstantColor:
            case Gx2Cmd::SetColorControl:
            case Gx2Cmd::SetTargetChannelMasks:
            case Gx2Cmd::SetDepthStencilControl:
            case Gx2Cmd::DrawEx:
            case Gx2Cmd::DrawIndexedEx:
            case Gx2Cmd::Invalidate:
                break;
            // Passes on other threads have their own copy of what they read: only commands that use the
            // memory they write wait for them. Those of the GPU end here, as for any other command.
            case Gx2Cmd::SetVertexTexture:
            case Gx2Cmd::SetPixelTexture:
            case Gx2Cmd::SetColorBuffer:
            case Gx2Cmd::SetDepthBuffer:
            case Gx2Cmd::ClearColor:
            case Gx2Cmd::ClearDepthStencilEx:
            case Gx2Cmd::CopyColorBufferToScanBuffer:
                flushDeferredStreamOut();
                if (cmd.payload.size() < 16) { // the surface is read from guest memory
                    flushStreamOut();
                    break;
                }
                flushStreamOut(cmd.payload[0x24 / 4], cmd.payload[0x20 / 4]);
                flushStreamOut(cmd.payload[0x2C / 4], cmd.payload[0x28 / 4]);
                break;
            case Gx2Cmd::SetVertexSampler:
            case Gx2Cmd::SetPixelSampler:
                flushDeferredStreamOut();
                if (cmd.payload.size() != 3)
                    flushStreamOut();
                break;
            case Gx2Cmd::SetVertexSamplerBorderColor:
            case Gx2Cmd::SetPixelSamplerBorderColor:
            case Gx2Cmd::SetStencilMask:
                flushDeferredStreamOut();
                break;
            default:
                flushStreamOut();
                break;
        }
    }

} // namespace Core::Gfx
