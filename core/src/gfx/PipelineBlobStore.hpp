#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace Core::Gfx {
    // Driver pipeline binaries kept across runs, one file per pipeline. Building a Vulkan pipeline
    // compiles its shaders for the GPU, which takes up to hundreds of milliseconds for large guest
    // shaders; feeding the stored VkPipelineCache data back makes the driver skip that compile.
    // The driver validates the data, so a stale or mismatched blob only costs a recompile.
    // Blobs are megabytes each: past the capacity, the least recently used ones are deleted.
    class PipelineBlobStore {
        public:
            // An empty directory disables the store. The directory is created private (0700);
            // an existing one owned by someone else or readable by others is not used.
            explicit PipelineBlobStore(const std::string &directory, std::uint64_t capacityBytes = defaultCapacity());
            ~PipelineBlobStore();
            PipelineBlobStore(const PipelineBlobStore &) = delete;
            PipelineBlobStore &operator=(const PipelineBlobStore &) = delete;

            bool enabled() const noexcept { return m_directory >= 0; }
            // The stored blob for this key, or empty. A hit marks the blob as recently used.
            std::vector<std::byte> load(std::uint64_t key) const;
            // Replaces the blob atomically: concurrent readers see the old or the new file.
            void store(std::uint64_t key, std::span<const std::byte> data) const;

            // WEMU_PIPELINE_CACHE_DIR (empty disables), else $XDG_CACHE_HOME/wemu/pipelines or
            // ~/.cache/wemu/pipelines.
            static std::string defaultDirectory();
            // WEMU_PIPELINE_CACHE_MB, else 4 GiB.
            static std::uint64_t defaultCapacity();
            // Points the NVIDIA driver's own shader cache at a private directory beside the default
            // one, sized like it. Must run before the process creates a Vulkan instance.
            static void configureDriverCache();
            // Bytes of blobs in the directory, as last counted or tracked by this store.
            std::uint64_t storedBytes() const;

        private:
            // Deletes the least recently used blobs down to three quarters of the capacity.
            void evict() const;
#ifdef _WIN32
            std::string m_cachePath;
#endif
            int m_directory{-1};
            std::uint64_t m_capacity;
            mutable std::mutex m_mutex;
            mutable std::uint64_t m_bytes{};
    };

    // FNV-1a over raw bytes, chainable: pass the previous result as the seed.
    std::uint64_t hashBytes(const void *data, std::size_t size, std::uint64_t seed = 0xCBF29CE484222325ull) noexcept;
} // namespace Core::Gfx
