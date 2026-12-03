#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <span>
#include <vector>

// GX2 command capture.
//
// The first stage of GX2->Vulkan: instead of executing GPU work, the GX2 HLE records each draw /
// clear / state-change / present call into an ordered command stream. A later stage walks this
// stream and replays it onto the Vulkan renderer. Capturing first (and unit-testing it) lets us
// build and validate the translation incrementally, decoupled from the CPU-side boot.

namespace Core::Gfx {
    // Attribute buffer slots of GX2SetAttribBuffer.
    inline constexpr std::size_t kAttribBuffers = 16;

    enum class Gx2Cmd : std::uint32_t {
        Init,
        SetContextState,
        SetColorBuffer,
        SetDepthBuffer,
        ClearColor,
        ClearDepthStencilEx,
        ClearBuffersEx,
        SetViewport,
        SetScissor,
        SetFetchShader,
        SetVertexShader,
        SetPixelShader,
        SetGeometryShader,
        SetAttribBuffer,
        SetVertexUniformBlock,
        SetPixelUniformBlock,
        SetPixelTexture,
        SetPixelSampler,
        SetBlendControl,
        SetColorControl,
        SetDepthStencilControl,
        DrawEx,
        DrawIndexedEx,
        CopyColorBufferToScanBuffer,
        SwapScanBuffers,
        SetVertexUniformReg,
        SetPixelUniformReg,
        SetBlendConstantColor,
        SetTargetChannelMasks,
        SetVertexTexture,
        SetVertexSampler,
        SetPixelSamplerBorderColor,
        SetVertexSamplerBorderColor,
        SetPolygonControl,
        SetRasterizerClipControl,
        SetPolygonOffset,
        SetStencilMask,
        // Library video rendering, ordered with guest GX2 commands. Payload:
        // 16 clip-transform floats, 16 UV-transform floats, then RGBA8 words.
        DrawImage,
        SetStreamOutEnable,
        SetStreamOutBuffer,
        SetStreamOutContext,
        SaveStreamOutContext,
        // Fixed-function alpha test: gpr[0] enable, gpr[1] compare function, fpr[0] reference.
        SetAlphaTest,
        // Alpha to coverage: gpr[0] enable.
        SetAlphaToMask,
        // Cache flush making earlier color or depth writes visible to texture reads: gpr[0] mode.
        Invalidate,
        // GX2SetTVBuffer / GX2SetDRCBuffer: gpr[0] scan target (1 TV, 4 DRC), gpr[1] surface format.
        SetScanBuffer,

    };

    // One captured GX2 call: its type plus a raw snapshot of the integer (r3..r10) and float
    // (f1..f8) argument registers. The replay stage interprets these per command type.
    // payload: for uniform uploads (SetVertexUniformReg/Block) the pointed-to data is snapshotted
    // AT CALL TIME — the game reuses stack/ring memory immediately, so reading the pointers at
    // replay (end of frame) yields garbage.
    // Payload words of a captured command. Copies share one buffer, so recorded display lists
    // keep their payloads without copying them; writers detach first.
    class Gx2Payload {
        public:
            Gx2Payload() = default;
            Gx2Payload(std::vector<std::uint32_t> words) :
                m_words(words.empty() ? nullptr : std::make_shared<std::vector<std::uint32_t>>(std::move(words)))
            {
            }
            Gx2Payload(std::initializer_list<std::uint32_t> words) : Gx2Payload(std::vector<std::uint32_t>(words)) {}

            [[nodiscard]] const std::vector<std::uint32_t> &words() const noexcept { return m_words ? *m_words : empty_(); }
            operator const std::vector<std::uint32_t> &() const noexcept { return words(); }
            [[nodiscard]] std::size_t size() const noexcept { return m_words ? m_words->size() : 0; }
            [[nodiscard]] bool empty() const noexcept { return !size(); }
            // Whether another payload still holds these words (overwrite() would allocate).
            [[nodiscard]] bool shared() const noexcept { return m_words && m_words.use_count() > 1; }
            [[nodiscard]] const std::uint32_t *data() const noexcept { return words().data(); }
            [[nodiscard]] const std::uint32_t *begin() const noexcept { return data(); }
            [[nodiscard]] const std::uint32_t *end() const noexcept { return data() + size(); }
            [[nodiscard]] const std::uint32_t &operator[](std::size_t index) const noexcept { return (*m_words)[index]; }
            // Writable element access detaches like mutate(); hot loops should call mutate() once.
            [[nodiscard]] std::uint32_t &operator[](std::size_t index) { return mutate()[index]; }
            [[nodiscard]] std::uint32_t *data() { return mutate().data(); }
            bool operator==(const Gx2Payload &other) const noexcept { return m_words == other.m_words || words() == other.words(); }

            // A buffer of its own to write: shared words are copied first.
            std::vector<std::uint32_t> &mutate()
            {
                if (!m_words)
                    m_words = std::make_shared<std::vector<std::uint32_t>>();
                else if (m_words.use_count() > 1)
                    m_words = std::make_shared<std::vector<std::uint32_t>>(*m_words);
                return *m_words;
            }
            // `count` words of its own to overwrite completely: shared words are not copied.
            std::vector<std::uint32_t> &overwrite(std::size_t count)
            {
                if (!m_words || m_words.use_count() > 1)
                    m_words = std::make_shared<std::vector<std::uint32_t>>(count);
                else
                    m_words->resize(count);
                return *m_words;
            }
            void clear() noexcept { m_words.reset(); }
            void resize(std::size_t count) { mutate().resize(count); }
            void reserve(std::size_t count) { mutate().reserve(count); }
            void push_back(std::uint32_t word) { mutate().push_back(word); }
            template<typename Iterator>
            void assign(Iterator first, Iterator last)
            {
                *this = Gx2Payload(std::vector<std::uint32_t>(first, last));
            }

        private:
            static const std::vector<std::uint32_t> &empty_() noexcept
            {
                static const std::vector<std::uint32_t> none;
                return none;
            }
            std::shared_ptr<std::vector<std::uint32_t>> m_words;
    };

    // Recorded display lists are spliced into frames by reference, but captures still copy the
    // commands they record; the layout stays small (88 bytes): GX2 only takes single-precision
    // arguments, which f1..f8 hold exactly.
    struct Gx2Command {
            Gx2Cmd type{};
            std::array<std::uint32_t, 8> gpr{}; // r3..r10
            std::array<float, 8> fpr{}; // f1..f8
            std::uint32_t callerLr{0}; // guest LR at capture time; diagnostic metadata, not frame content
            Gx2Payload payload;
    };

    constexpr bool isUniformBlock(Gx2Cmd type) { return type == Gx2Cmd::SetVertexUniformBlock || type == Gx2Cmd::SetPixelUniformBlock; }
    // The commands that select which guest buffers a frame reads or produces (Gx2BufferSnapshots).
    constexpr bool isBufferCommand(Gx2Cmd type)
    {
        return type == Gx2Cmd::SetContextState || type == Gx2Cmd::SetStreamOutBuffer || type == Gx2Cmd::SetAttribBuffer ||
               type == Gx2Cmd::DrawIndexedEx;
    }
    // Color targets laid out row by row: only those are meant to be read by the CPU.
    constexpr bool isLinearTileMode(std::uint32_t mode) { return mode <= 1 || mode == 16; }
    // The commands that select a linear color target to draw into or clear.
    inline bool isLinearTargetCommand(const Gx2Command &command)
    {
        return (command.type == Gx2Cmd::SetColorBuffer || command.type == Gx2Cmd::ClearColor || command.type == Gx2Cmd::ClearBuffersEx) &&
               command.payload.size() >= 16 && isLinearTileMode(command.payload[12]);
    }
    // A uniform block's guest range: (address, size in words), the key of its frame-end snapshot.
    constexpr std::uint64_t uniformBlockKey(const Gx2Command &command)
    {
        return (std::uint64_t(command.gpr[2]) << 32) | std::min<std::uint32_t>(command.gpr[1] / 4, 0x1000);
    }

    struct Gx2CommandList;
    // Commands [begin, end) of `list`'s own commands, in submission order. While a list is being
    // recorded, and in a frame stream, nullptr stands for the recording's (stream's) own commands.
    struct Gx2CommandRun {
            const Gx2CommandList *list{};
            std::size_t begin{}, end{};
            bool operator==(const Gx2CommandRun &) const = default;
    };

    // A completed display list, immutable once recorded. Lists it called while being recorded are
    // referenced, not copied: `runs` interleaves its own commands with the runs of those lists,
    // which `calls` keeps alive. It also notes what frame-end passes need, so that calls to it do
    // not rescan its commands.
    struct Gx2CommandList {
            explicit Gx2CommandList(std::vector<Gx2Command> recorded, std::vector<Gx2CommandRun> order = {},
                                    std::vector<std::shared_ptr<const Gx2CommandList>> called = {}) :
                commands(std::move(recorded)), runs(std::move(order)), calls(std::move(called))
            {
                if (runs.empty() && calls.empty() && !commands.empty())
                    runs.push_back({nullptr, 0, commands.size()});
                for (auto &run: runs) {
                    if (!run.list)
                        run.list = this;
                    size += run.end - run.begin;
                    for (std::size_t i = run.begin; i < run.end; ++i)
                        draws += run.list->commands[i].type == Gx2Cmd::DrawEx || run.list->commands[i].type == Gx2Cmd::DrawIndexedEx;
                }
                for (std::size_t i = 0; i < commands.size(); ++i) {
                    if (isUniformBlock(commands[i].type))
                        uniformBlocks.push_back(static_cast<std::uint32_t>(i));
                    if (isBufferCommand(commands[i].type))
                        bufferCommands.push_back(static_cast<std::uint32_t>(i));
                    if (isLinearTargetCommand(commands[i]))
                        linearTargets.push_back(static_cast<std::uint32_t>(i));
                }
            }
            Gx2CommandList(const Gx2CommandList &) = delete; // runs point into this list
            Gx2CommandList &operator=(const Gx2CommandList &) = delete;
            // Every uniform-block binding it submits, called lists included (possibly repeated).
            template<typename Visit>
            void forEachUniformBlock(Visit &&visit) const
            {
                for (const auto index: uniformBlocks)
                    visit(commands[index]);
                for (const auto &called: calls)
                    called->forEachUniformBlock(visit);
            }
            // Every isLinearTargetCommand command it submits, like forEachUniformBlock.
            template<typename Visit>
            void forEachLinearTarget(Visit &&visit) const
            {
                for (const auto index: linearTargets)
                    visit(commands[index]);
                for (const auto &called: calls)
                    called->forEachLinearTarget(visit);
            }

            std::vector<Gx2Command> commands; // its own commands
            std::vector<Gx2CommandRun> runs;
            std::vector<std::shared_ptr<const Gx2CommandList>> calls;
            std::vector<std::uint32_t> uniformBlocks; // indices of its own uniform-block bindings
            std::vector<std::uint32_t> bufferCommands; // indices of its own isBufferCommand commands, ascending
            std::vector<std::uint32_t> linearTargets; // indices of its own isLinearTargetCommand commands
            std::size_t size{}; // commands submitted, called lists included
            std::uint32_t draws{};
    };

    struct Gx2BufferSnapshot {
            std::uint32_t address{};
            std::size_t bytes{};
            Gx2Payload data; // raw guest byte order, padded to whole words
            std::uint64_t hash{}; // identity of these bytes: a new version whenever they change
    };

    // One frame's commands. Called display lists are referenced rather than copied (Mario Kart 8
    // splices ~34k recorded commands per frame); sequence() walks them in submission order.
    // commands()/mutableCommands() expose one flat vector instead, copying spliced lists into it
    // first: they serve tests and diagnostics, not the per-frame paths.
    class Gx2CommandStream {
        private:
            using Segment = Gx2CommandRun; // list == nullptr: m_commands

        public:
            class Iterator {
                public:
                    using value_type = Gx2Command;
                    using difference_type = std::ptrdiff_t;
                    Iterator() = default;
                    Iterator(const Gx2CommandStream *stream, std::size_t segment) : m_stream(stream), m_segment(segment) { enter(); }
                    const Gx2Command &operator*() const noexcept { return *m_at; }
                    const Gx2Command *operator->() const noexcept { return m_at; }
                    Iterator &operator++() noexcept
                    {
                        if (++m_at == m_end) {
                            ++m_segment;
                            enter();
                        }
                        return *this;
                    }
                    Iterator operator++(int) noexcept
                    {
                        auto copy = *this;
                        ++*this;
                        return copy;
                    }
                    bool operator==(const Iterator &other) const noexcept { return m_at == other.m_at; }

                private:
                    void enter() noexcept
                    {
                        m_at = m_end = nullptr;
                        if (!m_stream)
                            return;
                        if (m_stream->m_lists.empty()) {
                            // No spliced list: the stream is m_commands, one segment.
                            if (m_segment == 0 && !m_stream->m_commands.empty()) {
                                m_at = m_stream->m_commands.data();
                                m_end = m_at + m_stream->m_commands.size();
                            }
                            return;
                        }
                        for (; m_segment < m_stream->m_segments.size(); ++m_segment) {
                            const auto &segment = m_stream->m_segments[m_segment];
                            const auto *base = segment.list ? segment.list->commands.data() : m_stream->m_commands.data();
                            if (segment.end > segment.begin) {
                                m_at = base + segment.begin;
                                m_end = base + segment.end;
                                return;
                            }
                        }
                    }
                    const Gx2CommandStream *m_stream{};
                    std::size_t m_segment{};
                    const Gx2Command *m_at{}, *m_end{};
            };
            struct Sequence {
                    const Gx2CommandStream *stream;
                    Iterator begin() const { return {stream, 0}; }
                    Iterator end() const { return {}; }
            };

            void push(const Gx2Command &cmd) { push(Gx2Command(cmd)); }
            void push(Gx2Command &&cmd)
            {
                m_commands.push_back(std::move(cmd));
                if (!m_lists.empty())
                    extendDirect(m_commands.size() - 1);
            }
            void append(std::span<const Gx2Command> commands)
            {
                for (const auto &command: commands)
                    push(command);
            }
            // Splice a recorded list by reference; the stream keeps it alive.
            void append(const std::shared_ptr<const Gx2CommandList> &list)
            {
                if (!list || !list->size)
                    return;
                if (m_lists.empty()) {
                    m_segments.clear();
                    if (!m_commands.empty())
                        m_segments.push_back({nullptr, 0, m_commands.size()});
                }
                m_lists.push_back(list);
                for (const auto &run: list->runs)
                    if (run.end > run.begin)
                        m_segments.push_back(run);
                m_listCommands += list->size;
            }
            void clear() noexcept
            {
                m_commands.clear();
                m_buffers.clear();
                m_lists.clear();
                m_segments.clear();
                m_listCommands = 0;
                m_uniforms.clear();
            }
            std::vector<Gx2BufferSnapshot> &bufferSnapshots() noexcept { return m_buffers; }
            const std::vector<Gx2BufferSnapshot> &bufferSnapshots() const noexcept { return m_buffers; }

            [[nodiscard]] std::size_t size() const noexcept { return m_commands.size() + m_listCommands; }
            [[nodiscard]] bool empty() const noexcept { return !size(); }
            [[nodiscard]] Sequence sequence() const noexcept { return {this}; }
            [[nodiscard]] const std::vector<Gx2Command> &commands() const
            {
                flatten();
                return m_commands;
            }
            [[nodiscard]] std::vector<Gx2Command> &mutableCommands()
            {
                flatten();
                return m_commands;
            }

            // Uniform blocks are bound before the title fills them (the GPU reads them at
            // submission), so each block range is read again at frame end, once per frame:
            // replay takes these words instead of a binding's call-time payload.
            std::map<std::uint64_t, Gx2Payload> &uniformSnapshots() noexcept { return m_uniforms; }
            [[nodiscard]] const Gx2Payload &uniformBlock(const Gx2Command &command) const noexcept
            {
                const auto found = m_uniforms.find(uniformBlockKey(command));
                return found == m_uniforms.end() ? command.payload : found->second;
            }
            // Every uniform-block binding, without walking spliced lists' other commands.
            template<typename Visit>
            void forEachUniformBlock(Visit &&visit) const
            {
                for (const auto &command: m_commands)
                    if (isUniformBlock(command.type))
                        visit(command);
                for (const auto &list: m_lists)
                    list->forEachUniformBlock(visit);
            }
            // Every isLinearTargetCommand command (possibly repeated), without walking spliced
            // lists' other commands.
            template<typename Visit>
            void forEachLinearTarget(Visit &&visit) const
            {
                for (const auto &command: m_commands)
                    if (isLinearTargetCommand(command))
                        visit(command);
                for (const auto &list: m_lists)
                    list->forEachLinearTarget(visit);
            }

            // The isBufferCommand commands in submission order, without walking spliced lists'
            // other commands.
            template<typename Visit>
            void forEachBufferCommand(Visit &&visit) const
            {
                const auto direct = [&](std::size_t begin, std::size_t end) {
                    for (std::size_t i = begin; i < end; ++i)
                        if (isBufferCommand(m_commands[i].type))
                            visit(m_commands[i]);
                };
                if (m_lists.empty()) {
                    direct(0, m_commands.size());
                    return;
                }
                for (const auto &segment: m_segments) {
                    if (!segment.list) {
                        direct(segment.begin, segment.end);
                        continue;
                    }
                    const auto &indices = segment.list->bufferCommands;
                    for (auto at = std::lower_bound(indices.begin(), indices.end(), segment.begin); at != indices.end() && *at < segment.end; ++at)
                        visit(segment.list->commands[*at]);
                }
            }

            // FNV-1a hash over the whole captured frame (command types + argument registers +
            // call-time payloads + frame-end uniform snapshots). Two frames with equal hashes
            // produce an identical rasterised image, so the replayer can skip rebuilding the
            // framebuffer and just re-present the previous one. Covers everything snapshotted into
            // the stream; the only uncovered inputs are any vertex/index/texture-image bytes still
            // read live at replay, which can change independently. Submitted buffer versions
            // contribute cached hashes; DrawImage owns its pixel bytes in the payload.
            [[nodiscard]] std::uint64_t contentHash() const noexcept
            {
                std::uint64_t h = 1469598103934665603ull; // FNV-1a offset basis
                const auto mix = [&h](std::uint64_t v) {
                    h ^= v;
                    h *= 1099511628211ull; // FNV prime
                };
                const auto words = [&](const Gx2Payload &payload) {
                    mix(payload.size());
                    for (const auto p: payload)
                        mix(p);
                };
                for (const auto &c: sequence()) {
                    mix(static_cast<std::uint64_t>(c.type));
                    for (const auto g: c.gpr)
                        mix(g);
                    for (const auto f: c.fpr)
                        mix(std::bit_cast<std::uint32_t>(f));
                    words(c.payload);
                }
                for (const auto &buffer: m_buffers) {
                    mix(buffer.address);
                    mix(buffer.bytes);
                    mix(buffer.hash);
                }
                for (const auto &[key, payload]: m_uniforms) {
                    mix(key);
                    words(payload);
                }
                return h;
            }

            // Whether two captured frames hold what contentHash covers, equal. Unlike the hash it
            // stops at the first difference, and lists spliced at the same place in both frames
            // compare by identity.
            [[nodiscard]] bool sameContent(const Gx2CommandStream &other) const noexcept
            {
                if (size() != other.size() || m_buffers.size() != other.m_buffers.size() || m_uniforms.size() != other.m_uniforms.size())
                    return false;
                for (std::size_t i = 0; i < m_buffers.size(); ++i)
                    if (m_buffers[i].address != other.m_buffers[i].address || m_buffers[i].bytes != other.m_buffers[i].bytes ||
                        m_buffers[i].hash != other.m_buffers[i].hash)
                        return false;
                for (auto a = m_uniforms.begin(), b = other.m_uniforms.begin(); a != m_uniforms.end(); ++a, ++b)
                    if (a->first != b->first || !(a->second == b->second))
                        return false;
                const auto same = [](const Gx2Command &a, const Gx2Command &b) {
                    if (a.type != b.type || a.gpr != b.gpr || !(a.payload == b.payload))
                        return false;
                    for (std::size_t f = 0; f < a.fpr.size(); ++f)
                        if (std::bit_cast<std::uint32_t>(a.fpr[f]) != std::bit_cast<std::uint32_t>(b.fpr[f]))
                            return false;
                    return true;
                };
                const bool segmented = !m_lists.empty() && !other.m_lists.empty() && m_segments.size() == other.m_segments.size();
                if (segmented && std::ranges::equal(m_segments, other.m_segments, [](const Segment &a, const Segment &b) {
                        return (a.list != nullptr) == (b.list != nullptr) && a.end - a.begin == b.end - b.begin;
                    })) {
                    for (std::size_t i = 0; i < m_segments.size(); ++i) {
                        const auto &a = m_segments[i], &b = other.m_segments[i];
                        if (a.list && a == b)
                            continue;
                        const auto *x = (a.list ? a.list->commands.data() : m_commands.data()) + a.begin;
                        const auto *y = (b.list ? b.list->commands.data() : other.m_commands.data()) + b.begin;
                        for (std::size_t n = 0; n < a.end - a.begin; ++n)
                            if (!same(x[n], y[n]))
                                return false;
                    }
                    return true;
                }
                return std::ranges::equal(sequence(), other.sequence(), same);
            }

            // Number of recorded draw calls — a quick health metric for a captured frame.
            [[nodiscard]] std::size_t drawCount() const noexcept
            {
                std::size_t n = 0;
                for (const auto &c: sequence())
                    if (c.type == Gx2Cmd::DrawEx || c.type == Gx2Cmd::DrawIndexedEx || c.type == Gx2Cmd::DrawImage)
                        n++;
                return n;
            }

        private:
            void extendDirect(std::size_t index)
            {
                if (!m_segments.empty() && !m_segments.back().list && m_segments.back().end == index)
                    ++m_segments.back().end;
                else
                    m_segments.push_back({nullptr, index, index + 1});
            }
            // Copies spliced lists into m_commands, which then holds the whole stream.
            void flatten() const
            {
                if (m_lists.empty())
                    return;
                std::vector<Gx2Command> flat;
                flat.reserve(size());
                for (const auto &command: sequence())
                    flat.push_back(command);
                m_commands = std::move(flat);
                m_lists.clear();
                m_segments.clear();
                m_listCommands = 0;
            }

            mutable std::vector<Gx2Command> m_commands; // direct commands, or the flattened stream
            std::vector<Gx2BufferSnapshot> m_buffers;
            mutable std::vector<std::shared_ptr<const Gx2CommandList>> m_lists; // spliced lists, kept alive
            mutable std::vector<Segment> m_segments; // submission order, while m_lists is not empty
            mutable std::size_t m_listCommands{};
            std::map<std::uint64_t, Gx2Payload> m_uniforms;
    };

    // Process-wide capture buffer (one GPU command queue is emulated).
    Gx2CommandStream &gx2Stream();

} // namespace Core::Gfx
