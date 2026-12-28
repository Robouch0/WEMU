#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>

#include "gfx/RasterBackend.hpp"

namespace Core::Gfx {
    class ShaderRecipes;

    // Initial synchronous native path. Unsupported state returns to software.
    // Owns a headless Vulkan device; no presentation or game-specific behavior.
    class VulkanRasterBackend final : public RasterBackend {
        public:
            // directDraws records lazily read deferred draws into shared command buffers (see
            // DirectRenderer); false keeps every draw on the per-shape bundle path.
            explicit VulkanRasterBackend(bool retainTextures = true, bool lazyReadback = false, bool directDraws = true);
            ~VulkanRasterBackend() override;
            // Backends created from now on note what they compile in the ShaderRecipes of this game.
            // Called once at startup, with the canonical path of its executable.
            static void recordRecipesOf(const std::string &executable);
            struct Prepared {
                    std::size_t total{}, done{}, failed{}; // pipelines; done counts the failed ones
                    std::size_t stored{}; // whose shaders an earlier run had already compiled
            };
            // State words of a PipelineRecipe whose draws are not known: opaque triangles in plain formats.
            // Without a color target, they only write depth.
            static std::vector<std::uint32_t> plainState(unsigned attributes, unsigned targets);
            // Compiles every pipeline of the recipes, so that a session finds them in the caches. Those
            // after the first `played` ones are not added to the pipeline cache, which each session
            // reads whole: only their shaders and the driver's own cache are left for it.
            // `progress` is called about ten times a second with the pipelines done and their
            // number; returning false stops once those being compiled are finished.
            Prepared prepare(const ShaderRecipes &recipes, std::size_t played, unsigned threads, const std::function<bool(std::size_t, std::size_t)> &progress);
            std::optional<RasterResult> render(const RasterDraw &draw) override;
            std::optional<RasterResult> renderDeferred(const RasterDraw &draw) override;
            std::shared_ptr<RasterReadback> residentTarget(std::span<const std::uint8_t> pixels, unsigned width, unsigned height, unsigned pitch,
                                                           ColorFormat format, const ClearedImage *cleared = nullptr) override;
            bool supportsRenderedTextures() const override { return true; }
            bool supportsRenderedTargets() const override { return true; }
            bool supportsDepth() const override { return true; }
            bool supportsStencil() const override { return true; }
            bool supportsPoints() const override { return true; }
            bool supportsFloatTargets() const override { return true; }
            bool supportsVertexStage() const override { return true; }
            bool supportsBlockTextures() const override { return true; }
            bool supportsStreamOut() const override { return true; }
            std::optional<StreamOutResult> streamOut(const StreamOutDraw &draw) override;
            std::shared_ptr<StreamOutReadback> streamOutDeferred(const StreamOutDraw &draw) override;
            bool supportsRenderedMipLevels() const override;
            const std::string &lastError() const noexcept;
            std::uint64_t completedDraws() const noexcept;
            std::uint64_t reusedDraws() const noexcept;
            std::uint64_t retainedTargetDraws() const noexcept;
            std::uint64_t retainedTextureUploads() const noexcept;
            std::uint64_t residentTextureCopies() const noexcept;
            // Draws that bound vertex arrays kept on the GPU by an earlier draw with the same owner.
            std::uint64_t residentVertexHits() const noexcept;
            // Draws that sampled a rendered array, cube or mip chain copied by an earlier draw.
            std::uint64_t assembledTextureHits() const noexcept;
            // Assembled arrays updated in place: only the layers rendered since were copied again.
            std::uint64_t assembledTextureRefreshes() const noexcept;
            // Split passes rendered as extra attachments of the draw's last pass.
            std::uint64_t fusedColorPasses() const noexcept;
            std::uint64_t directTextureBindings() const noexcept;
            std::uint64_t directTextureBytes() const noexcept;
            std::uint64_t targetUploadTransfers() const noexcept;
            // Direct draws whose target was a deferred clear (ClearedImage), cleared on the GPU.
            std::uint64_t targetClears() const noexcept;
            // Direct draws whose depth was a pending clear (RasterDraw::Depth::clear), cleared on the GPU.
            std::uint64_t depthClears() const noexcept;
            // Direct draws that continued the previous draw's render pass.
            std::uint64_t mergedRenderPasses() const noexcept;
            // Completed transient attachments recycled after all users released them.
            std::uint64_t reusedTargetImages() const noexcept;
            std::uint64_t targetCopyTransfers() const noexcept;
            std::uint64_t fullOverwriteDraws() const noexcept;
            std::uint64_t residentTargetCopies() const noexcept;
            std::uint64_t readbackTransfers() const noexcept;
            std::uint64_t pipelineCreations() const noexcept;
            // Pipelines created from what an earlier run stored: their driver binary, or their
            // compiled shaders on macOS.
            std::uint64_t storedPipelineHits() const noexcept;
            std::uint64_t queueSubmissions() const noexcept;
            std::uint64_t submittedCommandBuffers() const noexcept;
            std::uint64_t submissionWaits() const noexcept;
            std::uint64_t sharedTextureUploads() const noexcept;
            std::uint64_t sharedTextureHits() const noexcept;
            std::uint64_t sharedTextureBytes() const noexcept;

        private:
            std::optional<RasterResult> renderImpl(const RasterDraw &draw, bool deferReadback);
            struct Impl;
            std::unique_ptr<Impl> m_impl;
    };
} // namespace Core::Gfx
