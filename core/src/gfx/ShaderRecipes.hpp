/*
** EPITECH PROJECT, 2026
** core
** File description:
** ShaderRecipes -- what each shader and pipeline a game used was made from
*/

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gfx/LatteShaderLowering.hpp"
#include "gfx/SpirvCompiler.hpp"

namespace Core::Gfx {
    // Draw state compiled into a fragment shader after its lowering.
    struct FragmentVariant {
            bool biasedDepth{};
            unsigned fixedDepthBits{}; // 16 or 24: depth is quantized; 0: float depth
            bool alphaTested{}; // the draw gives the function and the reference
            bool programmableBorder{};
            bool operator==(const FragmentVariant &) const = default;
    };

    // One host shader. Without a lowering, it is the vertex shader of draws assembled on the CPU.
    struct ModuleRecipe {
            ShaderStage stage{};
            std::shared_ptr<const Latte::LoweringRecipe> lowering;
            FragmentVariant variant;
    };

    // One host pipeline: its shaders, named by ShaderRecipes::module(), and the fixed state, whose
    // words belong to the backend.
    struct PipelineRecipe {
            std::uint64_t vertex{}, fragment{}; // a compute pipeline has no fragment shader
            std::vector<std::uint32_t> state;
            bool operator==(const PipelineRecipe &) const = default;
    };

    // The recipes of one game, kept in one private file of the shader cache directory. They hold
    // guest microcode and draw state, not compiled code: after an update of WEMU or of the system,
    // everything the game was seen to use can be compiled again without playing it.
    //
    // The file is a log of checksummed records. A record that is damaged or makes no sense is left
    // out: the worst outcome is a shader compiled during play. Only one process records at a time.
    class ShaderRecipes {
        public:
            // Reads the file. With `record`, also locks it and appends what the add functions are given.
            // Without a directory, holds what it is given in memory only.
            ShaderRecipes(const std::string &directory, const std::string &executable, bool record);
            ~ShaderRecipes();
            ShaderRecipes(const ShaderRecipes &) = delete;
            ShaderRecipes &operator=(const ShaderRecipes &) = delete;

            static std::string filename(const std::string &executable); // canonical path of the game's RPX
            [[nodiscard]] bool recording() const noexcept { return m_recording; }

            // Name of a shader in this file, and in any other: a hash of its recipe.
            std::uint64_t addModule(const ModuleRecipe &recipe);
            void addPipeline(const PipelineRecipe &recipe);

            [[nodiscard]] const std::unordered_map<std::uint64_t, ModuleRecipe> &modules() const noexcept { return m_modules; }
            [[nodiscard]] const std::vector<PipelineRecipe> &pipelines() const noexcept { return m_pipelines; }
            [[nodiscard]] std::uint64_t bytes() const noexcept { return m_bytes; }
            [[nodiscard]] unsigned damagedRecords() const noexcept { return m_damaged; }

        private:
            enum class Record : std::uint32_t { Program = 1, Module, Pipeline };
            void read();
            bool accept(Record type, std::uint64_t name, std::vector<std::uint32_t> words);
            void append(Record type, std::uint64_t name, const std::vector<std::uint32_t> &words);

            int m_file{-1};
            bool m_recording{};
            unsigned m_damaged{};
            std::uint64_t m_bytes{};
            std::unordered_map<std::uint64_t, std::shared_ptr<const std::vector<std::uint32_t>>> m_programs; // microcode
            std::unordered_map<std::uint64_t, ModuleRecipe> m_modules;
            std::vector<PipelineRecipe> m_pipelines;
            std::unordered_set<std::uint64_t> m_pipelineNames;
    };
} // namespace Core::Gfx
