#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace Core::Gfx {
    constexpr std::uint32_t triangleCount(std::uint32_t mode, std::uint32_t count)
    {
        switch (mode) {
            case 4:
                return count / 3;
            case 5:
            case 6:
                return count > 2 ? count - 2 : 0;
            case 0x13:
                return count / 4 * 2;
            case 0x14:
                return count > 3 ? (count / 2 - 1) * 2 : 0;
            default:
                return 0;
        }
    }

    // Emit triangle corners as offsets into the submitted index/vertex sequence.
    // Strip winding alternates so face culling agrees with triangle lists.
    template<class Emit>
    void assembleTriangles(std::uint32_t mode, std::uint32_t count, Emit emit)
    {
        switch (mode) {
            case 4: // TRIANGLES
                for (std::uint32_t i = 0; i + 2 < count; i += 3)
                    emit(i, i + 1, i + 2);
                break;
            case 5: // TRIANGLE_FAN
                for (std::uint32_t i = 1; i + 1 < count; ++i)
                    emit(0, i, i + 1);
                break;
            case 6: // TRIANGLE_STRIP
                for (std::uint32_t i = 0; i + 2 < count; ++i)
                    emit(i + (i & 1), i + ((i & 1) ^ 1), i + 2);
                break;
            case 0x13: // QUADS
                for (std::uint32_t i = 0; i + 3 < count; i += 4) {
                    emit(i, i + 1, i + 2);
                    emit(i, i + 2, i + 3);
                }
                break;
            case 0x14: // QUAD_STRIP
                for (std::uint32_t i = 0; i + 3 < count; i += 2) {
                    emit(i, i + 1, i + 3);
                    emit(i, i + 3, i + 2);
                }
                break;
            default: // points and lines have no triangles
                break;
        }
    }

    // An indexed strip or fan restarts at every `restart` index: each run between them assembles on
    // its own, with fresh winding. Returns the triangles as a list of the runs' indices.
    inline std::vector<std::uint32_t> restartTriangleList(std::uint32_t mode, std::span<const std::uint32_t> indices, std::uint32_t restart)
    {
        std::vector<std::uint32_t> list;
        list.reserve(std::size_t(triangleCount(mode, std::uint32_t(indices.size()))) * 3);
        std::size_t start = 0;
        for (std::size_t end = 0; end <= indices.size(); ++end) {
            if (end < indices.size() && indices[end] != restart)
                continue;
            const auto run = indices.subspan(start, end - start);
            assembleTriangles(mode, std::uint32_t(run.size()),
                              [&](std::uint32_t a, std::uint32_t b, std::uint32_t c) { list.insert(list.end(), {run[a], run[b], run[c]}); });
            start = end + 1;
        }
        return list;
    }
} // namespace Core::Gfx
