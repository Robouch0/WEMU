#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <initializer_list>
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

    };

    // One captured GX2 call: its type plus a raw snapshot of the integer (r3..r10) and float
    // (f1..f8) argument registers. The replay stage interprets these per command type.
    // payload: for uniform uploads (SetVertexUniformReg/Block) the pointed-to data is snapshotted
    // AT CALL TIME — the game reuses stack/ring memory immediately, so reading the pointers at
    // replay (end of frame) yields garbage.
    // Payload words of a captured command. Copies share one buffer, so display lists splice
    // recorded commands into every frame without copying payloads; writers detach first.
    // A frame stream splices views instead (borrowFrom): they reference the recorded list's words
    // without touching its reference count, while the stream keeps the list alive. Copying or
    // moving a view yields an ordinary shared reference, so a view never outlives its stream.
    class Gx2Payload {
        public:
            Gx2Payload() = default;
            Gx2Payload(std::vector<std::uint32_t> words) :
                m_words(words.empty() ? nullptr : std::make_shared<std::vector<std::uint32_t>>(std::move(words)))
            {
            }
            Gx2Payload(std::initializer_list<std::uint32_t> words) : Gx2Payload(std::vector<std::uint32_t>(words)) {}
            Gx2Payload(const Gx2Payload &other) : m_words(other.owned()) {}
            Gx2Payload(Gx2Payload &&other) noexcept : m_words(other.m_owner ? other.owned() : std::move(other.m_words)) { other.clear(); }
            Gx2Payload &operator=(const Gx2Payload &other)
            {
                if (this != &other) {
                    m_words = other.owned();
                    m_owner = nullptr;
                }
                return *this;
            }
            Gx2Payload &operator=(Gx2Payload &&other) noexcept
            {
                if (this != &other) {
                    m_words = other.m_owner ? other.owned() : std::move(other.m_words);
                    m_owner = nullptr;
                    other.clear();
                }
                return *this;
            }
            // Become a view of `owner`'s words; `owner` must outlive this payload unchanged.
            void borrowFrom(const Gx2Payload &owner) noexcept
            {
                const auto &source = owner.m_owner ? *owner.m_owner : owner;
                m_words = source.m_words ? std::shared_ptr<std::vector<std::uint32_t>>(std::shared_ptr<void>(), source.m_words.get()) : nullptr;
                m_owner = source.m_words ? &source : nullptr;
            }

            [[nodiscard]] const std::vector<std::uint32_t> &words() const noexcept { return m_words ? *m_words : empty_(); }
            operator const std::vector<std::uint32_t> &() const noexcept { return words(); }
            [[nodiscard]] std::size_t size() const noexcept { return m_words ? m_words->size() : 0; }
            [[nodiscard]] bool empty() const noexcept { return !size(); }
            // Whether another payload still holds these words (overwrite() would allocate). A view
            // (no reference of its own: use_count() is 0) never owns them.
            [[nodiscard]] bool shared() const noexcept { return m_words && m_words.use_count() != 1; }
            [[nodiscard]] const std::uint32_t *data() const noexcept { return words().data(); }
            [[nodiscard]] const std::uint32_t *begin() const noexcept { return data(); }
            [[nodiscard]] const std::uint32_t *end() const noexcept { return data() + size(); }
            [[nodiscard]] const std::uint32_t &operator[](std::size_t index) const noexcept { return (*m_words)[index]; }
            // Writable element access detaches like mutate(); hot loops should call mutate() once.
            [[nodiscard]] std::uint32_t &operator[](std::size_t index) { return mutate()[index]; }
            [[nodiscard]] std::uint32_t *data() { return mutate().data(); }
            bool operator==(const Gx2Payload &other) const noexcept { return m_words.get() == other.m_words.get() || words() == other.words(); }

            // A buffer of its own to write: shared words are copied first.
            std::vector<std::uint32_t> &mutate()
            {
                if (!m_words)
                    m_words = std::make_shared<std::vector<std::uint32_t>>();
                else if (shared())
                    m_words = std::make_shared<std::vector<std::uint32_t>>(*m_words);
                m_owner = nullptr;
                return *m_words;
            }
            // `count` words of its own to overwrite completely: shared words are not copied.
            std::vector<std::uint32_t> &overwrite(std::size_t count)
            {
                if (!m_words || shared())
                    m_words = std::make_shared<std::vector<std::uint32_t>>(count);
                else
                    m_words->resize(count);
                m_owner = nullptr;
                return *m_words;
            }
            void clear() noexcept
            {
                m_words.reset();
                m_owner = nullptr;
            }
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
            std::shared_ptr<std::vector<std::uint32_t>> owned() const noexcept { return m_owner ? m_owner->m_words : m_words; }
            std::shared_ptr<std::vector<std::uint32_t>> m_words;
            const Gx2Payload *m_owner{}; // set for views: the payload whose words they reference
    };

    // Display lists splice tens of thousands of commands into every frame, so the layout is kept
    // small (96 bytes): GX2 only takes single-precision arguments, which f1..f8 hold exactly.
    struct Gx2Command {
            Gx2Cmd type{};
            std::array<std::uint32_t, 8> gpr{}; // r3..r10
            std::array<float, 8> fpr{}; // f1..f8
            std::uint32_t callerLr{0}; // guest LR at capture time; diagnostic metadata, not frame content
            Gx2Payload payload;
    };

    struct Gx2BufferSnapshot {
            std::uint32_t address{};
            std::size_t bytes{};
            Gx2Payload data; // raw guest byte order, padded to whole words
            std::uint64_t hash{}; // identity of these bytes: a new version whenever they change
    };

    class Gx2CommandStream {
        public:
            void push(const Gx2Command &cmd) { m_commands.push_back(cmd); }
            void append(std::span<const Gx2Command> commands) { m_commands.insert(m_commands.end(), commands.begin(), commands.end()); }
            // Splice a recorded display list: its payloads are referenced, not counted per command
            // (MK8 splices ~34k commands per frame), and the stream keeps the list alive instead.
            void append(const std::shared_ptr<const std::vector<Gx2Command>> &list)
            {
                if (!list || list->empty())
                    return;
                m_lists.push_back(list);
                for (const auto &command: *list) {
                    auto &copy = m_commands.emplace_back();
                    copy.type = command.type;
                    copy.gpr = command.gpr;
                    copy.fpr = command.fpr;
                    copy.callerLr = command.callerLr;
                    copy.payload.borrowFrom(command.payload);
                }
            }
            void clear() noexcept
            {
                m_commands.clear();
                m_buffers.clear();
                m_lists.clear();
            }
            std::vector<Gx2BufferSnapshot> &bufferSnapshots() noexcept { return m_buffers; }
            const std::vector<Gx2BufferSnapshot> &bufferSnapshots() const noexcept { return m_buffers; }

            [[nodiscard]] std::size_t size() const noexcept { return m_commands.size(); }
            [[nodiscard]] bool empty() const noexcept { return m_commands.empty(); }
            [[nodiscard]] const std::vector<Gx2Command> &commands() const noexcept { return m_commands; }
            // For the pre-replay fix-up pass (uniform-block payloads are re-read at frame end).
            [[nodiscard]] std::vector<Gx2Command> &mutableCommands() noexcept { return m_commands; }

            // FNV-1a hash over the whole captured frame (command types + argument registers +
            // call-time/refreshed payloads). Two frames with equal hashes produce an identical
            // rasterised image, so the replayer can skip rebuilding the framebuffer and just
            // re-present the previous one. Covers everything snapshotted into the stream; the only
            // uncovered inputs are any vertex/index/texture-image bytes still read live at replay,
            // which can change independently. Submitted buffer versions contribute cached hashes;
            // DrawImage owns its pixel bytes in the payload.
            [[nodiscard]] std::uint64_t contentHash() const noexcept
            {
                std::uint64_t h = 1469598103934665603ull; // FNV-1a offset basis
                const auto mix = [&h](std::uint64_t v) {
                    h ^= v;
                    h *= 1099511628211ull; // FNV prime
                };
                for (const auto &c: m_commands) {
                    mix(static_cast<std::uint64_t>(c.type));
                    for (const auto g: c.gpr)
                        mix(g);
                    for (const auto f: c.fpr)
                        mix(std::bit_cast<std::uint32_t>(f));
                    mix(c.payload.size());
                    for (const auto p: c.payload)
                        mix(p);
                }
                for (const auto &buffer: m_buffers) {
                    mix(buffer.address);
                    mix(buffer.bytes);
                    mix(buffer.hash);
                }
                return h;
            }

            // Whether two captured frames hold what contentHash covers, equal. Unlike the hash it
            // stops at the first difference, a few commands in when the frames differ (a moving
            // camera changes the first uniform upload), and shared payloads compare by identity.
            [[nodiscard]] bool sameContent(const Gx2CommandStream &other) const noexcept
            {
                if (m_commands.size() != other.m_commands.size() || m_buffers.size() != other.m_buffers.size())
                    return false;
                for (std::size_t i = 0; i < m_commands.size(); ++i) {
                    const auto &a = m_commands[i], &b = other.m_commands[i];
                    if (a.type != b.type || a.gpr != b.gpr || !(a.payload == b.payload))
                        return false;
                    for (std::size_t f = 0; f < a.fpr.size(); ++f)
                        if (std::bit_cast<std::uint32_t>(a.fpr[f]) != std::bit_cast<std::uint32_t>(b.fpr[f]))
                            return false;
                }
                for (std::size_t i = 0; i < m_buffers.size(); ++i)
                    if (m_buffers[i].address != other.m_buffers[i].address || m_buffers[i].bytes != other.m_buffers[i].bytes ||
                        m_buffers[i].hash != other.m_buffers[i].hash)
                        return false;
                return true;
            }

            // Number of recorded draw calls — a quick health metric for a captured frame.
            [[nodiscard]] std::size_t drawCount() const noexcept
            {
                std::size_t n = 0;
                for (const auto &c: m_commands)
                    if (c.type == Gx2Cmd::DrawEx || c.type == Gx2Cmd::DrawIndexedEx || c.type == Gx2Cmd::DrawImage)
                        n++;
                return n;
            }

        private:
            std::vector<Gx2Command> m_commands;
            std::vector<Gx2BufferSnapshot> m_buffers;
            std::vector<std::shared_ptr<const std::vector<Gx2Command>>> m_lists; // owners of spliced payload views
    };

    // Process-wide capture buffer (one GPU command queue is emulated).
    Gx2CommandStream &gx2Stream();

} // namespace Core::Gfx
