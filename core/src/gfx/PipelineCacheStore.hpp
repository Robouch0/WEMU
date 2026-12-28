/*
** EPITECH PROJECT, 2026
** core
** File description:
** PipelineCacheStore -- VkPipelineCache contents kept across sessions
*/

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <vulkan/vulkan.h>

namespace Core::Gfx::PipelineCacheStore {
#ifdef __APPLE__
    inline constexpr bool kEnabled = true;
    // Configure once at startup, before creating the replay worker. Without `reuse`, load() returns
    // nothing: MoltenVK compiles every library of the data one after the other while loading it, a
    // minute of black screen when macOS does not have them any more (see MetalShaderCache).
    void selectExecutable(const std::string &path, bool reuse = true);
#else
    inline constexpr bool kEnabled = false;
#endif
    // On macOS, MoltenVK keeps its SPIR-V -> MSL conversions in the pipeline cache data, so seeding
    // a new session with the last one's data skips SPIRV-Cross on first draws. The file lives in the
    // private SPIR-V cache directory (SpirvCompiler::defaultCacheDirectory(), empty disables) and is
    // used only if its header names this exact device and driver build. Elsewhere load() returns
    // nothing and store() does nothing: sessions start with an empty cache, as before.
    [[nodiscard]] std::vector<std::uint8_t> load(const std::string &directory, const VkPhysicalDeviceProperties &device);
    void store(const std::string &directory, const VkPhysicalDeviceProperties &device, const std::vector<std::uint8_t> &data);
} // namespace Core::Gfx::PipelineCacheStore
