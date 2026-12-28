/*
** EPITECH PROJECT, 2026
** core
** File description:
** GameShaders -- the shader programs found in a game's files
*/

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "gfx/ShaderRecipes.hpp"

namespace Core::Gfx {
    // A program and what its GX2VertexShader or GX2PixelShader structure says of it.
    struct GameShader {
            std::shared_ptr<const std::vector<std::uint32_t>> words;
            unsigned inputs{}; // vertex: attributes read; pixel: interpolants
            // Pixel only, as SetPixelShader derives them from the registers.
            unsigned positionRegister{32}, frontFace{}, linearInputs{}, colorMask{};
            [[nodiscard]] unsigned colorTargets() const
            {
                unsigned targets = 0;
                for (unsigned slot = 0; slot < 8; ++slot)
                    targets += (colorMask >> (slot * 4) & 15) != 0;
                return targets;
            }
            bool operator==(const GameShader &other) const
            {
                return *words == *other.words && inputs == other.inputs && positionRegister == other.positionRegister &&
                       frontFace == other.frontFace && linearInputs == other.linearInputs && colorMask == other.colorMask;
            }
    };
    // Each distinct program once, and which vertex and pixel programs the files put together.
    struct GameShaders {
            std::vector<GameShader> vertex, pixel;
            std::vector<std::pair<std::uint32_t, std::uint32_t>> pairs; // indices, sorted
            std::uint64_t files{}, bytes{};
    };

    // Reads every file of these folders, whatever its name: games keep programs in GFD ("Gfx2") and
    // FSHA files and in shader archives ("SHAR"), alone or inside larger ones, compressed with Yaz0 or
    // not. Their magic numbers and pointers are looked for, so containers need no reader.
    // A file hides those of the same relative path in the next folders, as an update does.
    // `progress` may be called from any thread; reading stops when it returns false.
    GameShaders findGameShaders(const std::vector<std::filesystem::path> &folders, unsigned threads,
                                const std::function<bool(std::uint64_t bytesDone, std::uint64_t bytesTotal)> &progress = {});
    // The same for one file already in memory.
    GameShaders findGameShaders(std::span<const std::uint8_t> file);

    // The host shaders draws are expected to make of a program, the likeliest first. Empty for a
    // program this build does not translate, whose draws the CPU runs.
    std::vector<ModuleRecipe> expectedVertexShaders(const GameShader &program);
    std::vector<ModuleRecipe> expectedPixelShaders(const GameShader &program);
    // The pixel shaders of most draws that only write depth, whatever their program: without and with a
    // depth bias.
    std::vector<ModuleRecipe> colorlessPixelShaders();
    // The pixel shaders of those whose alpha test cuts holes in what they draw, for a program that may
    // be made for them.
    std::vector<ModuleRecipe> cutoutPixelShaders(const GameShader &program);
} // namespace Core::Gfx
