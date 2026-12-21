#pragma once

#include <algorithm>
#include <cstdint>

#include "gfx/RasterBackend.hpp"

namespace Core::Gfx {
    // Tight image bytes for a validated texture, excluding separately budgeted CPU mips.
    // Overcharging rendered arrays as RGBA32F forces attachment readback and software rasterization.
    inline std::uint64_t nativeTextureBytes(const RasterDraw::Texture &texture)
    {
        if (!texture.blocks.empty())
            return texture.blocks.size();
        const auto elementBytes = [&]() -> unsigned {
            if (texture.rendered || !texture.renderedLayers.empty())
                return texture.renderedDepth ? 4u : colorElementBytes(texture.renderedFormat);
            if (!texture.halfBytes.empty())
                return colorElementBytes(texture.halfFormat);
            if (!texture.rg32Bytes.empty())
                return 8;
            if (!texture.r32.empty() || !texture.r32Bytes.empty() || !texture.r11g11b10Bytes.empty())
                return 4;
            return texture.unorm8.empty() ? 16u : texture.unorm8Channels;
        }();
        const auto levels = texture.renderedLayers.empty() ? 1u : texture.renderedLevels;
        std::uint64_t size = 0;
        auto width = texture.width, height = texture.height;
        for (unsigned level = 0; level < levels; ++level) {
            size += std::uint64_t(width) * height * texture.layers * elementBytes;
            width = std::max(1u, width / 2);
            height = std::max(1u, height / 2);
        }
        return size;
    }
} // namespace Core::Gfx
