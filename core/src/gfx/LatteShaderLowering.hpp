#pragma once

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "gfx/LatteProgram.hpp"

namespace Core::Gfx::Latte {

    // The *Srgb variants are resources with a GX2 SRGB surface format: sampling decodes their RGB
    // to linear, as Latte does. Bindings keep the base type and record the decode in `srgb`. The
    // source of a pixel shader is the same either way: the draw tells it (see kSrgbTexture).
    enum class TextureType { TwoD, TwoDArray, ThreeD, Cube, TwoDSrgb, TwoDArraySrgb, ThreeDSrgb, CubeSrgb };
    constexpr bool isSrgb(TextureType type) { return type >= TextureType::TwoDSrgb; }
    constexpr TextureType baseType(TextureType type) { return isSrgb(type) ? TextureType(int(type) - int(TextureType::TwoDSrgb)) : type; }
    constexpr TextureType srgbType(TextureType type) { return isSrgb(type) ? type : TextureType(int(type) + int(TextureType::TwoDSrgb)); }

    struct TextureBinding {
            unsigned resource, sampler, binding;
            TextureType type{TextureType::TwoD};
            bool srgb{};
            bool implicitLod{};
            bool explicitLod{};
            bool gather{};
            bool borderSample{}; // Ordinary 2D filtering with a programmable border.
            bool comparison{};
            bool sizeQuery{}; // GET_TEXTURE_RESINFO: sampling.w carries the view's level count.
            bool derivativeLod{}; // SAMPLE coordinates proven available across the whole quad.
            // The program addresses layers, and the source samples an array: a 2D surface is bound
            // as an array of one layer, with kPlanarTexture set.
            bool planarPath{};
            bool operator==(const TextureBinding &) const = default;
    };

    // Bits of u.sampling[i].z beside bit 0, linear filtering: what a pixel shader needs to know of the
    // texture a draw binds. Compiling them in would need another shader for each texture format.
    constexpr int kSrgbTexture = 2; // texels decode to linear
    constexpr int kPlanarTexture = 4; // a 2D surface where the program addresses the layers of an array

    using UniformBufferWindows = std::array<unsigned, 16>;

    // Everything a lowering depends on: the guest program and the draw state that specialized it.
    // lowerAgain() repeats it, in another session or another build of the lowering.
    struct LoweringRecipe {
            enum class Kind : std::uint8_t { Fragment, ReferenceColor, ColorExports, Vertex, StreamOut };
            Kind kind{};
            std::vector<std::uint32_t> words;
            std::vector<TextureType> resourceTypes;
            bool onlyColorZero{}, scalarReference{};
            unsigned colorExport{}, positionRegister{32}, frontFace{}, linearInputs{};
            std::vector<unsigned> slots; // ColorExports
            unsigned bufferWindow{}; // Vertex, StreamOut
            UniformBufferWindows bufferWindows{};
            std::array<unsigned, 4> strides{}; // StreamOut
            std::optional<unsigned> vertexIndexSlot; // Vertex: see withVertexIndexAttribute()
            bool operator==(const LoweringRecipe &) const = default;
    };

    struct FragmentShader {
            std::string source;
            // Hash of `source`, computed once by lowering (zero for hand-written shaders): lets the
            // backend find compiled modules without hashing the whole GLSL text on every draw.
            std::uint64_t sourceHash{};
            std::string error;
            std::vector<TextureBinding> textures;
            bool requiresBaseLevelOnly{};
            // Varying whole-quad masks need a runtime proof that implicit
            // sampling cannot observe derivatives (one mip, equal filters).
            bool requiresDerivativeFreeSampling{};
            bool usesGather{};
            bool readsVertexIndex{};
            bool readsInstanceIndex{};
            bool escapedQuadWrite{};
            bool scalarReference{};
            bool exportsColor{true};
            bool writesDepth{};
            bool alwaysWritesColor{}; // Proven unconditional export, with no lane-mask changes, jumps or kills.
            bool kills{}; // KILL* instructions can discard the pixel.
            bool requiresOnlyColorZero{}; // Other direct color exports were proven disabled by draw state.
            struct UniformReference {
                    unsigned bank{}, index{};
                    bool operator==(const UniformReference &) const = default;
            };
            std::vector<UniformReference> uniforms;
            struct UniformBuffer {
                    unsigned bank{}, first{}, count{}; // contiguous slots in u.k for dynamic VTX_FETCH
                    bool operator==(const UniformBuffer &) const = default;
            };
            std::vector<UniformBuffer> uniformBuffers;
            unsigned parameterMask{};
            // Compute stream-output metadata; zero for ordinary graphics stages.
            unsigned streamBufferMask{};
            std::array<unsigned, 4> streamStrides{};
            // Constant registers u.c[0, constantRegisters) the program may read; hand-written
            // shaders keep the whole file.
            unsigned constantRegisters{256};
            std::shared_ptr<const LoweringRecipe> recipe; // null for hand-written shaders
            explicit operator bool() const { return error.empty() && !source.empty(); }
    };

    // Exports a constant color. Draws that write no color run it instead of a program without other
    // effects: see FragmentShaderCache::hasUnconditionalColorOnlyEffects().
    inline constexpr std::array<std::uint32_t, 2> kColorlessProgram{0, (CF_EXP_DONE << 23) | (1u << 21) | 0xB24u};

    // u.k holds the uniform vectors a program reads after c[256], borders[16] and sampling[16]:
    // kcache references first (at most 512), then one window per dynamically indexed vertex
    // uniform block. The windows share what the references leave of 512 vectors unless the
    // replayer asks for windows sized for its blocks.
    constexpr unsigned kUniformVectors = 2048;
    constexpr std::size_t kStageConstantFloats = (256 + 16 + 16 + kUniformVectors) * 4;

    // Initial reference-compatible subset, not a hardware-complete shader compiler.
    // ABI: locations 0..15 = interpolated inputs; set 0 binding 0 = 256 vec4 constants
    // (unused slots zero-filled); remaining bindings are normalized sampler2D or
    // sampler2DArray/samplerCubeArray pairs. Resource types specialize shader cache keys, and the source
    // only where the program does not tell which kind of texture it samples.
    // colorExport selects a direct guest color slot for an independent attachment
    // pass when onlyColorZero is true; it maps to native output location zero.
    // frontFace holds the SPI_PS_IN_CONTROL_1 front-face fields (zero when disabled): the
    // facing value is written to that GPR channel before the program runs.
    // linearInputs has bit i set for inputs interpolated linearly in screen space (SPI_PS_INPUT_CNTL
    // SEL_LINEAR) instead of perspective-correct.
    // Unsupported programs return no source. The renderer must also validate resource
    // dimensions/formats, interpolation, and pipeline state before native dispatch.
    // Whole-quad ALU is accepted when helper writes stay inside their mask or are
    // safely overwritten. Forward edges merge helper-value provenance. Uniform
    // execute masks can retain live values across reconvergence. Varying escaping
    // values retain fallback; implicit consumers require derivative-free textures.
    FragmentShader lowerFragmentShader(const Program &program, std::span<const TextureType> resourceTypes = {}, bool onlyColorZero = false,
                                       unsigned colorExport = 0, unsigned positionRegister = 32, unsigned frontFace = 0, unsigned linearInputs = 0);
    // Match the scalar interpreter for a single color export when whole-quad
    // execution or implicit derivatives prevent native replay.
    FragmentShader lowerReferenceColor(const Program &program, std::span<const TextureType> resourceTypes, unsigned colorExport,
                                       unsigned positionRegister, unsigned frontFace = 0, unsigned linearInputs = 0);
    // Every listed color slot at once, the n-th one at output location n: the passes
    // lowerFragmentShader(), or lowerReferenceColor(), would run one by one. Refused unless all exports share one lane mask.
    [[nodiscard]] FragmentShader lowerColorExports(const Program &program, std::span<const TextureType> resourceTypes,
                                                   std::span<const unsigned> slots, unsigned positionRegister = 32, bool scalarReference = false,
                                                   unsigned frontFace = 0, unsigned linearInputs = 0);
    // Pixel textures 0 to 31 a program samples: the types of the others do not matter to its shader.
    [[nodiscard]] std::uint32_t sampledResources(const std::vector<std::uint32_t> &words);
    // The types of the textures a program samples, told by its microcode alone: what a draw is expected
    // to bind. Holds no more than the last one that is not 2D.
    [[nodiscard]] std::vector<TextureType> expectedTypes(const std::vector<std::uint32_t> &words);
    struct VertexShader : FragmentShader {};
    // Compute form of an unmasked, uniform-buffer-only vertex stream-output pass.
    // Strides are bytes; partial component writes preserve the supplied output bytes.
    FragmentShader lowerStreamOutShader(const Program &program, const std::array<unsigned, 4> &strides,
                                        const UniformBufferWindows &bufferWindows = {});
    // bufferWindow: vectors per dynamically indexed uniform block (0: the shared default budget).
    VertexShader lowerVertexShader(const Program &program, std::span<const TextureType> resourceTypes = {}, unsigned bufferWindow = 0,
                                   const UniformBufferWindows &bufferWindows = {});
    // Variant of a program that reads its vertex or instance index, taking them from X and Y of
    // compact attribute `slot` (as floats) so that draws may renumber their vertices. The
    // register preloaded from that slot keeps its reference default.
    VertexShader withVertexIndexAttribute(const VertexShader &shader, unsigned slot);
    // The shader whose `recipe` this is, as this build lowers it.
    [[nodiscard]] FragmentShader lowerAgain(const LoweringRecipe &recipe);
    class VertexShaderCache {
        public:
            std::shared_ptr<const VertexShader> get(const std::vector<std::uint32_t> &words, unsigned bufferWindow = 0,
                                                    const UniformBufferWindows &bufferWindows = {});

        private:
            std::unordered_map<std::vector<std::uint32_t>, std::shared_ptr<const VertexShader>, ProgramWordsHash, ProgramWordsEqual> m_entries;
            std::map<std::tuple<unsigned, UniformBufferWindows, std::vector<std::uint32_t>>, std::shared_ptr<const VertexShader>> m_windowed;
    };

    // Replayer-owned, single-threaded cache. Exact keys include resource specialization.
    class FragmentShaderCache {
        public:
            // A scene can use several hundred programs; clearing below that working set
            // re-lowers (and recompiles) every shader each frame.
            static constexpr std::size_t maxEntries = 4096;
            std::shared_ptr<const FragmentShader> get(const std::vector<std::uint32_t> &words, std::span<const TextureType> resourceTypes = {},
                                                      bool onlyColorZero = false, unsigned colorExport = 0, unsigned positionRegister = 32,
                                                      unsigned frontFace = 0, unsigned linearInputs = 0);
            // Coverage/depth-effect proof, without requiring usable texture results.
            bool hasUnconditionalColorOnlyEffects(const std::vector<std::uint32_t> &words);
            std::size_t size() const { return m_entries.size(); }
            std::size_t hits() const { return m_hits; }
            std::size_t misses() const { return m_misses; }

        private:
            struct KeyView {
                    std::span<const std::uint32_t> words;
                    std::span<const TextureType> resourceTypes;
                    bool onlyColorZero{};
                    unsigned colorExport{};
                    unsigned positionRegister{32};
                    unsigned frontFace{};
                    unsigned linearInputs{};
            };
            struct Key {
                    std::vector<std::uint32_t> words;
                    std::vector<TextureType> resourceTypes;
                    bool onlyColorZero{};
                    unsigned colorExport{};
                    unsigned positionRegister{32};
                    unsigned frontFace{};
                    unsigned linearInputs{};
                    operator KeyView() const { return {words, resourceTypes, onlyColorZero, colorExport, positionRegister, frontFace, linearInputs}; }
            };
            struct KeyHash {
                    using is_transparent = void;
                    std::size_t operator()(const KeyView &key) const noexcept
                    {
                        auto hash = ProgramWordsHash{}(key.words);
                        for (const auto type: key.resourceTypes)
                            hash = hash * 31 + std::size_t(type);
                        return hash ^ (std::size_t(key.onlyColorZero) << 8) ^ (std::size_t(key.colorExport) << 16) ^
                               (std::size_t(key.positionRegister) << 24) ^ (std::size_t(key.frontFace) << 32) ^ (std::size_t(key.linearInputs) << 40);
                    }
            };
            struct KeyEqual {
                    using is_transparent = void;
                    bool operator()(const KeyView &a, const KeyView &b) const noexcept
                    {
                        return a.onlyColorZero == b.onlyColorZero && a.colorExport == b.colorExport && a.positionRegister == b.positionRegister &&
                               a.frontFace == b.frontFace && a.linearInputs == b.linearInputs && std::ranges::equal(a.words, b.words) &&
                               std::ranges::equal(a.resourceTypes, b.resourceTypes);
                    }
            };
            std::unordered_map<Key, std::shared_ptr<const FragmentShader>, KeyHash, KeyEqual> m_entries;
            std::unordered_map<std::vector<std::uint32_t>, bool, ProgramWordsHash, ProgramWordsEqual> m_colorOnlyEffects;
            std::size_t m_bytes{}, m_hits{}, m_misses{};
    };

} // namespace Core::Gfx::Latte
