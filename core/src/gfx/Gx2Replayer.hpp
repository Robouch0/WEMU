#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "gfx/BackgroundWorkers.hpp"
#include "gfx/Gx2CommandStream.hpp"
#include "gfx/LatteShaderLowering.hpp"
#include "gfx/LatteVsInterp.hpp"
#include "gfx/RasterBackend.hpp"
#include "gfx/RasterWorkers.hpp"
#include "gfx/TextureSampler.hpp"

namespace Core {
    class Memory;
}

class Renderer; // global (core/src/gfx/Renderer.hpp)

// GX2 -> framebuffer replay (first stage of GX2->Vulkan presentation).
//
// MK8's menu frame is a compositing chain: draws render into offscreen colour buffers (each
// sampling UI textures or the previous buffer), and the final buffer is copied to the scan
// buffer. The replayer emulates the chain on the CPU: draws rasterize into per-surface-view
// backings for CPU-produced render targets, so MK8's same-address/different-view targets do not
// corrupt each other. CopyColorBufferToScanBuffer transfers the selected view into m_fb. Vertex
// shader execution handles placed UI where supported; unsupported draws fall back to captured
// position/uv heuristics. The bound texture is sampled with nearest-neighbour + alpha blending.
// Original tiled/BC assets are approximated but decoded by format where implemented.
// The framebuffer is handed to Renderer::flip_tv.
// Frame-building is pure (no Vulkan) so it is unit-testable.

namespace Core::Gfx {

    class Gx2Replayer {
            std::array<TextureSampler, 18> m_pixelSamplers{}, m_vertexSamplers{};

        public:
            static constexpr std::uint32_t kWidth = 1280;
            static constexpr std::uint32_t kHeight = 720;
            static constexpr std::uint32_t kDrcWidth = 854;
            static constexpr std::uint32_t kDrcHeight = 480;

            // A count of one retains the serial reference path. Zero selects the default.
            void setRasterWorkerCount(unsigned count, std::uint64_t minPixels = 32768)
            {
                m_rasterWorkers.reset();
                m_rasterWorkerCount = count;
                m_parallelMinPixels = minPixels;
            }

            // Diagnostic: compare every Nth eligible triangle with serial execution.
            // Zero disables comparison; unmatched output aborts replay.
            void setRasterVerificationInterval(std::uint64_t interval) { m_rasterVerifyEvery = interval; }
            [[nodiscard]] std::uint64_t verifiedRasterTriangles() const noexcept { return m_verifiedRasterTriangles; }

            // Processes all commands in the stream; rebuilds the framebuffer on each present
            // command. mem grants access to guest surfaces — without it only clears are replayed.
            // Once the first `checkpoint` commands are done, calls `reached` and goes on: from then
            // on, deliverCheckpoint() may run alongside.
            void replay(const Gx2CommandStream &stream, Core::Memory *mem = nullptr, std::size_t checkpoint = 0,
                        const std::function<void()> &reached = {});
            // The CPU may read linear color targets once the GPU has drawn them. Copies those of
            // the frame before the last replayed one to guest memory, then prepares the ones `next`
            // binds. The GPU is still drawing the last frame, so waiting for that one would stop
            // the guest at every present. Called between two replays, while the guest is stopped.
            void syncLinearTargets(const Gx2CommandStream &next, Core::Memory &mem);
            // Waits for the GPU to draw the linear targets of the commands before the checkpoint, and
            // copies them to guest memory without waiting for the rest of the frame.
            void deliverCheckpoint(Core::Memory &mem);

            [[nodiscard]] const std::vector<std::uint8_t> &framebuffer() const noexcept { return m_fb; }
            // A TV image whose pixels are still on their way from the GPU.
            class DeferredScan {
                public:
                    bool ready(std::chrono::nanoseconds timeout) const { return m_pixels->ready(timeout); }
                    void finish(std::vector<std::uint8_t> &tv) const { m_convert(m_pixels->pixels(), tv); }

                private:
                    friend class Gx2Replayer;
                    std::shared_ptr<StagedReadback> m_pixels;
                    std::function<void(std::span<const std::uint8_t>, std::vector<std::uint8_t> &)> m_convert;
            };
            // Lets a replay end before the GPU has finished its TV image: takeDeferredScan() then returns
            // the image that framebuffer() lacks, for finish() to write.
            void setDeferredScan(bool on) noexcept { m_deferScan = on; }
            [[nodiscard]] std::optional<DeferredScan> takeDeferredScan() noexcept { return std::exchange(m_deferredScan, {}); }
            // Swaps the finished TV and GamePad images with the caller's buffers. The next replay
            // rewrites both images completely, whatever buffers it is given.
            void exchangeFramebuffers(std::vector<std::uint8_t> &tv, std::vector<std::uint8_t> &drc) noexcept
            {
                m_fb.swap(tv);
                m_drcFb.swap(drc);
            }
            // GamePad (DRC) scan-out, kDrcWidth*kDrcHeight RGBX. Built only while capture is enabled
            // (a remote GamePad is attached) and empty until the title scans a surface out to the DRC.
            void setDrcCapture(bool on) noexcept { m_drcCapture = on; }
            [[nodiscard]] const std::vector<std::uint8_t> &drcFramebuffer() const noexcept { return m_drcFb; }
            [[nodiscard]] std::uint32_t presentCount() const noexcept { return m_presentCount; }

            // GPU rasterisation (WEMU_GPU=1). When a renderer is supplied, each draw's screen-space
            // triangles are computed on the CPU (reusing all the shader/placement logic) and filled
            // on the GPU instead of by the software rasteriser; the result is read back into m_fb.
            void setGpuRenderer(::Renderer *r) noexcept { m_gpuRenderer = r; }
            void setRasterBackend(std::shared_ptr<RasterBackend> backend) { m_rasterBackend = std::move(backend); }
            // Diagnostic only: compare sampled native draws, then retain native output.
            void setNativeVerificationInterval(std::uint64_t interval) { m_nativeVerifyEvery = interval; }
            [[nodiscard]] std::uint64_t comparedNativeDraws() const noexcept { return m_comparedNativeDraws; }
            // Diagnostic: byte-for-byte reference comparison of every Nth native
            // stream-output pass. Zero disables comparison.
            void setStreamOutVerificationInterval(unsigned interval) { m_streamOutVerifyEvery = interval; }
            [[nodiscard]] std::uint64_t nativeStreamOutPasses() const noexcept { return m_nativeStreamOutPasses; }
            [[nodiscard]] std::uint64_t comparedStreamOutPasses() const noexcept { return m_comparedStreamOutPasses; }
            [[nodiscard]] std::uint64_t streamOutInputReuses() const noexcept { return m_streamOutInputReuses; }
            [[nodiscard]] std::uint64_t deferredStreamOutPasses() const noexcept { return m_deferredStreamOutPasses; }
            // Stream-output passes the CPU shades run on other threads while the replay goes on. By default,
            // WEMU_PARALLEL_REPLAY=1 asks for it.
            void setParallelStreamOut(bool enabled) { m_parallelStreamOut = enabled; }
            [[nodiscard]] std::uint64_t backgroundStreamOutPasses() const noexcept { return m_backgroundStreamOutPasses; }
            [[nodiscard]] std::uint64_t differingNativeDraws() const noexcept { return m_differingNativeDraws; }
            [[nodiscard]] std::uint64_t earlyDepthRejectedFragments() const noexcept { return m_earlyDepthRejectedFragments; }
            [[nodiscard]] std::uint64_t earlyDepthRejectedTriangles() const noexcept { return m_earlyDepthRejectedTriangles; }
            [[nodiscard]] std::uint64_t vertexShaderExecutions() const noexcept { return m_vertexShaderExecutions; }
            [[nodiscard]] std::uint64_t vertexShaderCacheHits() const noexcept { return m_vertexShaderCacheHits; }
            // Draws with a GPU vertex program that reused converted vertex arrays.
            [[nodiscard]] std::uint64_t directVertexReuses() const noexcept { return m_directVertexReuses; }
            void setVertexCacheEnabled(bool enabled) noexcept { m_vertexCacheEnabled = enabled; }

            // GPU render-target graph (the general multi-target compositor). When set, each guest
            // colour buffer becomes a persistent GPU image and draws render into their actual target
            // (offscreen buffers, bloom mips) rather than one flattened scan target; a draw whose
            // bound texture is itself a colour target samples that image directly (render-to-texture).
            void setGpuRenderGraph(bool on) noexcept { m_gpuGraph = on; }

        private:
            std::optional<std::uint64_t> m_nativeVerifyEvery;
            std::uint64_t m_nativeDraws{}, m_comparedNativeDraws{}, m_differingNativeDraws{};
            unsigned m_nativeWorstError{};
            std::uint64_t m_earlyDepthRejectedFragments{};
            std::uint64_t m_earlyDepthRejectedTriangles{};
            std::uint64_t m_vertexShaderExecutions{}, m_vertexShaderCacheHits{}, m_directVertexReuses{};
            bool m_vertexCacheEnabled{true};
            Latte::VertexShaderCache m_vertexShaderCache;
            std::unique_ptr<RasterWorkers> m_rasterWorkers;
            std::unique_ptr<RasterWorkers> m_vertexWorkers; // parallel CPU vertex shading (pre-shading pass)
            unsigned m_rasterWorkerCount{};
            std::uint64_t m_parallelMinPixels{32768};
            std::optional<std::uint64_t> m_rasterVerifyEvery;
            std::uint64_t m_parallelTriangles{}, m_verifiedRasterTriangles{};
            struct Surface {
                    std::uint32_t imagePtr{0};
                    std::uint32_t width{0};
                    std::uint32_t height{0};
                    std::uint32_t pitch{0}; // elements per row
                    std::uint32_t format{0};
                    std::uint32_t tileMode{0};
                    std::uint32_t swizzle{0};
                    std::uint32_t compMap{0x00010203}; // texture-view RGBA selectors, not storage layout
                    std::uint32_t dimension{1}, depth{1}, imageSize{0}, aa{0};
                    std::uint32_t firstMip{0}, firstSlice{0}, sliceCount{1};
                    std::uint32_t mipCount{0};
                    std::uint32_t mipImagePtr{}, mipImageSize{}, viewMipCount{};
                    std::array<std::uint32_t, 13> mipOffsets{};
                    bool operator==(const Surface &) const = default;
            };
            struct SurfaceKey {
                    std::uint32_t imagePtr{0};
                    std::uint32_t width{0};
                    std::uint32_t height{0};
                    std::uint32_t pitch{0};
                    std::uint32_t format{0};
                    std::uint32_t tileMode{0};
                    std::uint32_t swizzle{0};
                    bool operator==(const SurfaceKey &) const = default;
            };
            struct SurfaceKeyHash {
                    std::size_t operator()(const SurfaceKey &k) const noexcept;
            };
            struct Attrib {
                    std::uint32_t addr{0};
                    std::uint32_t stride{0};
                    std::uint32_t size{0};
                    bool operator==(const Attrib &) const = default;
            };
            struct BlendState {
                    bool useAlphaBlend{true};
                    std::uint32_t colorSrcBlend{4}; // SRC_ALPHA
                    std::uint32_t colorDstBlend{5}; // INV_SRC_ALPHA
                    std::uint32_t colorCombine{0}; // ADD
                    std::uint32_t alphaSrcBlend{1}; // ONE
                    std::uint32_t alphaDstBlend{5}; // INV_SRC_ALPHA
                    std::uint32_t alphaCombine{0}; // ADD
            };

            using ClearColor = std::array<float, 4>;
            static void buildClearFrame(std::vector<std::uint8_t> &frame, const ClearColor &clear, unsigned coveredWidth = 0, unsigned coveredHeight = 0);
            // Writes the TV image of `s`, stored at `base`, into `frame` as the scan format asks; returns its
            // nonzero telemetry.
            static std::uint32_t scanOut(const Surface &s, const std::uint8_t *base, const ClearColor &clear, std::uint32_t scanFormat,
                                         std::vector<std::uint8_t> &frame);
            Surface parseSurface(std::uint32_t addr);
            Surface parseSurface(const Gx2Command &cmd); // prefers the call-time struct snapshot
            void dumpSurface(const Surface &s, const char *kind, bool force = false);
            void clearSurface(const Surface &s, const float rgba[4]);
            struct DepthBacking {
                    std::vector<float> pixels;
                    std::shared_ptr<RasterReadback> pending;
                    std::shared_ptr<RasterReadback> copied; // the pending version readDepth() copied to pixels
                    // A clear not yet written to pixels: most cleared depth surfaces are only
                    // rendered on the GPU, so filling the host copy is deferred to its first use.
                    std::optional<float> clear;
                    // Every pixel holds this value; a repeated clear then needs no fill.
                    std::optional<float> uniform;
                    std::optional<std::array<float, 2>> bounds;
                    std::vector<std::uint8_t> stencil;
                    std::shared_ptr<RasterReadback> pendingStencil;
                    std::optional<std::uint8_t> stencilClear;
                    // Color was drawn over this memory since the last depth write: texture reads use
                    // the color. Kept rather than erased, as queued draws may still read the pixels.
                    bool aliasedByColor{};
                    // Identity of the current pixels for the backend's upload cache (snapshotOwner).
                    // Dropped whenever pixels change, so an unchanged depth texture skips re-upload
                    // and byte comparison.
                    std::shared_ptr<const void> version;
                    std::shared_ptr<RasterReadback> snapshot;
                    void changed()
                    {
                        uniform.reset();
                        bounds.reset();
                        version.reset();
                        snapshot.reset();
                    }
                    DepthFormat format{DepthFormat::Float32};
            };
            // The current pixels, which must be here, as a version that keeps them. Built once until they change.
            static const std::shared_ptr<RasterReadback> &depthVersion(DepthBacking &backing);
            // applyClear = false leaves a pending clear in DepthBacking::clear (pixels are stale).
            void dropDepthAliases(const Surface &color);
            void setColorAlias(DepthBacking &backing, bool aliased) const
            {
                m_depthAliases += backing.aliasedByColor != aliased;
                backing.aliasedByColor = aliased;
            }
            mutable std::uint64_t m_depthAliases{}; // advances when liveDepthBacking() may answer differently
            [[nodiscard]] bool liveDepthBacking(const SurfaceKey &key) const;
            DepthBacking *depthBacking(const Surface &s, bool resolve = true, bool applyClear = true) const;
            // Pixels for the CPU to read. A version on the GPU stays the current one: BotW's particles read
            // the depth of every picture, which went back to the GPU for each target of the next draw.
            const std::vector<float> *readDepth(const Surface &s) const;
            // Current versions of an array view's layers when at least one was rendered as its own
            // surface (a pending GPU version); layers never rendered come from guest memory.
            std::vector<std::shared_ptr<RasterReadback>> renderedArrayLayers(const Surface &surface, bool &depthLayers);
            struct CpuLayerVersion {
                    std::uint64_t generation{};
                    std::shared_ptr<const void> owner;
                    std::shared_ptr<RasterReadback> readback;
                    std::size_t bytes{};
            };
            mutable std::unordered_map<SurfaceKey, CpuLayerVersion, SurfaceKeyHash> m_cpuLayerVersions;
            mutable std::uint64_t m_cpuLayerVersionBytes{};
            std::shared_ptr<RasterReadback> cpuLayerVersion(const SurfaceKey &key, std::uint64_t generation, std::shared_ptr<const void> owner,
                                                            const std::function<std::vector<std::uint8_t>()> &build) const;
            // The immutable current bytes of a target whose version is on the CPU, or null.
            std::shared_ptr<RasterReadback> cpuBackingVersion(const Surface &view) const;
            // The guest bytes of a view that was never rendered, laid out like a backing, or null
            // for formats without an exact conversion. Shared until those bytes change.
            std::shared_ptr<RasterReadback> guestVersion(const Surface &view);
            // Level-major current versions of every (level, slice) of a 2D, array or cube view, or
            // empty when none is on the GPU (nor rendered by this draw) or one has no exact version.
            RenderedLayers renderedSubresources(const Surface &surface, unsigned levels);
            // Levels an explicit LOD can select in a view.
            static unsigned viewLevels(const Surface &surface);
            // Whether rendered mip chains are assembled on the GPU.
            bool gpuMipLevels() const;
            void clearDepthSurface(const Surface &s, float depth, unsigned flags, unsigned stencil = 0);
            void drawImage(const Gx2Command &cmd);
            void drawPrimitives(const Gx2Command &cmd, bool indexed, int selectedColor = -1, bool preserveColor = false, bool preserveDepth = false);
            bool streamOut(const Gx2Command &cmd, bool indexed);
            // The bound fetch shader resolved against the attribute buffers once per draw, so
            // fetching a vertex no longer decodes formats, semantics or memory regions.
            struct AttributeFetch {
                    struct Element {
                            std::uint32_t out{}, mask{}, offset{}, stride{}, size{}, address{};
                            std::uint8_t components{}, bytes{};
                            bool fails{}, floating{}, packed1010102{}, integer{}, isSigned{}, scaled{};
                            std::array<std::uint8_t, 16> order{}; // source byte of each little-endian byte
                            // Each component is one word read as is or byte-reversed (every endian
                            // swap whose unit is the component size), so it loads without `order`.
                            bool wordLoad{}, wordSwap{};
                            std::uint8_t kind{}; // decoder for the layout (AttributeKind in the .cpp)
                            std::array<std::uint8_t, 4> select{}; // mask: component 0-3, 4 zero, 5 one, else keep
                            const std::uint8_t *host{}; // set when every in-bounds element is resident
                            std::uint64_t count{}; // vertices (or instances) whose element starts in the buffer
                            std::uint32_t divisor{}; // instances sharing an element; 0: one element per vertex
                    };
                    std::vector<Element> elements;
                    bool valid{};
                    // Instanced draws number their vertices instance * vertexSpan + (index - firstVertex).
                    // vertexSpan is 0 for a single instance, whose vertices keep their guest index.
                    std::uint32_t firstVertex{}, vertexSpan{};
                    std::uint32_t vertexIndex(std::uint32_t vertex) const { return vertexSpan ? firstVertex + vertex % vertexSpan : vertex; }
                    std::uint32_t instanceIndex(std::uint32_t vertex) const { return vertexSpan ? vertex / vertexSpan : 0; }
                    // Position of a vertex in the element's buffer, in strides from its first element.
                    std::uint32_t row(const Element &e, std::uint32_t vertex) const
                    {
                        return !vertexSpan ? vertex : e.divisor ? vertex / vertexSpan / e.divisor : firstVertex + vertex % vertexSpan;
                    }
                    // Lowest and highest row read by vertices low..high.
                    std::pair<std::uint32_t, std::uint32_t> rows(const Element &e, std::uint32_t low, std::uint32_t high) const
                    {
                        if (vertexSpan && !e.divisor && low / vertexSpan != high / vertexSpan)
                            return {firstVertex, firstVertex + vertexSpan - 1};
                        return {row(e, low), row(e, high)};
                    }
            };
            // The vertex numbering of a draw's instances (see AttributeFetch).
            struct Instancing {
                    std::uint32_t firstInstance{}, firstVertex{}, vertexSpan{};
            };
            AttributeFetch prepareAttributeFetch(const Instancing &instancing) const;
            AttributeFetch prepareAttributeFetch() const { return prepareAttributeFetch({}); }
            // version: the submitted snapshot's identity (Gx2BufferSnapshot::hash) when the range
            // is read from one, else 0. Equal versions mean equal bytes.
            const std::uint8_t *bufferBytes(std::uint32_t address, std::size_t bytes = 1, std::uint64_t *version = nullptr) const;
            std::vector<Gx2BufferSnapshot> m_bufferSnapshots;
            // Compact inputs and triangle indices of a draw with a GPU vertex program.
            struct DirectVertices {
                    std::vector<std::array<float, 4>> attributes;
                    std::vector<std::uint32_t> indices;
                    std::uint32_t indexBound{}; // RasterDraw::indexBound of `indices` (0: not computed)
            };
            // DirectVertices reused across draws and frames while the indices, fetch state and
            // guest vertex bytes they were converted from are unchanged.
            struct DirectVertexEntry {
                    std::vector<std::uint32_t> fetchLayout, sourceIndices;
                    std::vector<std::uint32_t> layout; // direct draws: each read element's binding state, source and offset
                    std::array<std::uint32_t, 32> semantics{};
                    std::array<Attrib, kAttribBuffers> attribs{};
                    unsigned attributeStride{}, mode{};
                    bool vertexIndices{}; // the last attribute holds the guest vertex and instance index
                    std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>> sources; // guest ranges read
                    std::vector<std::uint64_t> sourceVersions; // their snapshot versions when compared (0: none)
                    std::uint64_t indexVersion{}; // snapshot version of the index words behind sourceIndices
                    // Draw words that select the index list: count, index type, index address, base vertex.
                    std::array<std::uint32_t, 4> indexDraw{};
                    std::shared_ptr<const DirectVertices> vertices;
                    std::uint32_t validatedFrame{~0u};
                    std::uint64_t streamOutEpoch{};
                    std::uint64_t used{};
                    std::size_t bytes() const;
            };
            // Decoded index lists, kept while the version of the snapshot they were read from holds.
            // Direct-mapped by the draw words that select a list: address, count, type, base vertex
            // and primitive (a strip or fan with restarts becomes a list).
            struct IndexList {
                    std::vector<std::uint32_t> values;
                    std::pair<std::uint32_t, std::uint32_t> range; // smallest and largest index
                    unsigned mode{};
            };
            struct IndexListSlot {
                    std::array<std::uint32_t, 5> source{};
                    std::uint64_t version{};
                    std::shared_ptr<const IndexList> list;
            };
            static constexpr unsigned kIndexListBits = 13;
            std::vector<IndexListSlot> m_indexLists = std::vector<IndexListSlot>(std::size_t{1} << kIndexListBits);
            std::size_t m_indexListBytes{};
            IndexListSlot &indexListSlot(const std::array<std::uint32_t, 5> &source);
            std::shared_ptr<const IndexList> findIndexList(const std::array<std::uint32_t, 5> &source, std::uint64_t version);
            std::shared_ptr<const IndexList> keepIndexList(const std::array<std::uint32_t, 5> &source, std::uint64_t version,
                                                           std::vector<std::uint32_t> &values, unsigned mode);
            std::unordered_map<std::uint64_t, DirectVertexEntry> m_directVertexCache;
            std::unordered_map<std::uint64_t, std::uint8_t> m_directVertexSeen; // key -> sightings, then changes
            // Content hashes of guest ranges read this frame, by address and size. A frame's bytes
            // stay fixed while it replays, except where stream output writes them, so split-screen
            // and shadow passes that draw the same buffers again reuse the first hash. Ranges read
            // from a submitted snapshot also keep their hash across frames while its version holds:
            // static geometry is then hashed once instead of every frame.
            std::uint64_t rangeHash(std::uint32_t address, std::size_t size, const std::uint8_t *bytes, std::uint64_t version = 0);
            std::unordered_map<std::uint64_t, std::uint64_t> m_rangeHashes;
            // Direct-mapped by range: a colliding range only costs its hash again.
            struct VersionHash {
                    std::uint64_t range{~std::uint64_t{0}}, version{}, hash{};
            };
            static constexpr unsigned kVersionHashBits = 14;
            std::vector<VersionHash> m_versionHashes = std::vector<VersionHash>(std::size_t{1} << kVersionHashBits);
            std::uint32_t m_rangeHashFrame{~0u};
            std::uint64_t m_rangeHashEpoch{};
            std::uint64_t m_directVertexBytes{}, m_directVertexClock{};
            // Skinning changes palettes every frame, while its fetched geometry often stays fixed.
            // Validate raw source bytes independently of the shader/constants and retain conversion.
            std::unordered_map<std::uint64_t, DirectVertexEntry> m_streamOutInputs;
            std::uint64_t m_streamOutInputBytes{}, m_streamOutInputReuses{};
            std::uint64_t m_streamOutWriteEpoch{};
            struct PendingStreamOut {
                    std::shared_ptr<StreamOutReadback> result;
                    std::array<std::uint32_t, 4> addresses{}, sizes{};
                    unsigned usedMask{};
            };
            mutable std::vector<PendingStreamOut> m_pendingStreamOut;
            mutable std::size_t m_pendingStreamOutBytes{};
            std::uint64_t m_deferredStreamOutPasses{};
            // Passes shaded by other threads, in submission order, and the ranges they write by address:
            // these overlap neither each other nor those of m_pendingStreamOut.
            struct FrozenTexels;
            struct FrozenTexture;
            struct StreamOutPass;
            mutable std::vector<std::shared_ptr<StreamOutPass>> m_backgroundStreamOut;
            struct BackgroundOutput {
                    std::uint64_t begin, end;
                    const StreamOutPass *pass;
            };
            mutable std::vector<BackgroundOutput> m_backgroundOutputs;
            std::uint64_t m_backgroundStreamOutPasses{};
            std::optional<bool> m_parallelStreamOut;
            // Versions the passes of this frame read, so that they share one copy.
            std::vector<std::pair<std::weak_ptr<RasterReadback>, std::shared_ptr<FrozenTexels>>> m_frozenVersions;
            [[nodiscard]] std::shared_ptr<FrozenTexels> frozenVersion(const std::shared_ptr<RasterReadback> &version);
            [[nodiscard]] std::shared_ptr<FrozenTexels> frozenGuest(const Surface &surface);
            [[nodiscard]] bool freezeTexture(FrozenTexture &texture, const Surface &surface, bool texels, bool levels);
            // Starts the pass on other threads and moves the output buffers past it. False when it must run
            // now: it reads something that cannot be kept, or draws are bound to its outputs.
            bool startStreamOut(const AttributeFetch &fetch, unsigned first, unsigned count, std::array<std::vector<std::uint8_t>, 4> &buffers);
            void finishStreamOut(StreamOutPass &pass) const;
            // Delivers every pending pass, those the GPU runs, or those that wrote into a range or a surface.
            void flushStreamOut() const;
            void flushDeferredStreamOut() const;
            void flushStreamOut(std::uint32_t address, std::uint64_t bytes) const;
            void flushStreamOut(const Surface &surface) const;
            void flushStreamOutBefore(const Gx2Command &cmd, const Gx2CommandStream &stream) const;
            std::shared_ptr<const DirectVertices> streamOutInputs(const AttributeFetch &fetch, unsigned first, unsigned count,
                                                                  unsigned firstInstance);
            // Guest byte ranges [address, address + size) the fetch plan reads for vertices
            // low..high, merged; false when a read is not resident in one host range.
            static bool directVertexSources(const AttributeFetch &fetch, unsigned outputs, std::uint32_t low, std::uint32_t high,
                                            std::vector<std::pair<std::uint32_t, std::uint32_t>> &ranges);
            bool fetchAttributes(const AttributeFetch &fetch, std::uint32_t vertex, std::span<std::array<float, 4>> out) const
            {
                return fetchAttributes(fetch, vertex, out, this);
            }
            // `reader` reads the elements without host bytes; null: they fail.
            static bool fetchAttributes(const AttributeFetch &fetch, std::uint32_t vertex, std::span<std::array<float, 4>> out,
                                        const Gx2Replayer *reader);
            bool fetchAttributes(std::uint32_t vertex, std::span<std::array<float, 4>> out) const
            {
                return fetchAttributes(prepareAttributeFetch(), vertex, out);
            }
            void copyToScanBuffer(const Surface &s);
            void copyToDrcBuffer(const Surface &s);
            void maybeDumpFrame();
            [[nodiscard]] std::array<std::uint8_t, 4> blendTexel(const std::array<std::uint8_t, 4> &src, const std::uint8_t *dst,
                                                                 const BlendState &blend) const;
            static bool useViewBacking();
            // WEMU_NATIVE_RESIDENT_TARGETS=1: native results stay on the GPU until read.
            static bool residentTargets();
            static bool deferredReadback();
            // The pending native version of a surface, for binding it on the GPU (null: CPU bytes).
            [[nodiscard]] const std::shared_ptr<RasterReadback> *renderedVersion(const Surface &s) const;
            static SurfaceKey makeSurfaceKey(const Surface &s);
            std::vector<std::uint8_t> &viewBacking(const Surface &s);
            void resolveViewBacking(const Surface &s) const;
            // Materializes pending targets; with `within`, only those stored inside these surfaces.
            void resolvePendingBackings(std::span<const Surface> within = {}) const;
            [[nodiscard]] const std::vector<std::uint8_t> *findViewBacking(const Surface &s) const;
            [[nodiscard]] static std::array<std::uint8_t, 4> sampleViewBacking(const Surface &s, std::span<const std::uint8_t> backing, float u,
                                                                               float v);
            // Where the texels of a 2D view are read, found once for all of them.
            struct TexelSource {
                    // Guest: tiled guest memory. Rendered: linear rows of a target drawn here. Feedback: the same,
                    // chosen by the caller whatever the view says.
                    enum class Kind : std::uint8_t { Guest, Rendered, Feedback } kind{};
                    bool linear{}; // guest memory written here without tiles
                    std::span<const std::uint8_t> rendered;
                    std::span<const float> depth; // when not empty, replaces every other source
                    const Core::Memory *memory{}; // null: `guest` holds the image's bytes
                    std::span<const std::uint8_t> guest;
                    [[nodiscard]] const std::uint8_t *bytes(const Surface &s, std::uint64_t offset, std::uint32_t size) const;
            };
            [[nodiscard]] TexelSource texelSource(const Surface &s) const;

            // Nearest-neighbour sample of a guest surface at normalized uv (RGBA out, 0..255).
            std::array<std::uint8_t, 4> sample(const Surface &s, float u, float v) const;
            static std::array<std::uint8_t, 4> sample(const Surface &s, float u, float v, const TexelSource &source);
            // A whole UNORM slice decoded from guest memory exactly as sampleTexture reads each texel
            // (component-mapped floats appended to `values`); false when sampleTexture would read
            // another source for it (a rendered or depth backing, float or special formats).
            bool decodeUnormSlice(const Surface &slice, unsigned width, unsigned height, std::vector<float> &values) const;
            std::array<float, 4> sampleTexture(const Surface &s, const TextureSampler &sampler, float u, float v, float layer = 0,
                                               const std::vector<std::uint8_t> *feedback = nullptr, bool gather = false,
                                               const std::vector<float> *depthFeedback = nullptr) const;
            // sampleTexture() of a 2D view whose source is known.
            static std::array<float, 4> sampleTexels(const Surface &s, const TextureSampler &sampler, float u, float v, bool gather,
                                                     const TexelSource &source);
            static bool supportsGather(const Surface &surface, const TextureSampler &sampler);

            // Decode a whole guest surface to a linear RGBA8 image (reuses sample() per texel, so it
            // shares the untiling / BC / format handling) for upload to the GPU rasteriser.
            void decodeTextureToRgba(const Surface &s, std::vector<std::uint8_t> &out, std::uint32_t &tw, std::uint32_t &th) const;

            // WEMU_PROJ_FIX=1: every collapsing UI/menu draw reads one shared screen-projection whose
            // X/Y scale rows are uploaded as zero, so the shader maps every pane to a single point.
            // This detects that projection in the register file (by its z/w rows) and synthesises the
            // missing X/Y rows so the whole menu places at once. Scale is WEMU_PROJ_SCALE-tunable.
            void repairProjection();

            ::Renderer *m_gpuRenderer{nullptr}; // non-null => GPU rasterisation path
            std::shared_ptr<RasterBackend> m_rasterBackend;
            bool m_gpuGraph{false}; // true => route draws through the multi-target render graph
            std::uint32_t m_gpuScanAddr{0}; // colour buffer copied to the TV scan-out this frame (graph mode)
            std::vector<float> m_gpuTri; // current draw's triangles, interleaved x,y,u,v
            std::vector<std::uint8_t> m_texScratch; // decoded-texture scratch for GPU upload
            // Decoded-texture cache (GPU path), keyed by guest image address. Decoding a tiled/BC
            // surface to RGBA8 is as costly as sampling it per pixel, so without this the GPU path
            // pays a full CPU decode of every texture — including the 1280x720 render-target reads —
            // on every frame and ends up slower than the software rasteriser. Guest textures are
            // static for the menu (and in GPU mode the CPU never writes the colour buffers), so a
            // decode-once cache is safe here; a later multi-target design keeps them on the GPU.
            struct DecodedTex {
                    std::vector<std::uint8_t> rgba;
                    std::uint32_t w = 0, h = 0;
            };
            std::unordered_map<std::uint32_t, DecodedTex> m_texCache;
            // Guest bytes compared only when stores may have reached them: an entry is trusted
            // once two comparisons saw the same write generation, and re-compared periodically.
            struct WriteValidation {
                    std::optional<std::uint64_t> generation;
                    bool trusted{};
                    std::uint32_t comparedFrame{};
            };
            bool unchangedSinceValidation(WriteValidation &validation, std::uint32_t address, std::size_t bytes, std::uint64_t stagger) const;
            void validated(WriteValidation &validation, std::uint32_t address, std::size_t bytes, bool unchanged) const;
            struct ArraySnapshot {
                    std::vector<float> r32;
                    std::vector<std::uint8_t> blocks;
                    Surface surface;
                    std::vector<std::uint8_t> source, rgba;
                    std::uint32_t validatedFrame{~0u}; // source compared against guest memory during this present
                    // Alias checks passed at this backing layout and count of CPU-written images
                    // (which only grows): while both hold, later presents skip the checks.
                    std::uint64_t checkedBackings{};
                    std::size_t checkedCpuWrites{};
                    WriteValidation writes;
            };
            std::vector<std::shared_ptr<ArraySnapshot>> m_arraySnapshots;
            // Arrays found to alias rendered or CPU-written surfaces, under the same validity as a
            // snapshot's alias checks: every draw sampling them would otherwise rescan all backings.
            struct ArrayRejection {
                    Surface surface;
                    std::uint64_t backings{};
                    std::size_t cpuWrites{};
            };
            std::vector<ArrayRejection> m_arrayRejections;
            // Whether no layer of an array was ever a render target, valid for one backing layout.
            // Material arrays are bound by hundreds of draws: probing their layers each time added up.
            struct GuestArray {
                    Surface surface;
                    bool guest{};
            };
            std::unordered_multimap<std::uint32_t, GuestArray> m_guestArrays;
            std::uint64_t m_guestArrayLayout{};
            bool guestArray(const Surface &surface);
            // renderedSubresources() of a view, reused while the versions of its images hold: BotW's
            // terrain samples the same 32 height images from every draw.
            struct RenderedChain {
                    Surface surface;
                    unsigned levels{};
                    std::uint64_t checkedLayout{~0ull}; // no view had a backing at this m_backingLayout
                    std::vector<Surface> views; // level-major, empty until one of them has a backing
                    std::vector<const std::uint64_t *> versions; // their m_backingVersions
                    std::vector<std::uint64_t> seen{}; // the values `layers` was built from
                    std::uint64_t depthAliases{};
                    std::uint32_t checkedFrame{}, usedFrame{};
                    bool guestLayers{}; // guest bytes are compared again in each frame
                    RenderedLayers layers;
            };
            std::unordered_multimap<std::uint32_t, RenderedChain> m_renderedChains;
            std::uint32_t m_renderedChainSweep{};
            // The 2D view of one (level, slice), as mipSnapshot() and rendering address it.
            std::optional<Surface> subresourceView(const Surface &surface, unsigned level, unsigned layer) const;
            // Decoded texels of a guest 3D texture, reused while its bytes are unchanged.
            struct VolumeSnapshot {
                    Surface surface;
                    std::uint64_t layout{};
                    std::vector<std::uint8_t> source;
                    std::vector<float> texels;
            };
            std::unordered_multimap<std::uint32_t, std::shared_ptr<const VolumeSnapshot>> m_volumeSnapshots;
            std::shared_ptr<const VolumeSnapshot> volumeSnapshot(const Surface &surface);
            struct MipSnapshot;
            // Vertex textures decoded for the software vertices of one draw or stream-out pass, whose
            // bindings are fixed. A failed decode is not retried for each vertex.
            struct VertexTextures {
                    std::array<std::shared_ptr<MipSnapshot>, 18> mips{};
                    std::array<std::shared_ptr<const VolumeSnapshot>, 18> volumes{};
                    std::array<bool, 18> mipChecked{}, volumeChecked{};
                    // resolveVertexTexture() ran: sampling only reads, from any thread.
                    std::array<bool, 18> resolved{};
            };
            void resolveVertexTexture(VertexTextures &textures, unsigned resource);
            bool sampleVertexTexture(VertexTextures &textures, unsigned resource, unsigned sampler, const std::array<float, 4> &coords,
                                     std::array<float, 4> &rgba);
            bool fetchVertexTexture(VertexTextures &textures, const LatteVsInterp::TextureRequest &request, std::array<float, 4> &rgba);
            template<class Sample, class Levels>
            static bool fetchVertexView(const Surface &surface, const TextureSampler &sampler, const LatteVsInterp::TextureRequest &request,
                                        std::array<float, 4> &rgba, Sample &&sample, Levels &&levels);
            static std::array<float, 4> sampleVolumeSnapshot(const VolumeSnapshot *volume, const Surface &surface, const TextureSampler &sampler,
                                                             float u, float v, float w);
            // Guest bytes of the images passes read, kept while they do not change.
            struct GuestCopy {
                    std::uint32_t address{};
                    std::shared_ptr<FrozenTexels> texels;
                    WriteValidation writes;
            };
            std::vector<GuestCopy> m_guestCopies;
            // Raw canonical bytes of an array whose layers all live in view backings, packed layer
            // after layer without row padding. Rebuilt when any layer is written again.
            struct DecodedTexture;
            struct LayerSnapshot {
                    Surface surface;
                    std::uint64_t generation{};
                    std::shared_ptr<const std::vector<std::uint8_t>> bytes;
                    // Decoded guest layers, kept alive so their addresses in `generation` stay unique.
                    std::vector<std::shared_ptr<DecodedTexture>> guestLayers;
            };
            std::vector<LayerSnapshot> m_layerSnapshots;
            // Evicted snapshots still owned by an upload keep their identity (and GPU image).
            struct RetainedLayerSnapshot {
                    Surface surface;
                    std::uint64_t generation{};
                    std::weak_ptr<const std::vector<std::uint8_t>> bytes;
            };
            std::vector<RetainedLayerSnapshot> m_retainedLayerSnapshots;
            std::shared_ptr<const std::vector<std::uint8_t>> layerSnapshot(const Surface &surface);
            std::optional<Surface> arraySlice(const Surface &surface, unsigned relative) const;
            Surface attachmentSurface(const Surface &surface) const;
            std::optional<Surface> mipSurface(const Surface &surface, unsigned level) const;
            struct WrittenSurface;
            struct MipSnapshot {
                    Surface surface;
                    unsigned levelCount{}, validatedFrame{};
                    std::uint64_t generation{};
                    std::vector<Surface> levels;
                    std::vector<std::vector<float>> texels;
                    std::vector<std::vector<std::uint8_t>> blockTexels;
                    bool blocksOnly{}, hasRenderedSources{};
                    std::size_t writtenSurfaceCount{};
                    // Rendered-source checks passed at this m_surfaceWrites and bound color target.
                    std::uint64_t checkedSurfaceWrites{~0ull}, checkedColorBytes{};
                    // Each slice range's write record (or none), resolved while the table of
                    // written surfaces has this many entries; records are never removed.
                    std::vector<const WrittenSurface *> sliceWritten;
                    std::size_t sliceWrittenCount{~std::size_t{0}};
                    std::uint32_t checkedColor{};
                    WriteValidation baseWrites, mipWrites;
                    std::size_t bytes() const
                    {
                        auto total = source.size();
                        for (const auto &level: texels)
                            total += level.size() * sizeof(float);
                        for (const auto &level: blockTexels)
                            total += level.size();
                        return total;
                    }
                    std::vector<RasterDraw::Texture::MipLevel> mips;
                    std::vector<std::uint8_t> source;
                    // Image range of every (level, slice) view: lets a later lookup in the same frame
                    // recheck writes and feedback without recomputing the views.
                    std::vector<std::pair<std::uint32_t, std::uint32_t>> sliceRanges;
                    // Per (level, slice): 1 + the rendered slice's write count when decoded, 0 if not
                    // rendered. A later snapshot of the view copies the texels of unchanged slices.
                    std::vector<std::uint64_t> sliceVersions;
            };
            std::vector<std::shared_ptr<MipSnapshot>> m_mipSnapshots;
            std::unordered_multimap<unsigned, std::weak_ptr<MipSnapshot>> m_retainedMipSnapshots;
            std::shared_ptr<MipSnapshot> mipSnapshot(const Surface &surface, bool includeMips, bool blocksOnly = false);
            static bool sampleMipSnapshot(const MipSnapshot &snapshot, const TextureSampler &sampler, const std::array<float, 4> &coords,
                                          float cubeIndex, bool explicitLod, std::array<float, 4> &rgba);
            std::shared_ptr<ArraySnapshot> arraySnapshot(const Surface &surface);
            // Base-level sample() output for guest-memory textures (tiled/compressed), keyed by
            // view and validated against source snapshots so unchanged textures decode once.
            struct DecodedTexture {
                    std::uint64_t used{};
                    std::uint32_t validatedFrame{~0u};
                    WriteValidation writes;
                    std::vector<std::uint8_t> source;
                    std::vector<std::uint8_t> rgba;
                    std::vector<float> floating; // component-mapped signed normalized or float-format texels
                    std::vector<std::uint8_t> blocks;
                    std::size_t bytes() const { return source.size() + rgba.size() + floating.size() * sizeof(float) + blocks.size(); }
            };
            struct DecodedKey {
                    SurfaceKey surface;
                    std::uint32_t format{}, componentMap{}, imageSize{};
                    bool blocksOnly{}, floatTexels{};
                    bool operator==(const DecodedKey &) const = default;
            };
            struct DecodedKeyHash {
                    std::size_t operator()(const DecodedKey &key) const
                    {
                        return SurfaceKeyHash{}(key.surface) ^ (std::size_t(key.format) << 16) ^ std::size_t(key.componentMap) ^
                               std::size_t(key.imageSize) ^ std::size_t(key.blocksOnly) ^ (std::size_t(key.floatTexels) << 1);
                    }
            };
            std::unordered_map<DecodedKey, std::shared_ptr<DecodedTexture>, DecodedKeyHash> m_decodedTextures;
            std::unordered_map<DecodedKey, std::weak_ptr<DecodedTexture>, DecodedKeyHash> m_retainedDecodedTextures;
            std::uint64_t m_decodedBytes{}, m_decodedClock{};
            // floatTexels: component-mapped RGBA32F texels of a non-RGBA8 color format, in `floating`.
            std::shared_ptr<DecodedTexture> decodedTexture(const Surface &surface, bool blocksOnly = false, bool floatTexels = false);
            // `renderedSlices` is set when a slice came from a render target instead of guest memory.
            // One Z slice of a volume as a 2D surface naming the pixels drawn to it. Thick tiles mix the
            // guest bytes of four slices: only slicedElementOffset() on the volume locates those.
            static std::optional<Surface> volumeSlice(const Surface &volume, unsigned slice);
            std::vector<float> volumeTexels(const Surface &surface, bool *renderedSlices = nullptr) const;

            ClearColor m_clear{0.0f, 0.0f, 0.0f, 1.0f}; // RGBA, 0..1
            bool m_deferScan{false};
            std::optional<DeferredScan> m_deferredScan;
            std::vector<std::uint8_t> m_fb; // RGBX, kWidth*kHeight*4
            std::uint32_t m_presentCount{0};
            std::uint32_t m_richestTris{0}; // most triangles seen in one frame (WEMU_FB_DUMP_RICH)

            // Guest memory, read-only: reads through a writable view would count as stores (see
            // Memory::watchWrites). The few paths that render into guest memory use m_writableMem.
            const Core::Memory *m_mem{nullptr};
            Core::Memory *m_writableMem{nullptr};
            Surface m_color; // bound colour target
            Surface m_depth;
            std::array<Surface, 8> m_colorBuffers{};
            bool m_depthTest{}, m_depthWrite{}, m_stencilTest{};
            std::optional<std::uint32_t> m_stencilControl;
            std::optional<std::array<std::uint32_t, 2>> m_stencilMasks;
            unsigned m_depthCompare{7};
            mutable std::unordered_map<SurfaceKey, DepthBacking, SurfaceKeyHash> m_depthBackings;
            std::uint32_t m_colorTarget{0}; // GX2 render target slot for the bound colour target
            Surface m_texture; // texture selected by the current pixel shader
            std::array<Surface, 18> m_pixelTextures{}, m_vertexTextures{};
            Surface m_lastScan; // last surface scanned out to the TV (re-presented when a frame swaps without a copy)
            Surface m_lastDrcScan; // same for the GamePad
            std::vector<std::uint8_t> m_drcFb; // RGBX, kDrcWidth*kDrcHeight*4
            bool m_drcCapture{};
            Surface m_lastDrawColor; // colour target used by the most recent replayed draw in this frame
            std::array<BlendState, 8> m_blend{};
            std::array<std::uint8_t, 4> m_blendConstant{0, 0, 0, 0};
            std::array<std::uint32_t, 8> m_channelMask{0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF};
            std::uint32_t m_targetBlendEnable{0xFF};
            bool m_colorWriteEnable{true};
            bool m_multiWriteEnable{};
            unsigned m_polygonControl{};
            // Fixed-function alpha test (SX_ALPHA_TEST_CONTROL/SX_ALPHA_REF) and alpha to coverage.
            bool m_alphaTest{}, m_alphaToMask{};
            // Scan buffer formats (GX2SetTVBuffer/GX2SetDRCBuffer): SRGB ones encode the copied image.
            std::uint32_t m_tvScanFormat{0x1A}, m_drcScanFormat{0x1A};
            unsigned m_alphaFunction{7};
            float m_alphaReference{};
            // The effective test: alpha to coverage on single-sample targets keeps alpha >= 0.5.
            [[nodiscard]] std::pair<unsigned, float> alphaTestState() const
            {
                return m_alphaTest ? std::pair{m_alphaFunction, m_alphaReference} : m_alphaToMask ? std::pair{6u, .5f} : std::pair{7u, 0.f};
            }
            std::array<float, 5> m_polygonOffset{};
            bool m_rasterizerEnabled{true}, m_zClipEnabled{true}, m_halfZ{}; // GX2Init enables Z clipping
            // Vertex-shader uniform registers (GX2SetVertexUniformReg). MK8's UI places its unit
            // quads with a matrix in c0..c3; m_regsFresh marks regs written since the last draw.
            float m_vsRegs[256]{};
            bool m_regsFresh{false};
            // A shader's bytecode (empty = unsupported), interned per guest GX2VertexShader or
            // GX2PixelShader address, with the results of the lookups draws make for it: hashing
            // and comparing whole programs in each cache cost milliseconds per MK8 race frame.
            // What a stream-output program reads and writes.
            struct StreamOutTraits {
                    bool uniformOnly{true}; // fetches only read uniform blocks
                    bool known{true}; // every other fetch samples one of the texture units
                    // Units sampled at the base level, at the level the program asks, or asked for their size.
                    std::uint32_t texels{}, levels{}, sizes{};
                    unsigned buffers{}; // output buffers written
            };
            struct ShaderProgram {
                    std::vector<std::uint32_t> words;
                    std::optional<StreamOutTraits> streamOut;
                    bool foregroundOnly{}; // a background pass of this program failed: run the next ones at once
                    std::uint32_t sampledResources{}; // see Latte::sampledResources()
                    std::shared_ptr<const Latte::Program> declaration;
                    std::shared_ptr<const Latte::VertexShader> vertexShader;
                    std::map<std::pair<std::array<unsigned, 4>, Latte::UniformBufferWindows>, std::shared_ptr<const Latte::FragmentShader>>
                            streamShaders;
                    std::map<std::pair<unsigned, Latte::UniformBufferWindows>, std::shared_ptr<const Latte::VertexShader>> windowedVertexShaders;
                    std::map<std::pair<unsigned, Latte::UniformBufferWindows>, std::shared_ptr<const Latte::VertexShader>> arrayVertexShaders;
                    // Per translation and index attribute slot.
                    std::map<std::pair<std::shared_ptr<const Latte::VertexShader>, unsigned>, std::shared_ptr<const Latte::VertexShader>>
                            indexedVertexShaders;
                    std::optional<bool> colorOnlyEffects, rejectsEveryPixel;
                    // Resource types (three bits each), onlyColorZero, colorExport, position register, front face, linear inputs.
                    std::map<std::tuple<std::uint64_t, bool, unsigned, unsigned, unsigned, unsigned>, std::shared_ptr<const Latte::FragmentShader>>
                            fragmentShaders;
                    // The same without onlyColorZero.
                    std::map<std::tuple<std::uint64_t, unsigned, unsigned, unsigned, unsigned>, std::shared_ptr<const Latte::FragmentShader>>
                            scalarShaders;
                    // Resource types, color slots, position register, scalar reference, front face, linear inputs: all targets in one pass.
                    std::map<std::tuple<std::uint64_t, std::vector<unsigned>, unsigned, bool, unsigned, unsigned>,
                             std::shared_ptr<const Latte::FragmentShader>>
                            splitShaders;
            };
            using ShaderCache = std::unordered_map<std::uint32_t, std::shared_ptr<ShaderProgram>>;
            // The program of the shader structure at `shader`, captured again when its bytecode changed.
            std::shared_ptr<ShaderProgram> shaderProgram(ShaderCache &cache, std::uint32_t shader, std::uint32_t program, std::uint32_t buffer,
                                                         const char *stage);
            [[nodiscard]] static const std::vector<std::uint32_t> &programWords(const std::shared_ptr<ShaderProgram> &program);
            static const StreamOutTraits &streamOutTraits(ShaderProgram &program);
            // Copies the results of a vertex into the output buffers' records; false when they do not fit.
            static bool storeStreamWrites(const LatteVsInterp::Output &result, unsigned vertex, const std::array<std::uint32_t, 4> &strides,
                                          std::array<std::vector<std::uint8_t>, 4> &buffers, unsigned &written);
            [[nodiscard]] const std::vector<std::uint32_t> &vsProgram() const { return programWords(m_vsShader); }
            [[nodiscard]] const std::vector<std::uint32_t> &psProgram() const { return programWords(m_psShader); }
            [[nodiscard]] static std::shared_ptr<const Latte::Program> declaration(const std::shared_ptr<ShaderProgram> &program);
            [[nodiscard]] std::shared_ptr<const Latte::FragmentShader> fragmentShader(std::span<const Latte::TextureType> resourceTypes,
                                                                                      bool onlyColorZero, unsigned colorExport);
            [[nodiscard]] std::shared_ptr<const Latte::VertexShader> vertexShader(unsigned bufferWindow = 0,
                                                                                  const Latte::UniformBufferWindows &bufferWindows = {});
            [[nodiscard]] std::shared_ptr<const Latte::FragmentShader> splitShader(std::span<const Latte::TextureType> resourceTypes,
                                                                                   bool scalarReference);
            // Color slots of the split draw being replayed, in pass order, and the current pass.
            std::vector<unsigned> m_splitSlots;
            unsigned m_splitIndex{};
            // Set while a split draw replays once with all its targets attached. Such a pass either is
            // submitted whole or leaves every target as it was.
            struct CombinedPass {
                    std::vector<RasterDraw::Attachment> attachments; // m_splitSlots but the last
                    bool submitted{};
            };
            CombinedPass *m_combinedPass{};
            // Whether a combined pass can write this surface, and whether the GPU holds it already.
            static bool combinableTarget(const Surface &color);
            bool combinedTarget(const Surface &color) const;
            void makeTargetResident(const Surface &color);
            [[nodiscard]] RasterDraw::Blend blendOf(unsigned slot) const;
            // Advances whenever rendering may become visible to texture reads: see Texture::feedbackEpoch.
            std::uint64_t m_renderEpoch{1};
            void trackRenderEpoch(const Gx2Command &cmd);
            // Tracks a color target about to be written by a draw.
            void noteColorWrite(const Surface &color);
            // Linear color targets of one frame: see syncLinearTargets().
            struct LinearTarget {
                    Surface surface;
                    // Guest bytes when the frame was submitted. The CPU owns the memory again after
                    // that: if it stored something else since, its bytes are newer than the drawing.
                    std::vector<std::uint8_t> guest;
                    bool drawn{}; // in this frame
                    std::uint64_t written{}; // order of the last write not delivered yet, or 0
                    std::shared_ptr<StagedReadback> staged; // the drawn pixels, on their way from the GPU
                    std::vector<std::uint8_t> pixels; // or already here
            };
            std::vector<LinearTarget> m_linearTargets; // of the frame being replayed
            std::vector<LinearTarget> m_drawnLinearTargets; // of the frame before it
            std::uint64_t m_linearWrites{};
            LinearTarget &linearTarget(const Surface &surface);
            void noteLinearWrite(const Surface &surface);
            void stageLinearTargets();
            // The targets with undelivered writes, in drawing order.
            std::vector<LinearTarget> takeDrawnLinearTargets();
            // Writes their pixels to guest memory, unless the CPU stored something else there.
            // Their `guest` then holds the bytes it replaced, or nothing.
            static void deliverLinearTargets(std::vector<LinearTarget> &drawn, Core::Memory &mem);
            // The frame being replayed must not take these copies for stores of the CPU.
            void expectLinearTargets(const std::vector<LinearTarget> &delivered);
            // Drawn before the checkpoint of the frame being replayed: deliverCheckpoint() owns them.
            std::vector<LinearTarget> m_checkpointTargets;
            bool m_checkpointDelivered{true};
            [[nodiscard]] bool colorOnlyEffects();
            [[nodiscard]] bool decodesSrgb(const Surface &s) const;
            [[nodiscard]] bool rejectsEveryPixel();
            // Current vertex shader + cache keyed by the guest GX2VertexShader struct address.
            std::shared_ptr<ShaderProgram> m_vsShader;
            std::optional<unsigned> m_streamOutVerifyEvery;
            std::uint64_t m_nativeStreamOutPasses{};
            mutable std::uint64_t m_comparedStreamOutPasses{};
            ShaderCache m_vsCache;
            // Vertex uniform BLOCKS (GX2SetVertexUniformBlock): payload snapshots per binding —
            // read through the shader's kcache windows in uniform-block mode.
            std::array<std::vector<std::uint32_t>, 16> m_vsBlocks{};
            // Pixel-shader state is captured separately for diagnostics and future shader replay.
            // The current software path still samples raw textures, but MK8 UI panes use PS
            // colour/mask composition, so the bytecode/uniform stream must be visible per draw.
            float m_psRegs[256]{};
            bool m_psRegsFresh{false};
            std::shared_ptr<ShaderProgram> m_psShader;
            ShaderCache m_psCache;
            // Opt-in translation audit only; no native dispatch authorization.
            std::map<std::pair<std::vector<std::uint32_t>, bool>, Latte::FragmentShader> m_nativeAuditCache;
            Latte::FragmentShaderCache m_fragmentShaderCache;
            std::array<std::vector<std::uint32_t>, 16> m_psBlocks{};
            std::vector<float> m_pixelUniformValues, m_vertexUniformValues; // the draw's gathered constants
            // Lists a draw fills and empties again, kept so that the next one finds their storage. A draw
            // borrows them: one replayed inside another starts from empty ones.
            template<class T>
            class Borrowed {
                public:
                    explicit Borrowed(std::vector<T> &home) : m_home(home), m_list(std::exchange(home, {})) {}
                    Borrowed(const Borrowed &) = delete;
                    Borrowed &operator=(const Borrowed &) = delete;
                    ~Borrowed()
                    {
                        m_list.clear();
                        m_home = std::move(m_list);
                    }
                    std::vector<T> &operator*() noexcept { return m_list; }

                private:
                    std::vector<T> &m_home, m_list;
            };
            struct DrawLists {
                    std::vector<const Surface *> sampled;
                    std::vector<std::pair<std::uint32_t, std::uint32_t>> directSources;
                    std::vector<std::uint64_t> directVersions;
                    std::vector<std::uint32_t> directLayout;
                    std::vector<Latte::TextureType> resourceTypes;
                    std::vector<Latte::TextureBinding> allBindings;
                    std::vector<RasterDraw::Texture> textures;
                    std::vector<std::vector<std::uint8_t>> ownedTextures;
                    std::vector<std::vector<float>> ownedFloatTextures;
                    std::vector<std::shared_ptr<ArraySnapshot>> arrays;
                    std::vector<std::shared_ptr<DecodedTexture>> decodedTextures;
                    std::vector<std::shared_ptr<MipSnapshot>> mipTextures;
                    std::vector<std::pair<const Surface *, const std::vector<std::uint8_t> *>> texelSources;
            } m_drawLists;
            std::array<Attrib, kAttribBuffers> m_attribs{};
            struct StreamOutBuffer {
                    std::uint32_t address{}, size{}, context{}, offset{};
            };
            std::array<StreamOutBuffer, 4> m_streamOutBuffers{};
            std::array<std::uint32_t, 4> m_streamOutStrides{};
            bool m_streamOutEnabled{};
            std::vector<std::pair<std::uint32_t, std::uint32_t>> m_streamOutWrites;
            std::vector<std::uint32_t> m_fetchLayout;
            std::array<std::uint32_t, 32> m_vertexSemantics{0, 1, 2, 3};
            std::uint32_t m_vertexInputCount{4};
            std::uint32_t m_pixelInputCount{4};
            unsigned m_pixelPositionRegister{32};
            // SPI_PS_IN_CONTROL_1 front-face fields, zero when the facing GPR is not written.
            unsigned m_pixelFrontFace{};
            // Bit i: pixel input i is interpolated linearly in screen space (SPI_PS_INPUT_CNTL SEL_LINEAR).
            unsigned m_pixelLinearInputs{};
            // CB_SHADER_MASK: the channels written per color target. Exports are packed over the enabled
            // targets, so with mask F0FF the third export goes to target 3.
            std::uint32_t m_shaderColorMask{0xFFFFFFFFu};
            unsigned colorExportOf(unsigned slot) const
            {
                unsigned exported = 0;
                for (unsigned other = 0; other < slot; ++other)
                    exported += ((m_shaderColorMask >> (other * 4)) & 0xF) != 0;
                return exported;
            }
            std::uint32_t writtenChannels(unsigned slot) const { return m_channelMask[slot] & (m_shaderColorMask >> (slot * 4)) & 0xF; }
            std::array<std::uint32_t, 32> m_vertexOutputSemantics{0, 1, 2, 3};
            std::array<std::uint32_t, 32> m_pixelInputSemantics{0, 1, 2, 3};
            float m_vp[4]{0.0f, 0.0f, static_cast<float>(kWidth), static_cast<float>(kHeight)}; // x,y,w,h
            float m_vpNear{}, m_vpFar{1.f};
            std::int32_t m_scissor[4]{0, 0, kWidth, kHeight}; // x,y,w,h

            // GX2ContextState shadowing: while a context is active the hardware mirrors every state
            // register into it, and GX2SetContextState reloads the whole register set. MK8 switches
            // between TV and DRC contexts mid-frame; without the reload, DRC depth/blend state leaks
            // into the TV passes that follow.
            struct ContextState {
                    Surface color, depth;
                    std::array<Surface, 8> colorBuffers{};
                    bool depthTest{}, depthWrite{}, stencilTest{};
                    std::optional<std::uint32_t> stencilControl;
                    std::optional<std::array<std::uint32_t, 2>> stencilMasks;
                    unsigned depthCompare{7};
                    std::uint32_t colorTarget{};
                    std::array<Surface, 18> pixelTextures{}, vertexTextures{};
                    std::array<TextureSampler, 18> pixelSamplers{}, vertexSamplers{};
                    std::array<BlendState, 8> blend{};
                    std::array<std::uint8_t, 4> blendConstant{};
                    std::array<std::uint32_t, 8> channelMask{};
                    std::uint32_t targetBlendEnable{};
                    bool colorWriteEnable{};
                    bool multiWriteEnable{};
                    unsigned polygonControl{};
                    bool alphaTest{}, alphaToMask{};
                    unsigned alphaFunction{7};
                    float alphaReference{};
                    std::array<float, 5> polygonOffset{};
                    bool rasterizerEnabled{true}, zClipEnabled{true}, halfZ{};
                    std::array<float, 256> vsRegs{}, psRegs{};
                    std::shared_ptr<ShaderProgram> vsShader, psShader;
                    std::vector<std::uint32_t> fetchLayout;
                    std::array<std::vector<std::uint32_t>, 16> vsBlocks{}, psBlocks{};
                    std::array<Attrib, kAttribBuffers> attribs{};
                    std::array<StreamOutBuffer, 4> streamOutBuffers{};
                    std::array<std::uint32_t, 4> streamOutStrides{};
                    bool streamOutEnabled{};
                    std::array<std::uint32_t, 32> vertexSemantics{};
                    std::uint32_t vertexInputCount{4}, pixelInputCount{4};
                    unsigned pixelPositionRegister{32}, pixelFrontFace{}, pixelLinearInputs{};
                    std::uint32_t shaderColorMask{0xFFFFFFFFu};
                    std::array<std::uint32_t, 32> vertexOutputSemantics{}, pixelInputSemantics{};
                    std::array<float, 4> viewport{};
                    float viewportNear{}, viewportFar{};
                    std::array<std::int32_t, 4> scissor{};
            };
            std::unordered_map<std::uint32_t, ContextState> m_contextStates;
            std::uint32_t m_activeContext{0};
            [[nodiscard]] ContextState captureContextState() const;
            void restoreContextState(const ContextState &state);
            void setContextState(std::uint32_t context);

            // Per-frame replay stats (logged around the WEMU_FB_DUMP frame to debug black output).
            struct Stats {
                    std::uint32_t draws{0};
                    std::uint32_t skipNoTarget{0};
                    std::uint32_t skipNoAttrib{0};
                    std::uint32_t skipBadPtr{0};
                    std::uint32_t tris{0};
                    std::uint32_t points{};
                    std::uint64_t pixels{0};
                    std::uint64_t alphaSum{0};
                    std::uint32_t scanPtr{0};
                    std::uint32_t scanNonZero{0};
            } m_stats;
            bool m_dumpSurfaces{false}; // dump every surface touched during the WEMU_FB_DUMP frame
            bool m_trace{false}; // per-draw logging during the WEMU_GX2_TRACE frame
            // Surfaces the CPU replay has rendered into (linear layout) — sampled without untiling
            // even when their GX2 header says tiled.
            std::unordered_set<std::uint32_t> m_cpuWritten;
            struct WrittenSurface {
                    Surface surface;
                    std::uint32_t frame{0};
                    std::uint32_t writes{0};
            };
            std::unordered_map<std::uint32_t, WrittenSurface> m_cpuWrittenSurfaces;
            std::uint64_t m_surfaceWrites{}; // advances with every WrittenSurface::writes
            std::unordered_set<std::uint64_t> m_surfaceAliasTraced;
            mutable std::unordered_map<SurfaceKey, std::vector<std::uint8_t>, SurfaceKeyHash> m_viewBackings;
            // Bumped when a view backing is added or resized (backings are never removed): the
            // guest ranges they cover are unchanged while it holds.
            std::uint64_t m_backingLayout{};
            // Content version of each view backing, bumped by every write path (draws, clears,
            // resolved GPU versions). Textures read from a backing share one upload per version.
            struct BackingOwner {
                    std::uint64_t version{};
                    std::shared_ptr<const int> token;
            };
            mutable std::unordered_map<SurfaceKey, std::uint64_t, SurfaceKeyHash> m_backingVersions;
            mutable std::unordered_map<SurfaceKey, BackingOwner, SurfaceKeyHash> m_backingOwners;
            void touchBacking(const SurfaceKey &key) const { ++m_backingVersions[key]; }
            std::shared_ptr<const void> backingOwner(const SurfaceKey &key) const;
            // Shared zero texels for sized views of null images; replaced (never resized) when too small.
            std::shared_ptr<const std::vector<std::uint8_t>> m_zeroTexels;
            mutable std::unordered_map<SurfaceKey, std::shared_ptr<RasterReadback>, SurfaceKeyHash> m_pendingReadbacks;
            std::unique_ptr<BackgroundWorkers> m_backgroundWorkers; // last: stopped before what the jobs use
    };

} // namespace Core::Gfx
