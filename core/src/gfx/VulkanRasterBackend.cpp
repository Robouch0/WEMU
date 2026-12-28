#include "gfx/VulkanRasterBackend.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <compare>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <format>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <vulkan/vulkan.h>

#include "gfx/MetalPipelines.hpp"
#include "gfx/PipelineBlobStore.hpp"
#include "gfx/PipelineCacheStore.hpp"
#include "gfx/ShaderRecipes.hpp"
#include "gfx/SpirvCompiler.hpp"
#include "gfx/VulkanPortability.hpp"
#include "utils/FrameProfiler.hpp"
#include "utils/LagLog.hpp"
#include "utils/Logger.hpp"

namespace Core::Gfx {
    namespace {
        void check(VkResult result, const char *operation)
        {
            if (result != VK_SUCCESS)
                throw std::runtime_error(std::string(operation) + ": Vulkan result " + std::to_string(result));
        }
        // The lowerer bounds all C-register reads. Keep the fixed UBO layout,
        // copying its live register prefix and sampler/uniform tail only.
        void copyStageConstants(void *destination, const std::array<float, Latte::kStageConstantFloats> &values, std::size_t definedFloats,
                                unsigned registers)
        {
            constexpr std::size_t samplerStart = std::size_t{256} * 4;
            const auto prefix = std::min({definedFloats, std::size_t(registers) * 4, samplerStart});
            if (prefix)
                std::memcpy(destination, values.data(), prefix * sizeof(float));
            if (definedFloats > samplerStart)
                std::memcpy(static_cast<std::byte *>(destination) + samplerStart * sizeof(float), values.data() + samplerStart,
                            (definedFloats - samplerStart) * sizeof(float));
        }

        constexpr std::string_view assembledVertexSource = R"(#version 450
layout(location=0) in vec2 position;
layout(location=1) in vec4 attributes[16];
layout(location=17) in vec2 depthAndW;
layout(location=0) out vec4 fragmentInput0;
layout(location=1) out vec4 fragmentInput1;
layout(location=2) out vec4 fragmentInput2;
layout(location=3) out vec4 fragmentInput3;
layout(location=4) out vec4 fragmentInput4;
layout(location=5) out vec4 fragmentInput5;
layout(location=6) out vec4 fragmentInput6;
layout(location=7) out vec4 fragmentInput7;
layout(location=8) out vec4 fragmentInput8;
layout(location=9) out vec4 fragmentInput9;
layout(location=10) out vec4 fragmentInput10;
layout(location=11) out vec4 fragmentInput11;
layout(location=12) out vec4 fragmentInput12;
layout(location=13) out vec4 fragmentInput13;
layout(location=14) out vec4 fragmentInput14;
layout(location=15) out vec4 fragmentInput15;
layout(location=16) noperspective out float windowDepth;
invariant gl_Position; precise gl_Position;
layout(push_constant) uniform Viewport { vec2 scale; float depthEnabled; } viewport;
void main() {
    gl_PointSize=1.0;
    float w=1.0/depthAndW.y;
    gl_Position=vec4((position*viewport.scale-vec2(1.0))*w,viewport.depthEnabled!=0.0?depthAndW.x*w:0.0,w);
    fragmentInput0=attributes[0];
    fragmentInput1=attributes[1];
    fragmentInput2=attributes[2];
    fragmentInput3=attributes[3];
    fragmentInput4=attributes[4];
    fragmentInput5=attributes[5];
    fragmentInput6=attributes[6];
    fragmentInput7=attributes[7];
    fragmentInput8=attributes[8];
    fragmentInput9=attributes[9];
    fragmentInput10=attributes[10];
    fragmentInput11=attributes[11];
    fragmentInput12=attributes[12];
    fragmentInput13=attributes[13];
    fragmentInput14=attributes[14];
    fragmentInput15=attributes[15];
    windowDepth=depthAndW.x;
}
)";
        // Bindings 0 to 16 are the constants and textures of the pixel shader, 17 to 33 those of the
        // vertex shader. Each stage has its own descriptor set: MoltenVK numbers the resources of a set
        // in order and writes the numbers in the Metal source, so with a common set the source of a
        // shader changed with the textures of the other one, and Metal compiled it again for each pair.
        constexpr unsigned kVertexBindings = 17;
        constexpr unsigned stageSet(unsigned binding) { return binding >= kVertexBindings; }

        // The source of a translated vertex shader as the host compiles it, its samplers moved to its
        // bindings. Empty when it lacks one. `patched` backs the view when it differs.
        std::string_view samplerSource(const Latte::FragmentShader &shader, std::string &patched)
        {
            if (shader.textures.empty())
                return shader.source;
            patched = shader.source;
            for (const auto &binding: shader.textures) {
                const auto old = "set=0,binding=" + std::to_string(binding.binding) + ")";
                const auto pos = patched.find(old);
                if (pos == std::string::npos)
                    return {};
                patched.replace(pos, old.size(), "set=1,binding=" + std::to_string(binding.binding + kVertexBindings) + ")");
            }
            return patched;
        }
        // The source of a pixel shader with the draw state its variant names compiled in.
        std::string_view variantSource(const Latte::FragmentShader &shader, const FragmentVariant &variant, std::string &patched)
        {
            patched.clear();
            const auto edit = [&] {
                if (patched.empty())
                    patched = shader.source;
            };
            const auto declare = [&](std::string_view functions) {
                patched.insert(patched.find('\n') + 1, std::string(functions));
            };
            if (variant.alphaTested) {
                // The fixed-function alpha test runs on the exported color before any write. Its function
                // and reference are pushed: only shaders that test pay for a discard, which hides less
                // of what is behind them from the GPU.
                edit();
                if (const auto end = patched.rfind("if(!wroteOutput||killed) discard;"); end != std::string::npos)
                    patched.insert(end, "if(wroteOutput&&!alphaPasses(exportAlpha)) discard;\n");
                declare("bool alphaPasses(float alpha) { float reference=drawState.alphaReference; int function=drawState.alphaFunction; "
                        "return function==1 ? alpha<reference : function==2 ? alpha==reference : function==3 ? alpha<=reference : "
                        "function==4 ? alpha>reference : function==5 ? alpha!=reference : function==6&&alpha>=reference; }\n");
            }
            if (!variant.programmableBorder &&
                std::ranges::any_of(shader.textures, [](const auto &texture) { return texture.borderSample || texture.planarPath; })) {
                edit();
                for (const auto &texture: shader.textures) {
                    const auto test = std::format("if(u.sampling[{}].w<0.0)", texture.binding - 1);
                    for (auto at = patched.find(test); at != std::string::npos; at = patched.find(test, at))
                        patched.replace(at, test.size(), "if(false)");
                }
            }
            if (variant.biasedDepth) {
                edit();
                declare("float biasedDepth() { float slope=max(abs(dFdx(gl_FragCoord.z)),abs(dFdy(gl_FragCoord.z))); "
                        "vec4 bias=drawState.depthBias; float b=bias.x+bias.y*slope; "
                        "if(bias.z>0.0) b=min(b,bias.z); else if(bias.z<0.0) b=max(b,bias.z); "
                        "return clamp(gl_FragCoord.z+b,0.0,1.0); }\n");
                const auto initial = patched.find("gl_FragDepth=gl_FragCoord.z;");
                if (initial != std::string::npos)
                    patched.replace(initial, std::string("gl_FragDepth=gl_FragCoord.z;").size(), "gl_FragDepth=biasedDepth();");
                else
                    patched.insert(patched.find("void main() {") + std::string("void main() {").size(),
                                          "\ngl_FragDepth=biasedDepth();\n");
            }
            if (variant.alphaTested || variant.biasedDepth)
                declare("layout(push_constant) uniform DrawState { layout(offset=40) float alphaReference; layout(offset=44) int alphaFunction; "
                        "layout(offset=112) vec4 depthBias; } drawState;\n");
            if (variant.fixedDepthBits) {
                // Direct draws store fixed-point depth from the fragment shader instead of the bundle
                // quantization pass (three full-surface copies per draw). Rounding matches that pass;
                // the depth test then compares quantized incoming values, as fixed-point hardware does.
                edit();
                const bool writesDepth = patched.find("gl_FragDepth=") != std::string::npos;
                const auto maximum = variant.fixedDepthBits == 16 ? "65535u" : "16777215u";
                patched.insert(patched.find('\n') + 1, std::format(R"(float wemuQuantizedDepth(float depth) {{
    const uint maximum={0};
    float value=clamp(depth,0.0,1.0);
    float scaled=value*float(maximum+1u);
    uint integer=uint(int(scaled)+int(floor(fract(scaled)-value+0.5)));
    if(integer==0u) return 0.0;
    if(integer>=maximum) return 1.0;
    uint leading=uint(findMSB(integer));
    uint t=integer<<(23u-leading);
    uint significand=t+(maximum==65535u ? (t+32767u)/65535u : 1u);
    uint exponent=leading+(maximum==65535u ? 111u : 103u);
    return uintBitsToFloat((exponent<<23)|(significand&0x7fffffu));
}}
)",
                                                                                 maximum));
                patched.insert(patched.rfind('}'),
                                      std::format("gl_FragDepth=wemuQuantizedDepth({});\n", writesDepth ? "gl_FragDepth" : "gl_FragCoord.z"));
            }
            return patched.empty() ? std::string_view(shader.source) : patched;
        }

        bool depthOnly(const RasterDraw &draw) { return draw.depth.test && !draw.channelMask; }
        std::size_t vertexCount(const RasterDraw &draw)
        {
            const auto stride = draw.vertexStage.attributeStride;
            return stride ? draw.vertexStage.attributes.size() / stride : draw.vertices.size();
        }
        // Defaults of program inputs past a compact draw's attribute stride (see VertexStage).
        constexpr std::array<std::array<float, 4>, 16> compactAttributeDefaults{{{1, 1, 1, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}, {0, 0, 0, 1}}};
        unsigned rasterWidth(const RasterDraw &draw) { return depthOnly(draw) ? draw.depth.width : draw.width; }
        unsigned rasterHeight(const RasterDraw &draw) { return depthOnly(draw) ? draw.depth.height : draw.height; }
        VkExtent2D attachmentExtent(const RasterDraw &draw)
        {
            return {draw.depth.test ? std::min(rasterWidth(draw), draw.depth.width) : draw.width,
                    draw.depth.test ? std::min(rasterHeight(draw), draw.depth.height) : draw.height};
        }
        VkRect2D clippedScissor(const RasterDraw &draw)
        {
            const auto left = std::clamp<std::int64_t>(draw.scissor[0], 0, rasterWidth(draw));
            const auto top = std::clamp<std::int64_t>(draw.scissor[1], 0, rasterHeight(draw));
            const auto right = std::clamp<std::int64_t>(std::int64_t(draw.scissor[0]) + draw.scissor[2], left, rasterWidth(draw));
            const auto bottom = std::clamp<std::int64_t>(std::int64_t(draw.scissor[1]) + draw.scissor[3], top, rasterHeight(draw));
            return {{int(left), int(top)}, {unsigned(right - left), unsigned(bottom - top)}};
        }

        VkRect2D readbackRegion(const RasterDraw &draw)
        {
            auto region = clippedScissor(draw);
            if (!draw.vertices.empty() && !draw.vertexStage.shader) {
                double minX = draw.vertices[0].x, maxX = minX;
                double minY = draw.vertices[0].y, maxY = minY;
                for (const auto &vertex: draw.vertices) {
                    minX = std::min(minX, double(vertex.x));
                    maxX = std::max(maxX, double(vertex.x));
                    minY = std::min(minY, double(vertex.y));
                    maxY = std::max(maxY, double(vertex.y));
                }
                // Pad one pixel for subpixel quantization. Clamp in floating point
                // before converting, so even very large offscreen vertices are safe.
                const double rightLimit = region.offset.x + region.extent.width;
                const double bottomLimit = region.offset.y + region.extent.height;
                const auto left = int(std::clamp(std::floor(minX) - 1, double(region.offset.x), rightLimit));
                const auto top = int(std::clamp(std::floor(minY) - 1, double(region.offset.y), bottomLimit));
                const auto right = int(std::clamp(std::ceil(maxX) + 1, double(left), rightLimit));
                const auto bottom = int(std::clamp(std::ceil(maxY) + 1, double(top), bottomLimit));
                region = {{left, top}, {unsigned(right - left), unsigned(bottom - top)}};
            }
            if (std::uint64_t(region.extent.width) * region.extent.height * 2 < std::uint64_t(draw.width) * draw.height)
                return region;
            return {{0, 0}, {draw.width, draw.height}};
        }
        // Depth target values with a pending clear (RasterDraw::Depth::clear) written.
        std::vector<float> clearedDepth(const RasterDraw::Depth &depth, const float clear)
        {
            std::vector<float> values(depth.target.begin(), depth.target.end());
            for (unsigned y = 0; y < depth.height; ++y)
                std::fill_n(values.begin() + std::ptrdiff_t(std::size_t(y) * depth.pitch), depth.width, clear);
            return values;
        }

        bool overwritesTarget(const RasterDraw &draw)
        {
            static const bool enabled = [] {
                const auto *value = std::getenv("WEMU_NATIVE_TARGET_OVERWRITE");
                return !value || value[0] != '0';
            }();
            if (!enabled || !draw.shader.alwaysWritesColor || draw.channelMask != 15 || draw.blend.enabled || draw.depth.test ||
                draw.vertexStage.shader || draw.topology != RasterDraw::Topology::Triangles || draw.vertices.size() != 6 || !draw.indices.empty())
                return false;
            const auto scissor = clippedScissor(draw);
            if (scissor.offset.x || scissor.offset.y || scissor.extent.width != draw.width || scissor.extent.height != draw.height)
                return false;
            // A culled face cannot prove an overwrite, even when its rectangle
            // corners cover the target. Preserve previous pixels in that case.
            for (unsigned first: {0u, 3u}) {
                const auto &a = draw.vertices[first], &b = draw.vertices[first + 1], &c = draw.vertices[first + 2];
                const double area = (double(b.x) - a.x) * (double(c.y) - a.y) - (double(c.x) - a.x) * (double(b.y) - a.y);
                const bool front = (area > 0) == draw.frontFaceClockwise;
                if (front ? draw.cullFront : draw.cullBack)
                    return false;
            }
            unsigned masks[2]{};
            for (unsigned i = 0; i < 6; ++i) {
                const auto &v = draw.vertices[i];
                if (v.reciprocalW != 1.f || (v.x != 0.f && v.x != float(draw.width)) || (v.y != 0.f && v.y != float(draw.height)))
                    return false;
                const auto corner = v.x == 0.f ? (v.y == 0.f ? 0u : 3u) : (v.y == 0.f ? 1u : 2u);
                masks[i / 3] |= 1u << corner;
            }
            // Two nondegenerate triangles sharing a rectangle diagonal cover
            // every pixel center. Bounding boxes alone do not prove coverage.
            const auto diagonal = masks[0] & masks[1];
            return std::popcount(masks[0]) == 3 && std::popcount(masks[1]) == 3 && (masks[0] | masks[1]) == 15 && (diagonal == 5 || diagonal == 10);
        }
        std::optional<VkBlendFactor> blendFactor(unsigned mode)
        {
            switch (mode) {
                case 0:
                    return VK_BLEND_FACTOR_ZERO;
                case 1:
                    return VK_BLEND_FACTOR_ONE;
                case 2:
                    return VK_BLEND_FACTOR_SRC_COLOR;
                case 3:
                    return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
                case 4:
                case 11:
                    return VK_BLEND_FACTOR_SRC_ALPHA;
                case 5:
                case 12:
                    return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                case 6:
                    return VK_BLEND_FACTOR_DST_ALPHA;
                case 7:
                    return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
                case 8:
                    return VK_BLEND_FACTOR_DST_COLOR;
                case 9:
                    return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
                case 13:
                    return VK_BLEND_FACTOR_CONSTANT_COLOR;
                case 14:
                    return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
                case 19:
                    return VK_BLEND_FACTOR_CONSTANT_ALPHA;
                case 20:
                    return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
                default:
                    return std::nullopt;
            }
        }
        VkBlendOp blendOperation(unsigned mode)
        {
            constexpr VkBlendOp operations[]{VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX, VK_BLEND_OP_REVERSE_SUBTRACT};
            return operations[mode];
        }
        std::array<unsigned, 11> blendKey(const RasterDraw::Blend &blend)
        {
            return {unsigned(blend.enabled), blend.colorSource,      blend.colorDestination, blend.colorOperation,
                    blend.alphaSource,       blend.alphaDestination, blend.alphaOperation,   blend.constant[0],
                    blend.constant[1],       blend.constant[2],      blend.constant[3]};
        }
        VkFormat colorVkFormat(ColorFormat format)
        {
            return format == ColorFormat::RGBA32Float      ? VK_FORMAT_R32G32B32A32_SFLOAT
                   : format == ColorFormat::R11G11B10Float ? VK_FORMAT_B10G11R11_UFLOAT_PACK32
                   : format == ColorFormat::RG32Float      ? VK_FORMAT_R32G32_SFLOAT
                   : format == ColorFormat::R32Float       ? VK_FORMAT_R32_SFLOAT
                   : format == ColorFormat::R16Float       ? VK_FORMAT_R16_SFLOAT
                   : format == ColorFormat::RG16Float      ? VK_FORMAT_R16G16_SFLOAT
                   : format == ColorFormat::RGBA16Float    ? VK_FORMAT_R16G16B16A16_SFLOAT
                   : format == ColorFormat::R16Unorm       ? VK_FORMAT_R16_UNORM
                   : format == ColorFormat::RG16Unorm      ? VK_FORMAT_R16G16_UNORM
                   : format == ColorFormat::RGBA16Unorm    ? VK_FORMAT_R16G16B16A16_UNORM
                                                           : VK_FORMAT_R8G8B8A8_UNORM;
        }
        unsigned imageElementBytes(VkFormat format)
        {
            switch (format) {
                case VK_FORMAT_R32G32B32A32_SFLOAT:
                    return 16;
                case VK_FORMAT_R32G32_SFLOAT:
                case VK_FORMAT_R16G16B16A16_SFLOAT:
                case VK_FORMAT_R16G16B16A16_UNORM:
                    return 8;
                case VK_FORMAT_R16_SFLOAT:
                case VK_FORMAT_R16_UNORM:
                    return 2;
                default:
                    return 4;
            }
        }
        VkFormat blockVkFormat(TextureBlockFormat format)
        {
            switch (format) {
                case TextureBlockFormat::BC1:
                    return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
                case TextureBlockFormat::BC2:
                    return VK_FORMAT_BC2_UNORM_BLOCK;
                case TextureBlockFormat::BC3:
                    return VK_FORMAT_BC3_UNORM_BLOCK;
                case TextureBlockFormat::BC4:
                    return VK_FORMAT_BC4_UNORM_BLOCK;
                case TextureBlockFormat::BC4Signed:
                    return VK_FORMAT_BC4_SNORM_BLOCK;
                case TextureBlockFormat::BC5:
                    return VK_FORMAT_BC5_UNORM_BLOCK;
                case TextureBlockFormat::BC5Signed:
                    return VK_FORMAT_BC5_SNORM_BLOCK;
                default:
                    return VK_FORMAT_UNDEFINED;
            }
        }
        unsigned blockElementBytes(VkFormat format)
        {
            if (format == VK_FORMAT_BC5_UNORM_BLOCK || format == VK_FORMAT_BC5_SNORM_BLOCK || format == VK_FORMAT_BC2_UNORM_BLOCK ||
                format == VK_FORMAT_BC3_UNORM_BLOCK)
                return 16;
            return format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || format == VK_FORMAT_BC4_UNORM_BLOCK || format == VK_FORMAT_BC4_SNORM_BLOCK ? 8 : 0;
        }
        VkFormat depthVkFormat(DepthFormat)
        {
            // Canonical floats avoid device-dependent fixed-point comparison precision.
            // UNORM writes are quantized in a GPU buffer pass after comparison.
            return VK_FORMAT_D32_SFLOAT;
        }
        bool stencilStorage(VkFormat format) { return format == VK_FORMAT_D32_SFLOAT_S8_UINT; }
        bool nativeDepthFormat(VkFormat format)
        {
            return format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D16_UNORM || stencilStorage(format);
        }
        VkImageAspectFlags depthAspects(VkFormat format)
        {
            return VK_IMAGE_ASPECT_DEPTH_BIT | (stencilStorage(format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        }
        // Direct draws store 16-bit depth as such: every device has the format, rounds to the nearest value
        // before it compares, like the console, and tests depth before running a fragment shader that would
        // have to round. Hosts have no 24-bit format in common: there, fragment shaders round.
        VkFormat directDepthFormat(DepthFormat format)
        {
            return format == DepthFormat::UNorm24   ? VK_FORMAT_D32_SFLOAT_S8_UINT
                   : format == DepthFormat::UNorm16 ? VK_FORMAT_D16_UNORM
                                                    : depthVkFormat(format);
        }
        // What a depth image is sampled as, after a copy that leaves its bytes alone.
        VkFormat depthTexels(VkFormat depth) { return depth == VK_FORMAT_D16_UNORM ? VK_FORMAT_R16_UNORM : VK_FORMAT_R32_SFLOAT; }
        // Depths are floats outside the images.
        void packDepth16(std::span<const std::uint8_t> floats, std::uint8_t *out)
        {
            for (std::size_t i = 0; i < floats.size() / 4; ++i) {
                float depth;
                std::memcpy(&depth, floats.data() + i * 4, 4);
                const auto word = std::uint16_t(packDepth(depth, DepthFormat::UNorm16));
                std::memcpy(out + i * 2, &word, 2);
            }
        }
        void unpackDepth16(const std::uint8_t *words, std::size_t count, std::vector<std::uint8_t> &floats)
        {
            const auto start = floats.size();
            floats.resize(start + count * 4);
            for (std::size_t i = 0; i < count; ++i) {
                std::uint16_t word;
                std::memcpy(&word, words + i * 2, 2);
                const float depth = unpackDepth(word, DepthFormat::UNorm16);
                std::memcpy(floats.data() + start + i * 4, &depth, 4);
            }
        }
        std::array<unsigned, 9> depthKey(const RasterDraw::Depth &depth)
        {
            return {depth.test ? unsigned(depth.format) + 1 : 0,
                    unsigned(depth.test),
                    unsigned(depth.write),
                    depth.compare,
                    unsigned(depth.clamp),
                    depth.stencil.test ? depth.stencil.control : 0,
                    depth.stencil.test ? depth.stencil.masks[0] : 0,
                    depth.stencil.test ? depth.stencil.masks[1] : 0,
                    0};
        }
        struct TextureMemoryUsage {
                std::atomic<std::uint64_t> bytes{};
        };
        struct CachedTexture {
                VkDevice device{};
                VkImage image{};
                VkImageView view{};
                VkBuffer staging{};
                VkDeviceMemory imageMemory{}, stagingMemory{};
                std::shared_ptr<const void> owner;
                std::vector<std::uint64_t> key;
                std::weak_ptr<const void> producer;
                bool ready{};
                std::shared_ptr<TextureMemoryUsage> usage;
                std::uint64_t bytes{};
                ~CachedTexture()
                {
                    if (view)
                        vkDestroyImageView(device, view, nullptr);
                    if (image)
                        vkDestroyImage(device, image, nullptr);
                    if (staging)
                        vkDestroyBuffer(device, staging, nullptr);
                    if (imageMemory)
                        vkFreeMemory(device, imageMemory, nullptr);
                    if (stagingMemory)
                        vkFreeMemory(device, stagingMemory, nullptr);
                    if (usage)
                        usage->bytes.fetch_sub(bytes, std::memory_order_relaxed);
                }
        };
        struct KeyWordsHash {
                using is_transparent = void;
                std::size_t operator()(std::span<const std::uint64_t> words) const noexcept
                {
                    return std::hash<std::string_view>{}({reinterpret_cast<const char *>(words.data()), words.size() * sizeof(words[0])});
                }
        };

        struct KeyWordsEqual {
                using is_transparent = void;
                bool operator()(std::span<const std::uint64_t> a, std::span<const std::uint64_t> b) const noexcept
                {
                    return std::ranges::equal(a, b);
                }
        };
        constexpr std::size_t kMaxTextureMips = 13;
        struct TextureCacheKey {
                std::array<std::uint64_t, 14 + kMaxTextureMips * 2> storage{};
                std::size_t count{14};
                std::span<const std::uint64_t> words() const { return std::span(storage).first(count); }
                std::vector<std::uint64_t> owned() const
                {
                    const auto view = words();
                    return {view.begin(), view.end()};
                }
        };

        struct ColorImage;

        // Compiles pipelines ahead of the draws that need them: a new shader can take the driver
        // hundreds of milliseconds, and the draws of one frame then compile in parallel.
        class PipelineCompiler {
            public:
                explicit PipelineCompiler(unsigned threads)
                {
                    for (unsigned i = 0; i < threads; ++i)
                        m_threads.emplace_back([this] { run(); });
                }
                ~PipelineCompiler() { stop(); }
                PipelineCompiler(const PipelineCompiler &) = delete;
                PipelineCompiler &operator=(const PipelineCompiler &) = delete;
                void push(std::function<void()> task)
                {
                    {
                        std::lock_guard lock(m_mutex);
                        m_tasks.push_back(std::move(task));
                    }
                    m_work.notify_one();
                }
                // Runs every pushed task, then joins the threads.
                void stop() noexcept
                {
                    {
                        std::lock_guard lock(m_mutex);
                        m_stopping = true;
                    }
                    m_work.notify_all();
                    for (auto &thread: m_threads)
                        if (thread.joinable())
                            thread.join();
                }
                // WEMU_PIPELINE_THREADS (0 compiles on the record thread only), else a quarter of
                // the hardware threads, between 1 and 4. On macOS the threads only wait for the
                // system's compiler processes: half of the hardware threads, between 1 and 10.
                static unsigned defaultThreads()
                {
                    if (const char *configured = std::getenv("WEMU_PIPELINE_THREADS"))
                        return unsigned(std::min(16ul, std::strtoul(configured, nullptr, 10)));
#ifdef __APPLE__
                    return std::clamp(std::thread::hardware_concurrency() / 2, 1u, 10u);
#else
                    return std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u);
#endif
                }

            private:
                void run()
                {
                    for (;;) {
                        std::unique_lock lock(m_mutex);
                        m_work.wait(lock, [&] { return m_stopping || !m_tasks.empty(); });
                        if (m_tasks.empty())
                            return;
                        auto task = std::move(m_tasks.front());
                        m_tasks.pop_front();
                        lock.unlock();
                        task(); // a packaged task: failures reach whoever waits for it
                    }
                }
                std::mutex m_mutex;
                std::condition_variable m_work;
                std::deque<std::function<void()>> m_tasks;
                bool m_stopping{};
                std::vector<std::thread> m_threads;
        };

        // Recipes of the shaders and pipelines a session compiles, noted from the threads that do.
        struct RecipeNotes {
                explicit RecipeNotes(const std::string &executable) : recipes(SpirvCompiler::defaultCacheDirectory(), executable, true) {}
                std::mutex mutex;
                ShaderRecipes recipes;
                std::unordered_map<std::uint64_t, std::uint64_t> names; // by SpirvModule id
                void module(std::uint64_t id, const ModuleRecipe &recipe)
                {
                    const std::lock_guard lock(mutex);
                    if (!names.contains(id))
                        names.emplace(id, recipes.addModule(recipe));
                }
                void pipeline(std::uint64_t vertex, std::uint64_t fragment, std::vector<std::uint32_t> state)
                {
                    const std::lock_guard lock(mutex);
                    const auto first = names.find(vertex), second = names.find(fragment);
                    if (first != names.end() && (!fragment || second != names.end()))
                        recipes.addPipeline({first->second, fragment ? second->second : 0, std::move(state)});
                }
                // Name of a module in the file of recipes, for the lag log.
                std::string name(std::uint64_t id)
                {
                    const std::lock_guard lock(mutex);
                    const auto found = names.find(id);
                    return found == names.end() ? "?" : std::format("{:016x}", found->second);
                }
        };

        struct Context {
                struct BatchFence {
                        VkDevice device{};
                        VkFence fence{};
                        bool submitted{}, completed{};
                        ~BatchFence()
                        {
                            if (fence)
                                vkDestroyFence(device, fence, nullptr);
                        }
                };
                // Command buffers per vkQueueSubmit. Waiting on a batch flushes it, so batching
                // only delays GPU start; 8 balances submit overhead against that delay in MK8's
                // menu. WEMU_NATIVE_BATCH_SUBMITS=N overrides it, 0 or 1 submits every draw.
                std::size_t batchLimit = [] {
                    const auto *value = std::getenv("WEMU_NATIVE_BATCH_SUBMITS");
                    return value ? std::size_t(std::strtoul(value, nullptr, 10)) : std::size_t{8};
                }();
                // Direct draws are recorded and submitted on their own thread, while readbacks, bundles
                // and stream output still submit and wait from the replay thread.
                std::recursive_mutex submission;
                std::vector<VkCommandBuffer> pendingCommands;
                std::shared_ptr<BatchFence> pendingBatch;
                std::vector<std::shared_ptr<BatchFence>> batches;
                std::uint64_t queueSubmissions{}, submittedCommands{}, submissionWaits{};
                std::shared_ptr<BatchFence> enqueue(VkCommandBuffer command)
                {
                    std::lock_guard lock(submission);
                    if (!pendingBatch) {
                        for (const auto &batch: batches) {
                            if (batch.use_count() != 1 || !batch->completed)
                                continue;
                            pendingBatch = batch;
                            check(vkResetFences(device, 1, &batch->fence), "reset batch fence");
                            batch->submitted = batch->completed = false;
                            break;
                        }
                        if (!pendingBatch) {
                            pendingBatch = std::make_shared<BatchFence>();
                            pendingBatch->device = device;
                            VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
                            check(vkCreateFence(device, &info, nullptr, &pendingBatch->fence), "create batch fence");
                            batches.push_back(pendingBatch);
                        }
                    }
                    pendingCommands.push_back(command);
                    auto result = pendingBatch;
                    if (pendingCommands.size() >= batchLimit)
                        flush();
                    return result;
                }
                void flush()
                {
                    std::lock_guard lock(submission);
                    if (pendingCommands.empty())
                        return;
                    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                    submit.commandBufferCount = static_cast<std::uint32_t>(pendingCommands.size());
                    submit.pCommandBuffers = pendingCommands.data();
                    check(vkQueueSubmit(queue, 1, &submit, pendingBatch->fence), "submit draw batch");
                    ++queueSubmissions;
                    submittedCommands += pendingCommands.size();
                    pendingBatch->submitted = true;
                    pendingCommands.clear();
                    pendingBatch.reset();
                }
                void wait(const std::shared_ptr<BatchFence> &batch, bool profile = true)
                {
                    if (!batch)
                        return;
                    std::unique_lock lock(submission);
                    if (batch->completed)
                        return;
                    Profile::Scope waiting(Profile::Stage::GpuWait, profile);
                    const LagLog::Span lag(LagLog::Work::Gpu);
                    if (!batch->submitted)
                        flush();
                    // The batch cannot be reused before it completes, so its fence stays valid unlocked.
                    lock.unlock();
                    check(vkWaitForFences(device, 1, &batch->fence, VK_TRUE, UINT64_MAX), "wait draw batch");
                    lock.lock();
                    ++submissionWaits;
                    batch->completed = true;
                }
                // wait() for at most `timeout`; tells whether the batch completed.
                bool waitFor(const std::shared_ptr<BatchFence> &batch, std::chrono::nanoseconds timeout)
                {
                    if (!batch)
                        return true;
                    std::unique_lock lock(submission);
                    if (batch->completed)
                        return true;
                    Profile::Scope waiting(Profile::Stage::GpuWait);
                    const LagLog::Span lag(LagLog::Work::Gpu);
                    if (!batch->submitted)
                        flush();
                    lock.unlock();
                    const auto result = vkWaitForFences(device, 1, &batch->fence, VK_TRUE, std::uint64_t(timeout.count()));
                    if (result == VK_TIMEOUT)
                        return false;
                    check(result, "wait draw batch");
                    lock.lock();
                    batch->completed = true;
                    return true;
                }
                struct PipelineKey {
                        // SpirvModule ids: equal sources share one cached module, so comparing ids
                        // replaces copying and comparing whole SPIR-V word vectors on every draw.
                        std::uint64_t vertex{}, fragment{};
                        std::vector<std::uint32_t> bindings;
                        unsigned channelMask{};
                        std::array<unsigned, 11> blend{};
                        std::array<unsigned, 9> depth{};
                        unsigned topology{}, colorFormat{}, cull{};
                        bool depthBias{};
                        unsigned attributeStride{}; // compact program inputs (0: full RasterDraw::Vertex)
                        // Fused passes of a split draw: format, channel mask, then blendKey().
                        std::vector<std::array<unsigned, 13>> fused;
                        // Formats of the attachments after the draw's own, which it leaves untouched.
                        std::vector<unsigned> unwritten;
                        auto operator<=>(const PipelineKey &) const = default;

                        // The key without its shaders, as words a later session can read back (see
                        // PipelineRecipe). Change the version whenever a word changes its meaning.
                        static constexpr std::uint32_t kStateVersion = 1;
                        std::vector<std::uint32_t> stateWords() const
                        {
                            std::vector<std::uint32_t> words{kStateVersion, channelMask, topology, colorFormat, cull, depthBias, attributeStride};
                            words.insert(words.end(), blend.begin(), blend.end());
                            words.insert(words.end(), depth.begin(), depth.end());
                            words.push_back(std::uint32_t(bindings.size()));
                            words.insert(words.end(), bindings.begin(), bindings.end());
                            words.push_back(std::uint32_t(fused.size()));
                            for (const auto &target: fused)
                                words.insert(words.end(), target.begin(), target.end());
                            words.push_back(std::uint32_t(unwritten.size()));
                            words.insert(words.end(), unwritten.begin(), unwritten.end());
                            return words;
                        }
                        // Nullopt unless every word is one stateWords() could have written: they come from a file.
                        static std::optional<PipelineKey> fromStateWords(std::span<const std::uint32_t> words)
                        {
                            bool valid = true;
                            const auto next = [&](std::uint32_t limit = 0xFFFFFFFFu) {
                                if (words.empty() || words.front() > limit) {
                                    valid = false;
                                    return 0u;
                                }
                                const auto word = words.front();
                                words = words.subspan(1);
                                return word;
                            };
                            constexpr auto lastFormat = unsigned(ColorFormat::RGBA16Unorm);
                            // Enabled, then source, destination and operation twice, then the constant color.
                            const auto nextBlend = [&](auto out) {
                                constexpr std::array<std::uint32_t, 11> limits{1, 31, 31, 4, 31, 31, 4, 255, 255, 255, 255};
                                for (const auto limit: limits)
                                    *out++ = next(limit);
                            };
                            if (next() != kStateVersion)
                                return std::nullopt;
                            PipelineKey key;
                            key.channelMask = next(15);
                            key.topology = next(unsigned(RasterDraw::Topology::Points));
                            key.colorFormat = next(lastFormat);
                            key.cull = next(7);
                            key.depthBias = next(1);
                            key.attributeStride = next(16);
                            nextBlend(key.blend.begin());
                            constexpr std::array<std::uint32_t, 9> depthLimits{unsigned(DepthFormat::UNorm24) + 1, 1, 1, 7, 1, 0xFFFFFFFFu,
                                                                              0xFFFFFFFFu, 0xFFFFFFFFu, 1};
                            for (std::size_t i = 0; i < key.depth.size(); ++i)
                                key.depth[i] = next(depthLimits[i]);
                            valid &= bool(key.depth[0]) == bool(key.depth[1]);
                            std::uint64_t seen = 1ull | 1ull << 17; // the uniform buffers
                            for (auto count = next(32); valid && count; --count) {
                                key.bindings.push_back(next(33));
                                valid &= !(seen >> key.bindings.back() & 1);
                                seen |= 1ull << key.bindings.back();
                            }
                            for (auto count = next(7); valid && count; --count) {
                                auto &target = key.fused.emplace_back();
                                target[0] = next(lastFormat);
                                target[1] = next(15);
                                nextBlend(target.begin() + 2);
                            }
                            for (auto count = next(8); valid && count; --count) {
                                key.unwritten.push_back(next());
                                bool known = false;
                                for (unsigned format = 0; format <= lastFormat; ++format)
                                    known |= key.unwritten.back() == unsigned(colorVkFormat(ColorFormat(format)));
                                valid &= known;
                            }
                            return valid && words.empty() ? std::optional(key) : std::nullopt;
                        }
                };
                // A color attachment of a fused split pass. Pass i is output location i; the draw's
                // own target comes last.
                struct FusedTarget {
                        std::shared_ptr<ColorImage> color;
                        std::shared_ptr<ColorImage> source; // version to copy into `color` first; null when rendered in place
                        ColorFormat format{};
                        unsigned channelMask{};
                        RasterDraw::Blend blend;
                };
                struct PipelineBundle {
                        std::array<VkDescriptorSetLayout, 2> setLayouts{}; // see stageSet()
                        VkPipelineLayout layout{};
                        VkPipeline pipeline{};
                };
                VkInstance instance{};
                VkPhysicalDevice physical{};
                VkDevice device{};
                VkQueue queue{};
                VkPipelineCache pipelineCache{};
                // MoltenVK translates and compiles a shader (70 ms on average) while it holds the lock
                // of the pipeline cache the shader goes to: threads sharing one cache compile one
                // shader at a time. With cacheLookups, pipelineCache only answers for the shaders it
                // was loaded with. New ones go to one of these caches, which it takes in when stored.
                bool cacheLookups{};
                std::array<VkPipelineCache, 64> newShaderCaches{};
                VkPhysicalDeviceProperties deviceProperties{};
                std::uint32_t family{};
                std::string deviceName;
                bool discrete{}; // separate VRAM: host-visible memory sits across PCIe
                std::uint64_t readbackTransfers{}, residentTextureCopies{}, directTextureBindings{}, directTextureBytes{}, residentVertexHits{},
                        assembledTextureHits{}, assembledTextureRefreshes{}, fusedColorPasses{};
                bool independentBlend{}; // attachments of one pass may blend and mask differently
                std::uint64_t targetUploadTransfers{}, targetCopyTransfers{}, fullOverwriteDraws{}, targetClears{}, depthClears{};
                std::atomic<std::uint64_t> pipelineCreations{}, storedPipelineHits{};
                // Driver binaries of created pipelines, reused by later runs (see pipelineBlobKey).
                // MoltenVK's cache holds translated shaders, kept in one file (PipelineCacheStore) instead.
                PipelineBlobStore pipelineBlobs{PipelineCacheStore::kEnabled && !std::getenv("WEMU_PIPELINE_CACHE_DIR")
                                                        ? std::string{}
                                                        : PipelineBlobStore::defaultDirectory()};
                std::uint64_t deviceSignature{};
                std::shared_ptr<RecipeNotes> notes; // null: this session records nothing
                VkDescriptorSetLayout depthQuantizeSetLayout{};
                VkPipelineLayout depthQuantizeLayout{};
                VkPipeline depthQuantizePipeline{};
                bool computeQueue{};
                bool cubeArrays{}, biasClamp{}, blockTextures{}, depthClamp{};
                unsigned timestampBits{};
                float timestampPeriod{}, maxSamplerLodBias{};
                std::unordered_map<VkFormat, VkFormatProperties> formatPropertiesCache;
                std::mutex formatPropertiesMutex;
                const VkFormatProperties &formatProperties(VkFormat format)
                {
                    // Entries are never erased, so references stay valid after unlocking.
                    std::lock_guard lock(formatPropertiesMutex);
                    auto [entry, inserted] = formatPropertiesCache.try_emplace(format);
                    if (inserted)
                        vkGetPhysicalDeviceFormatProperties(physical, format, &entry->second);
                    return entry->second;
                }
                std::map<PipelineKey, PipelineBundle> pipelines;
                struct TextureEntry {
                        std::shared_ptr<CachedTexture> value;
                        std::uint64_t bytes{}, used{};
                };
                // Hashed: ordered maps compared key vectors word by word on every lookup.
                std::unordered_map<std::vector<std::uint64_t>, TextureEntry, KeyWordsHash, KeyWordsEqual> textures;
                std::unordered_map<std::vector<std::uint64_t>, std::weak_ptr<CachedTexture>, KeyWordsHash, KeyWordsEqual> retainedTextures;
                std::uint64_t textureBytes{}, textureClock{}, textureUploads{}, textureHits{};
                std::shared_ptr<TextureMemoryUsage> textureMemory = std::make_shared<TextureMemoryUsage>();
                // Shared texture LRU. A race frame samples hundreds of distinct textures; evicting them
                // every frame re-uploads each one. In-flight users retain their own references.
                static constexpr std::uint64_t textureBudget = 1536ull * 1024 * 1024;
                static constexpr std::size_t textureEntryLimit = 2048;
                void evictTextures(std::uint64_t incoming)
                {
                    while (!textures.empty() && (textureBytes + incoming > textureBudget || textures.size() >= textureEntryLimit)) {
                        const auto oldest = std::min_element(textures.begin(), textures.end(),
                                                             [](const auto &a, const auto &b) { return a.second.used < b.second.used; });
                        textureBytes -= oldest->second.bytes;
                        textures.erase(oldest);
                    }
                }
                void admitTexture(std::vector<std::uint64_t> key, const std::shared_ptr<CachedTexture> &texture)
                {
                    if (retainedTextures.size() >= 4096) {
                        std::erase_if(retainedTextures, [](const auto &entry) { return entry.second.expired(); });
                        if (retainedTextures.size() >= 4096)
                            retainedTextures.clear();
                    }
                    retainedTextures[key] = texture;
                    textures.emplace(std::move(key), TextureEntry{texture, texture->bytes, ++textureClock});
                    textureBytes += texture->bytes;
                    ++textureUploads;
                }
                void drainNoThrow() noexcept
                {
                    std::lock_guard lock(submission);
                    try {
                        flush();
                    } catch (...) {
                        // Failed submissions were never queued. Teardown still
                        // drains earlier work without propagating exceptions.
                        pendingCommands.clear();
                        pendingBatch.reset();
                    }
                    if (device)
                        vkDeviceWaitIdle(device);
                    for (const auto &batch: batches)
                        batch->completed = true;
                    pendingCommands.clear();
                    pendingBatch.reset();
                }
                // Pipelines depend on attachment formats only through render-pass compatibility, so any
                // pass with the draw's color/depth formats can create one. Modules are only needed
                // while compiling. Owners never destroy cached handles; clearPipelines() does.
                // Names the stored driver binary of a pipeline: the device and driver, both SPIR-V
                // modules (key ids are per process) and the fixed-function state in the key.
                std::uint64_t pipelineBlobKey(const PipelineKey &key, const SpirvModule &vertex, const SpirvModule &fragment) const
                {
                    auto hash = hashBytes(&deviceSignature, sizeof(deviceSignature));
                    hash = hashBytes(vertex.words.data(), vertex.words.size() * sizeof(std::uint32_t), hash);
                    hash = hashBytes(fragment.words.data(), fragment.words.size() * sizeof(std::uint32_t), hash);
                    hash = hashBytes(key.bindings.data(), key.bindings.size() * sizeof(std::uint32_t), hash);
                    hash = hashBytes(key.blend.data(), key.blend.size() * sizeof(unsigned), hash);
                    hash = hashBytes(key.depth.data(), key.depth.size() * sizeof(unsigned), hash);
                    hash = hashBytes(key.fused.data(), key.fused.size() * sizeof(key.fused[0]), hash);
                    hash = hashBytes(key.unwritten.data(), key.unwritten.size() * sizeof(unsigned), hash);
                    const std::array<unsigned, 8> state{key.channelMask,
                                                        key.topology,
                                                        key.colorFormat,
                                                        key.cull,
                                                        key.depthBias,
                                                        key.attributeStride,
                                                        unsigned(key.bindings.size()),
                                                        unsigned(key.fused.size())};
                    return hashBytes(state.data(), state.size() * sizeof(unsigned), hash);
                }
                // Creates the pipeline through the shared cache, or through one of newShaderCaches when
                // it lacks a shader. Pipelines with the same fragment shader use the same one.
                VkResult createPipeline(const VkGraphicsPipelineCreateInfo &info, const SpirvModule &fragment, VkPipeline &pipeline)
                {
                    if (!cacheLookups)
                        return vkCreateGraphicsPipelines(device, pipelineCache, 1, &info, nullptr, &pipeline);
                    auto lookup = info;
                    lookup.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT;
                    const auto result = vkCreateGraphicsPipelines(device, pipelineCache, 1, &lookup, nullptr, &pipeline);
                    if (result != VK_PIPELINE_COMPILE_REQUIRED_EXT) {
                        storedPipelineHits += result == VK_SUCCESS;
                        return result;
                    }
                    const auto cache = newShaderCaches[(fragment.id * 0x9E3779B97F4A7C15ull) >> 32 & (newShaderCaches.size() - 1)];
                    return vkCreateGraphicsPipelines(device, cache, 1, &info, nullptr, &pipeline);
                }
                // Creates the pipeline through a cache seeded with its stored driver binary, and
                // stores the binary the driver produced when it differs (first run, new driver).
                VkResult createStoredPipeline(const VkGraphicsPipelineCreateInfo &info, const SpirvModule &fragment, std::uint64_t blobKey,
                                              bool keep, VkPipeline &pipeline)
                {
                    if (!keep)
                        return vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
                    if (!pipelineBlobs.enabled())
                        return createPipeline(info, fragment, pipeline);
                    const auto stored = pipelineBlobs.load(blobKey);
                    VkPipelineCacheCreateInfo seeded{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
                    seeded.initialDataSize = stored.size();
                    seeded.pInitialData = stored.data();
                    VkPipelineCache cache{};
                    if (vkCreatePipelineCache(device, &seeded, nullptr, &cache) != VK_SUCCESS)
                        return vkCreateGraphicsPipelines(device, pipelineCache, 1, &info, nullptr, &pipeline);
                    const auto result = vkCreateGraphicsPipelines(device, cache, 1, &info, nullptr, &pipeline);
                    std::size_t size{};
                    if (result == VK_SUCCESS && vkGetPipelineCacheData(device, cache, &size, nullptr) == VK_SUCCESS && size) {
                        std::vector<std::byte> produced(size);
                        if (vkGetPipelineCacheData(device, cache, &size, produced.data()) == VK_SUCCESS) {
                            produced.resize(size);
                            if (produced == stored)
                                ++storedPipelineHits;
                            else
                                pipelineBlobs.store(blobKey, produced);
                        }
                    }
                    vkDestroyPipelineCache(device, cache, nullptr);
                    return result;
                }
                // Pipelines being compiled by the compiler threads, completed into `pipelines`.
                std::mutex pipelineMutex;
                std::map<PipelineKey, std::shared_future<void>> compiling;
                std::unique_ptr<PipelineCompiler> compiler;
                // The fixed-function state a pipeline is built from (viewport and scissor are dynamic):
                // a copy owning nothing of the draw, for compiler threads.
                struct PipelineState {
                        static const Latte::FragmentShader &noShader()
                        {
                            static const Latte::FragmentShader shader;
                            return shader;
                        }
                        RasterDraw draw{noShader(), {}, {}, {}, {}};
                        std::vector<FusedTarget> fused; // without their images
                        PipelineState(const RasterDraw &source, std::span<const FusedTarget> targets)
                        {
                            for (const auto &target: targets)
                                fused.push_back({{}, {}, target.format, target.channelMask, target.blend});
                            copy(source);
                        }
                        // The state a key was made from. `translated`: the vertex shader is the guest's.
                        PipelineState(const PipelineKey &key, bool translated)
                        {
                            const auto blendOf = [](const auto *word) {
                                RasterDraw::Blend blend{bool(word[0]), word[1], word[2], word[3], word[4], word[5], word[6]};
                                for (unsigned i = 0; i < 4; ++i)
                                    blend.constant[i] = std::uint8_t(word[7 + i]);
                                return blend;
                            };
                            for (const auto &target: key.fused)
                                fused.push_back({{}, {}, ColorFormat(target[0]), target[1], blendOf(target.data() + 2)});
                            RasterDraw source{noShader(), {}, {}, {}, {}};
                            source.channelMask = key.channelMask;
                            source.blend = blendOf(key.blend.data());
                            source.depth.format = key.depth[0] ? DepthFormat(key.depth[0] - 1) : DepthFormat::Float32;
                            source.depth.test = key.depth[1];
                            source.depth.write = key.depth[2];
                            source.depth.compare = key.depth[3];
                            source.depth.clamp = key.depth[4];
                            source.depth.stencil.control = key.depth[5];
                            source.depth.stencil.masks = {key.depth[6], key.depth[7]};
                            source.depth.stencil.test = key.depth[5];
                            source.topology = RasterDraw::Topology(key.topology);
                            source.colorFormat = ColorFormat(key.colorFormat);
                            source.vertexStage.shader = translated ? std::make_shared<const Latte::VertexShader>() : nullptr;
                            source.vertexStage.attributeStride = key.attributeStride;
                            source.cullFront = key.cull & 1;
                            source.cullBack = key.cull & 2;
                            source.frontFaceClockwise = key.cull & 4;
                            source.depthBias.enabled = key.depthBias;
                            copy(source);
                        }

                    private:
                        void copy(const RasterDraw &source)
                        {
                            static const auto anyVertexShader = std::make_shared<const Latte::VertexShader>();
                            draw.width = source.width;
                            draw.height = source.height;
                            draw.scissor = source.scissor;
                            draw.channelMask = source.channelMask;
                            draw.blend = source.blend;
                            draw.depth.test = source.depth.test;
                            draw.depth.write = source.depth.write;
                            draw.depth.compare = source.depth.compare;
                            draw.depth.format = source.depth.format;
                            draw.depth.width = source.depth.width;
                            draw.depth.height = source.depth.height;
                            draw.depth.clamp = source.depth.clamp;
                            draw.depth.stencil.test = source.depth.stencil.test;
                            draw.depth.stencil.control = source.depth.stencil.control;
                            draw.depth.stencil.masks = source.depth.stencil.masks;
                            draw.topology = source.topology;
                            draw.colorFormat = source.colorFormat;
                            draw.vertexStage.shader = source.vertexStage.shader ? anyVertexShader : nullptr;
                            draw.vertexStage.attributeStride = source.vertexStage.attributeStride;
                            draw.cullFront = source.cullFront;
                            draw.cullBack = source.cullBack;
                            draw.frontFaceClockwise = source.frontFaceClockwise;
                            draw.depthBias.enabled = source.depthBias.enabled;
                        }
                };
                void destroyBundle(const PipelineBundle &bundle) noexcept
                {
                    vkDestroyPipeline(device, bundle.pipeline, nullptr);
                    vkDestroyPipelineLayout(device, bundle.layout, nullptr);
                    for (const auto layout: bundle.setLayouts)
                        vkDestroyDescriptorSetLayout(device, layout, nullptr);
                }
                const PipelineBundle &remember(const PipelineKey &key, const PipelineBundle &created)
                {
                    std::lock_guard lock(pipelineMutex);
                    const auto [it, inserted] = pipelines.emplace(key, created);
                    if (!inserted)
                        destroyBundle(created); // compiled twice: keep the first
                    return it->second;
                }
                const PipelineBundle &pipelineFor(const PipelineKey &key, const SpirvModule &vertex, const SpirvModule &fragment,
                                                  const RasterDraw &draw, const std::vector<unsigned> &textureBindings, VkRenderPass pass,
                                                  std::span<const FusedTarget> fused = {})
                {
                    std::shared_future<void> pending;
                    {
                        std::lock_guard lock(pipelineMutex);
                        if (const auto it = pipelines.find(key); it != pipelines.end())
                            return it->second;
                        if (const auto it = compiling.find(key); it != compiling.end())
                            pending = it->second;
                    }
                    if (pending.valid()) {
                        const LagLog::Span lag(LagLog::Work::PipelineWait);
                        pending.wait();
                        std::lock_guard lock(pipelineMutex);
                        if (const auto it = pipelines.find(key); it != pipelines.end())
                            return it->second;
                        // The compiler thread failed: build here to report the error.
                    }
                    return remember(key, buildPipeline(key, vertex, fragment, draw, textureBindings, pass, fused));
                }
                // Starts compiling the pipeline of a draw about to be queued, unless it exists.
                void prefetchPipeline(const PipelineKey &key, std::shared_ptr<const SpirvModule> vertex, std::shared_ptr<const SpirvModule> fragment,
                                      const RasterDraw &draw, std::span<const FusedTarget> fused, VkRenderPass pass)
                {
                    if (!compiler)
                        return;
                    std::lock_guard lock(pipelineMutex);
                    if (pipelines.contains(key) || compiling.contains(key))
                        return;
                    auto state = std::make_shared<const PipelineState>(draw, fused);
                    auto task = std::make_shared<std::packaged_task<void()>>(
                            [this, key, vertex = std::move(vertex), fragment = std::move(fragment), state, pass] {
                                const auto finish = [&] {
                                    std::lock_guard done(pipelineMutex);
                                    compiling.erase(key);
                                };
                                try {
                                    remember(key, buildPipeline(key, *vertex, *fragment, state->draw, key.bindings, pass, state->fused));
                                } catch (...) {
                                    finish();
                                    throw;
                                }
                                finish();
                            });
                    compiling.emplace(key, task->get_future().share());
                    compiler->push([task] { (*task)(); });
                }
                void waitForCompiles()
                {
                    std::vector<std::shared_future<void>> pending;
                    {
                        std::lock_guard lock(pipelineMutex);
                        for (const auto &[key, future]: compiling)
                            pending.push_back(future);
                    }
                    for (const auto &future: pending)
                        future.wait();
                }
                // Without `keep`, the pipeline cache of the next sessions is not told of it.
                PipelineBundle buildPipeline(const PipelineKey &key, const SpirvModule &vertex, const SpirvModule &fragment, const RasterDraw &draw,
                                             const std::vector<unsigned> &textureBindings, VkRenderPass pass, std::span<const FusedTarget> fused,
                                             bool keep = true)
                {
                    LagLog::Span lag(LagLog::Work::Pipeline);
                    const SpirvModule *shaders[]{&vertex, &fragment};
                    if (!vertex.validated() || !fragment.validated()) {
                        // Found out after the draw was queued: it draws nothing, and the next ones
                        // with these modules leave the GPU path.
                        Utils::Log::error("[NATIVE_VULKAN] {}", !vertex.validated() ? vertex.failure() : fragment.failure());
                        static SpirvCompiler compiler;
                        static const auto nowhere = compiler.compile(ShaderStage::Vertex, "#version 450\nvoid main() { gl_Position = vec4(0.0); }\n");
                        static const auto nothing = compiler.compile(ShaderStage::Fragment, "#version 450\nvoid main() { discard; }\n");
                        shaders[0] = nowhere.get();
                        shaders[1] = nothing.get();
                    }
                    PipelineBundle created;
                    for (unsigned set = 0; set < created.setLayouts.size(); ++set) {
                        const VkShaderStageFlags stage = set ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
                        std::vector<VkDescriptorSetLayoutBinding> bindings{
                                {set * kVertexBindings, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, stage, nullptr}};
                        for (const auto binding: textureBindings)
                            if (stageSet(binding) == set)
                                bindings.push_back({binding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, stage, nullptr});
                        VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                        si.bindingCount = bindings.size();
                        si.pBindings = bindings.data();
                        check(vkCreateDescriptorSetLayout(device, &si, nullptr, &created.setLayouts[set]), "create descriptor layout");
                    }
                    std::vector<VkShaderModule> modules;
                    VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 128};
                    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                    li.setLayoutCount = unsigned(created.setLayouts.size());
                    li.pSetLayouts = created.setLayouts.data();
                    li.pushConstantRangeCount = 1;
                    li.pPushConstantRanges = &push;
                    check(vkCreatePipelineLayout(device, &li, nullptr, &created.layout), "create pipeline layout");
                    VkPipelineShaderStageCreateInfo stages[2]{};
                    for (unsigned i = 0; i < 2; ++i) {
                        const auto &code = shaders[i]->words;
                        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                        mi.codeSize = code.size() * sizeof(std::uint32_t);
                        mi.pCode = code.data();
                        VkShaderModule module{};
                        check(vkCreateShaderModule(device, &mi, nullptr, &module), "create shader");
                        modules.push_back(module);
                        stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
                        stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
                        stages[i].module = module;
                        stages[i].pName = "main";
                    }
                    VkVertexInputBindingDescription vertexBindings[2]{{0, sizeof(RasterDraw::Vertex), VK_VERTEX_INPUT_RATE_VERTEX}};
                    VkVertexInputAttributeDescription attributes[18]{};
                    VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
                    input.pVertexBindingDescriptions = vertexBindings;
                    input.pVertexAttributeDescriptions = attributes;
                    if (const auto stride = key.attributeStride) {
                        // Translated programs read locations 1..16 only. The first `stride` come from
                        // the compact buffer, the rest from a constant defaults buffer (stride 0).
                        vertexBindings[0] = {0, stride * unsigned(sizeof(float) * 4), VK_VERTEX_INPUT_RATE_VERTEX};
                        vertexBindings[1] = {1, 0, VK_VERTEX_INPUT_RATE_VERTEX};
                        for (unsigned i = 0; i < 16; ++i)
                            attributes[i] = {i + 1, i < stride ? 0u : 1u, VK_FORMAT_R32G32B32A32_SFLOAT, unsigned(i * sizeof(float) * 4)};
                        input.vertexBindingDescriptionCount = 2;
                        input.vertexAttributeDescriptionCount = 16;
                    } else {
                        attributes[0] = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
                        for (unsigned i = 0; i < 16; ++i)
                            attributes[i + 1] = {i + 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT,
                                                 unsigned(offsetof(RasterDraw::Vertex, inputs) + i * sizeof(float) * 4)};
                        attributes[17] = {17, 0, VK_FORMAT_R32G32_SFLOAT, unsigned(offsetof(RasterDraw::Vertex, z))};
                        input.vertexBindingDescriptionCount = 1;
                        input.vertexAttributeDescriptionCount = 18;
                    }
                    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
                    assembly.topology =
                            draw.topology == RasterDraw::Topology::Points ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                    VkViewport viewport{0, 0, float(rasterWidth(draw)), float(rasterHeight(draw)), 0, 1};
                    const auto scissor = clippedScissor(draw);
                    VkPipelineViewportStateCreateInfo viewportState{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
                    viewportState.viewportCount = viewportState.scissorCount = 1;
                    viewportState.pViewports = &viewport;
                    viewportState.pScissors = &scissor;
                    constexpr VkDynamicState dynamicStates[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS};
                    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
                    dynamic.dynamicStateCount = std::size(dynamicStates);
                    dynamic.pDynamicStates = dynamicStates;
                    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
                    raster.polygonMode = VK_POLYGON_MODE_FILL;
                    raster.cullMode = (draw.cullFront ? VK_CULL_MODE_FRONT_BIT : 0) | (draw.cullBack ? VK_CULL_MODE_BACK_BIT : 0);
                    raster.frontFace = draw.frontFaceClockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
                    raster.lineWidth = 1;
                    raster.depthBiasEnable = draw.depthBias.enabled && draw.depth.format == DepthFormat::Float32;
                    raster.depthClampEnable = draw.depth.clamp;
                    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
                    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
                    const auto attachmentBlend = [](unsigned channelMask, const RasterDraw::Blend &state) {
                        VkPipelineColorBlendAttachmentState blend{};
                        blend.colorWriteMask = channelMask;
                        if (state.enabled) {
                            blend.blendEnable = VK_TRUE;
                            const auto colorSource = blendFactor(state.colorSource);
                            const auto colorDestination = blendFactor(state.colorDestination);
                            const auto alphaSource = blendFactor(state.alphaSource);
                            const auto alphaDestination = blendFactor(state.alphaDestination);
                            if (!colorSource || !colorDestination || !alphaSource || !alphaDestination)
                                throw std::runtime_error("Unsupported blend factors");
                            blend.srcColorBlendFactor = *colorSource;
                            blend.dstColorBlendFactor = *colorDestination;
                            blend.colorBlendOp = blendOperation(state.colorOperation);
                            blend.srcAlphaBlendFactor = *alphaSource;
                            blend.dstAlphaBlendFactor = *alphaDestination;
                            blend.alphaBlendOp = blendOperation(state.alphaOperation);
                        }
                        return blend;
                    };
                    std::vector<VkPipelineColorBlendAttachmentState> blends;
                    for (const auto &target: fused)
                        blends.push_back(attachmentBlend(target.channelMask, target.blend));
                    blends.push_back(attachmentBlend(draw.channelMask, draw.blend));
                    VkPipelineColorBlendStateCreateInfo blending{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
                    if (depthOnly(draw))
                        blends.clear();
                    blends.resize(blends.size() + key.unwritten.size()); // no channel enabled
                    blending.attachmentCount = unsigned(blends.size());
                    blending.pAttachments = blends.data();
                    for (unsigned i = 0; i < 4; ++i)
                        blending.blendConstants[i] = float(draw.blend.constant[i]) / 255.0f;
                    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
                    gp.stageCount = 2;
                    gp.pStages = stages;
                    gp.pVertexInputState = &input;
                    gp.pInputAssemblyState = &assembly;
                    gp.pViewportState = &viewportState;
                    gp.pDynamicState = &dynamic;
                    gp.pRasterizationState = &raster;
                    gp.pMultisampleState = &samples;
                    gp.pColorBlendState = &blending;
                    VkPipelineDepthStencilStateCreateInfo depthState{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
                    depthState.depthTestEnable = draw.depth.test;
                    depthState.depthWriteEnable = draw.depth.test && draw.depth.write;
                    depthState.depthCompareOp = VkCompareOp(draw.depth.compare);
                    depthState.stencilTestEnable = draw.depth.stencil.test;
                    if (draw.depth.stencil.test) {
                        const auto face = [&](unsigned shift, std::uint32_t mask) {
                            VkStencilOpState state{};
                            state.compareOp = VkCompareOp((draw.depth.stencil.control >> shift) & 7);
                            state.failOp = VkStencilOp((draw.depth.stencil.control >> (shift + 3)) & 7);
                            state.passOp = VkStencilOp((draw.depth.stencil.control >> (shift + 6)) & 7);
                            state.depthFailOp = VkStencilOp((draw.depth.stencil.control >> (shift + 9)) & 7);
                            state.compareMask = (mask >> 8) & 255;
                            state.writeMask = (mask >> 16) & 255;
                            state.reference = mask & 255;
                            return state;
                        };
                        depthState.front = face(8, draw.depth.stencil.masks[0]);
                        depthState.back = (draw.depth.stencil.control & (1u << 7)) ? face(20, draw.depth.stencil.masks[1]) : depthState.front;
                    }
                    gp.pDepthStencilState = &depthState;
                    gp.layout = created.layout;
                    gp.renderPass = pass;
                    check(createStoredPipeline(gp, *shaders[1], pipelineBlobKey(key, *shaders[0], *shaders[1]), keep, created.pipeline), "create pipeline");
                    for (auto module: modules)
                        vkDestroyShaderModule(device, module, nullptr);
                    ++pipelineCreations;
                    if (notes && shaders[0] == &vertex)
                        notes->pipeline(vertex.id, fragment.id, key.stateWords());
                    lag.describe([&] {
                        return std::format("pipeline: vertex {} pixel {}, format {}, mask {:x}{}{}{}", notes ? notes->name(vertex.id) : "?",
                                           notes ? notes->name(fragment.id) : "?", key.colorFormat, key.channelMask,
                                           key.blend[0] ? ", blending" : "", key.fused.empty() ? "" : std::format(", {} targets", key.fused.size() + 1),
                                           key.depth[0] ? std::format(", depth {}", key.depth[0] - 1) : "");
                    });
                    return created;
                }
                void destroyPipelines() noexcept
                {
                    waitForCompiles();
                    std::lock_guard lock(pipelineMutex);
                    for (const auto &[key, bundle]: pipelines)
                        destroyBundle(bundle);
                    pipelines.clear();
                }
                void clearPipelines()
                {
                    flush();
                    if (device)
                        vkDeviceWaitIdle(device);
                    destroyPipelines();
                }
                ~Context()
                {
                    if (compiler)
                        compiler->stop(); // its threads use the device
                    drainNoThrow();
                    batches.clear();
                    textures.clear();
                    if (device)
                        destroyPipelines();
                    if (depthQuantizePipeline)
                        vkDestroyPipeline(device, depthQuantizePipeline, nullptr);
                    if (depthQuantizeLayout)
                        vkDestroyPipelineLayout(device, depthQuantizeLayout, nullptr);
                    if (depthQuantizeSetLayout)
                        vkDestroyDescriptorSetLayout(device, depthQuantizeSetLayout, nullptr);
                    if (pipelineCache) {
                        if (PipelineCacheStore::kEnabled && pipelineCreations)
                            storePipelineCache();
                        vkDestroyPipelineCache(device, pipelineCache, nullptr);
                    }
                    for (const auto cache: newShaderCaches)
                        if (cache)
                            vkDestroyPipelineCache(device, cache, nullptr);
                    if (device)
                        vkDestroyDevice(device, nullptr);
                    if (instance)
                        vkDestroyInstance(instance, nullptr);
                }
                void initialize()
                {
                    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
                    std::vector<const char *> instanceExtensions;
                    Portability::enableEnumeration(ii, instanceExtensions);
                    check(vkCreateInstance(&ii, nullptr, &instance), "create instance");
                    std::uint32_t count = 0;
                    check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "enumerate devices");
                    std::vector<VkPhysicalDevice> devices(count);
                    check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "enumerate devices");
                    int bestScore = -1;
                    for (auto candidate: devices) {
                        VkFormatProperties format{};
                        vkGetPhysicalDeviceFormatProperties(candidate, VK_FORMAT_R32G32B32A32_SFLOAT, &format);
                        if (!(format.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
                            continue;
                        std::uint32_t n = 0;
                        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &n, nullptr);
                        std::vector<VkQueueFamilyProperties> queues(n);
                        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &n, queues.data());
                        VkPhysicalDeviceProperties candidateProps{};
                        vkGetPhysicalDeviceProperties(candidate, &candidateProps);
                        if (candidateProps.limits.maxVertexInputAttributes < 18 || candidateProps.limits.maxVertexOutputComponents < 72 ||
                            candidateProps.limits.maxFragmentInputComponents < 72 || candidateProps.limits.maxPushConstantsSize < 128)
                            continue;
                        const int score = candidateProps.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                                          : candidateProps.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                                          : candidateProps.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU            ? 0
                                                                                                                : 1;
                        for (unsigned i = 0; i < n; ++i) {
                            if (queues[i].queueCount && (queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                                if (score > bestScore) {
                                    physical = candidate;
                                    family = i;
                                    timestampBits = queues[i].timestampValidBits;
                                    computeQueue = (queues[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0;
                                    bestScore = score;
                                }
                                break;
                            }
                        }
                    }
                    if (!physical)
                        throw std::runtime_error("No Vulkan graphics device with float color target support");
                    VkPhysicalDeviceProperties props{};
                    vkGetPhysicalDeviceProperties(physical, &props);
                    deviceName = props.deviceName;
                    discrete = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
                    timestampPeriod = props.limits.timestampPeriod;
                    maxSamplerLodBias = props.limits.maxSamplerLodBias;
                    deviceSignature = hashBytes(props.pipelineCacheUUID, sizeof(props.pipelineCacheUUID));
                    const std::array<std::uint32_t, 3> identity{props.vendorID, props.deviceID, props.driverVersion};
                    deviceSignature = hashBytes(identity.data(), sizeof(identity), deviceSignature);
                    Utils::Log::error("[NATIVE_VULKAN] device={}", deviceName);
                    const float priority = 1.0f;
                    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
                    qi.queueFamilyIndex = family;
                    qi.queueCount = 1;
                    qi.pQueuePriorities = &priority;
                    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
                    di.queueCreateInfoCount = 1;
                    di.pQueueCreateInfos = &qi;
                    VkPhysicalDeviceFeatures features{};
                    vkGetPhysicalDeviceFeatures(physical, &features);
                    cubeArrays = features.imageCubeArray;
                    biasClamp = features.depthBiasClamp;
                    blockTextures = features.textureCompressionBC;
                    depthClamp = features.depthClamp;
                    VkPhysicalDeviceFeatures enabled{};
                    enabled.imageCubeArray = features.imageCubeArray;
                    enabled.depthBiasClamp = features.depthBiasClamp;
                    enabled.textureCompressionBC = features.textureCompressionBC;
                    enabled.depthClamp = features.depthClamp;
                    independentBlend = features.independentBlend;
                    enabled.independentBlend = features.independentBlend;
                    di.pEnabledFeatures = &enabled;
                    std::vector<const char *> deviceExtensions;
                    Portability::enableSubset(physical, deviceExtensions);
                    cacheLookups = Portability::enableCacheLookups(physical, deviceExtensions);
                    VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT cacheControl{
                            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT, nullptr, VK_TRUE};
                    if (cacheLookups)
                        di.pNext = &cacheControl;
                    di.enabledExtensionCount = static_cast<std::uint32_t>(deviceExtensions.size());
                    di.ppEnabledExtensionNames = deviceExtensions.data();
                    check(vkCreateDevice(physical, &di, nullptr, &device), "create device");
                    vkGetDeviceQueue(device, family, 0, &queue);

                    deviceProperties = props;
                    const auto seed = PipelineCacheStore::load(SpirvCompiler::defaultCacheDirectory(), deviceProperties);
                    VkPipelineCacheCreateInfo cache{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
                    cache.initialDataSize = seed.size();
                    cache.pInitialData = seed.empty() ? nullptr : seed.data();
                    if (seed.empty() || vkCreatePipelineCache(device, &cache, nullptr, &pipelineCache) != VK_SUCCESS) {
                        cache.initialDataSize = 0;
                        cache.pInitialData = nullptr;
                        check(vkCreatePipelineCache(device, &cache, nullptr, &pipelineCache), "create pipeline cache");
                    }
                    if (cacheLookups) {
                        const VkPipelineCacheCreateInfo empty{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
                        for (auto &added: newShaderCaches)
                            check(vkCreatePipelineCache(device, &empty, nullptr, &added), "create pipeline cache");
                    }
                    if (const auto threads = PipelineCompiler::defaultThreads())
                        compiler = std::make_unique<PipelineCompiler>(threads);
                }
                void storePipelineCache() noexcept
                {
                    if (cacheLookups &&
                        vkMergePipelineCaches(device, pipelineCache, std::uint32_t(newShaderCaches.size()), newShaderCaches.data()) != VK_SUCCESS)
                        return;
                    std::size_t bytes = 0;
                    if (vkGetPipelineCacheData(device, pipelineCache, &bytes, nullptr) != VK_SUCCESS || !bytes)
                        return;
                    try {
                        std::vector<std::uint8_t> data(bytes);
                        if (vkGetPipelineCacheData(device, pipelineCache, &bytes, data.data()) != VK_SUCCESS)
                            return;
                        data.resize(bytes);
                        PipelineCacheStore::store(SpirvCompiler::defaultCacheDirectory(), deviceProperties, data);
                    } catch (...) {
                    }
                }
                void initializeDepthQuantizer()
                {
                    if (depthQuantizePipeline)
                        return;
                    SpirvCompiler compiler;
                    const auto module = compiler.compile(ShaderStage::Compute, R"(#version 450
layout(local_size_x=8,local_size_y=8) in;
layout(set=0,binding=0,std430) buffer Depth { float values[]; } depth;
layout(push_constant) uniform Dimensions { uint width; uint height; float maximum; } dimensions;
float normalizedInteger(uint value,uint maximum) {
    if(value==0u) return 0.0;
    if(value==maximum) return 1.0;
    // For maximum=2^n-1, normalize value to a 24-bit significand t.
    // value/maximum has significand t+t/maximum: the correction can be
    // rounded with integer arithmetic instead of 23 serial division steps.
    // The 24-bit correction is always one; the 16-bit divisor is constant.
    uint leading=uint(findMSB(value));
    uint t=value<<(23u-leading);
    uint significand=t+(maximum==65535u ? (t+32767u)/65535u : 1u);
    uint exponent=leading+(maximum==65535u ? 111u : 103u);
    return uintBitsToFloat((exponent<<23)|(significand&0x7fffffu));
}
void main() {
    uvec2 p=gl_GlobalInvocationID.xy;
    if(p.x>=dimensions.width||p.y>=dimensions.height) return;
    uint i=p.y*dimensions.width+p.x;
    float value=clamp(depth.values[i],0.0,1.0);
    // Power-of-two multiplication is exact. Separate the fractional correction
    // so adding 0.5 cannot lose a bit at 24-bit integer magnitudes.
    float scaled=value*(dimensions.maximum+1.0);
    int integer=int(scaled)+int(floor(fract(scaled)-value+0.5));
    depth.values[i]=normalizedInteger(uint(integer),uint(dimensions.maximum));
}
)");
                    if (!*module)
                        throw std::runtime_error(module->error);
                    VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
                    VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                    setInfo.bindingCount = 1;
                    setInfo.pBindings = &binding;
                    check(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &depthQuantizeSetLayout), "create depth quantizer descriptors");
                    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 12};
                    VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                    layoutInfo.setLayoutCount = 1;
                    layoutInfo.pSetLayouts = &depthQuantizeSetLayout;
                    layoutInfo.pushConstantRangeCount = 1;
                    layoutInfo.pPushConstantRanges = &range;
                    check(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &depthQuantizeLayout), "create depth quantizer layout");
                    VkShaderModuleCreateInfo shaderInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                    shaderInfo.codeSize = module->words.size() * sizeof(std::uint32_t);
                    shaderInfo.pCode = module->words.data();
                    VkShaderModule shader{};
                    check(vkCreateShaderModule(device, &shaderInfo, nullptr, &shader), "create depth quantizer shader");
                    VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                    pipelineInfo.layout = depthQuantizeLayout;
                    pipelineInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                    pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                    pipelineInfo.stage.module = shader;
                    pipelineInfo.stage.pName = "main";
                    const auto created = vkCreateComputePipelines(device, pipelineCache, 1, &pipelineInfo, nullptr, &depthQuantizePipeline);
                    vkDestroyShaderModule(device, shader, nullptr);
                    check(created, "create depth quantizer pipeline");
                }
        };

        // Synchronous compute scratch storage: each dispatch finishes before the
        // next upload, descriptor update, command reset or pipeline eviction.
        class StreamOutResources {
                struct Buffer {
                        VkDevice device{};
                        VkBuffer buffer{};
                        VkDeviceMemory memory{};
                        void *mapped{};
                        VkDeviceSize size{};
                        ~Buffer()
                        {
                            if (mapped)
                                vkUnmapMemory(device, memory);
                            if (buffer)
                                vkDestroyBuffer(device, buffer, nullptr);
                            if (memory)
                                vkFreeMemory(device, memory, nullptr);
                        }
                };
                std::shared_ptr<Context> m_context;
                struct Slot {
                        std::shared_ptr<Context> context;
                        std::array<std::unique_ptr<Buffer>, 3> buffers;
                        VkDescriptorPool descriptors{};
                        VkDescriptorSet set{};
                        VkCommandPool pool{};
                        VkCommandBuffer command{};
                        std::shared_ptr<Context::BatchFence> fence;
                        ~Slot()
                        {
                            if (fence) {
                                try {
                                    context->wait(fence, false);
                                } catch (...) {
                                    context->drainNoThrow();
                                }
                            }
                            if (pool)
                                vkDestroyCommandPool(context->device, pool, nullptr);
                            if (descriptors)
                                vkDestroyDescriptorPool(context->device, descriptors, nullptr);
                        }
                        VkDeviceSize bytes() const
                        {
                            VkDeviceSize result{};
                            for (const auto &buffer: buffers)
                                if (buffer)
                                    result += buffer->size;
                            return result;
                        }
                };
                std::vector<std::shared_ptr<Slot>> m_slots;
                VkDescriptorSetLayout m_setLayout{};
                VkPipelineLayout m_layout{};
                std::map<std::uint64_t, VkPipeline> m_pipelines;
                void reserve(Slot &resources, unsigned slot, VkDeviceSize bytes, VkBufferUsageFlags usage)
                {
                    if (resources.buffers[slot] && resources.buffers[slot]->size >= bytes)
                        return;
                    auto value = std::make_unique<Buffer>();
                    value->device = m_context->device;
                    value->size = std::bit_ceil(std::max<VkDeviceSize>(16, bytes));
                    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                    info.size = value->size;
                    info.usage = usage;
                    check(vkCreateBuffer(value->device, &info, nullptr, &value->buffer), "create stream output buffer");
                    VkMemoryRequirements requirements{};
                    vkGetBufferMemoryRequirements(value->device, value->buffer, &requirements);
                    VkPhysicalDeviceMemoryProperties memory{};
                    vkGetPhysicalDeviceMemoryProperties(m_context->physical, &memory);
                    bool found = false;
                    // Output is read by the CPU after each dispatch. Reading write-combined
                    // upload memory is expensive on discrete GPUs; prefer cached host memory
                    // for that buffer, retaining the coherent fallback on other devices.
                    for (unsigned pass = 0; pass < 2 && !found; ++pass)
                        for (unsigned i = 0; i < memory.memoryTypeCount; ++i) {
                            const auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                               (slot == 2 && !pass ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0);
                            if (!(requirements.memoryTypeBits & (1u << i)) || (memory.memoryTypes[i].propertyFlags & flags) != flags)
                                continue;
                            VkMemoryAllocateInfo allocation{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                            allocation.allocationSize = requirements.size;
                            allocation.memoryTypeIndex = i;
                            check(vkAllocateMemory(value->device, &allocation, nullptr, &value->memory), "allocate stream output buffer");
                            found = true;
                            break;
                        }
                    if (!found)
                        throw std::runtime_error("No coherent stream output memory");
                    check(vkBindBufferMemory(value->device, value->buffer, value->memory, 0), "bind stream output buffer");
                    check(vkMapMemory(value->device, value->memory, 0, value->size, 0, &value->mapped), "map stream output buffer");
                    resources.buffers[slot] = std::move(value);
                }

            public:
                explicit StreamOutResources(std::shared_ptr<Context> context) : m_context(std::move(context)) {}
                ~StreamOutResources()
                {
                    const auto device = m_context->device;
                    m_context->drainNoThrow();
                    m_slots.clear();
                    for (const auto &[key, pipeline]: m_pipelines)
                        vkDestroyPipeline(device, pipeline, nullptr);
                    if (m_layout)
                        vkDestroyPipelineLayout(device, m_layout, nullptr);
                    if (m_setLayout)
                        vkDestroyDescriptorSetLayout(device, m_setLayout, nullptr);
                }
                void initialize()
                {
                    const auto device = m_context->device;
                    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
                    for (unsigned i = 0; i < 3; ++i)
                        bindings[i] = {i, i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                       VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
                    VkDescriptorSetLayoutCreateInfo sets{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                    sets.bindingCount = bindings.size();
                    sets.pBindings = bindings.data();
                    check(vkCreateDescriptorSetLayout(device, &sets, nullptr, &m_setLayout), "create stream output descriptors");
                    VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
                    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                    layout.setLayoutCount = 1;
                    layout.pSetLayouts = &m_setLayout;
                    layout.pushConstantRangeCount = 1;
                    layout.pPushConstantRanges = &push;
                    check(vkCreatePipelineLayout(device, &layout, nullptr, &m_layout), "create stream output layout");
                }
                std::shared_ptr<Slot> acquire(const std::array<VkDeviceSize, 3> &sizes)
                {
                    std::shared_ptr<Slot> slot;
                    for (const auto &entry: m_slots)
                        if (entry.use_count() == 1) {
                            slot = entry;
                            break;
                        }
                    if (!slot)
                        slot = std::make_shared<Slot>();
                    VkDeviceSize used{}, extra{};
                    for (const auto &entry: m_slots)
                        used += entry->bytes();
                    for (unsigned i = 0; i < sizes.size(); ++i) {
                        const auto old = slot->buffers[i] ? slot->buffers[i]->size : 0;
                        extra += std::max(old, sizes[i]) - old;
                    }
                    constexpr VkDeviceSize budget = VkDeviceSize{256} << 20;
                    for (auto it = m_slots.begin(); used + extra > budget && it != m_slots.end();) {
                        if (*it != slot && it->use_count() == 1) {
                            used -= (*it)->bytes();
                            it = m_slots.erase(it);
                        } else
                            ++it;
                    }
                    if (used + extra > budget || (m_slots.size() >= 64 && !slot->context))
                        return {};
                    if (slot->context) {
                        m_context->wait(slot->fence);
                        slot->fence.reset();
                        return slot;
                    }
                    slot->context = m_context;
                    const auto device = m_context->device;
                    const VkDescriptorPoolSize descriptorSizes[]{{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}};
                    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                    pool.maxSets = 1;
                    pool.poolSizeCount = 2;
                    pool.pPoolSizes = descriptorSizes;
                    check(vkCreateDescriptorPool(device, &pool, nullptr, &slot->descriptors), "create stream output descriptor pool");
                    VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    allocate.descriptorPool = slot->descriptors;
                    allocate.descriptorSetCount = 1;
                    allocate.pSetLayouts = &m_setLayout;
                    check(vkAllocateDescriptorSets(device, &allocate, &slot->set), "allocate stream output descriptors");
                    VkCommandPoolCreateInfo commands{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                    commands.queueFamilyIndex = m_context->family;
                    commands.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
                    check(vkCreateCommandPool(device, &commands, nullptr, &slot->pool), "create stream output command pool");
                    VkCommandBufferAllocateInfo command{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                    command.commandPool = slot->pool;
                    command.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                    command.commandBufferCount = 1;
                    check(vkAllocateCommandBuffers(device, &command, &slot->command), "allocate stream output commands");
                    m_slots.push_back(slot);
                    return slot;
                }
                VkPipeline createPipeline(const SpirvModule &module)
                {
                    const auto device = m_context->device;
                    struct Module {
                            VkDevice device;
                            VkShaderModule value{};
                            ~Module()
                            {
                                if (value)
                                    vkDestroyShaderModule(device, value, nullptr);
                            }
                    } shader{device};
                    LagLog::Span lag(LagLog::Work::Pipeline);
                    VkShaderModuleCreateInfo code{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                    code.codeSize = module.words.size() * 4;
                    code.pCode = module.words.data();
                    check(vkCreateShaderModule(device, &code, nullptr, &shader.value), "create stream output shader");
                    VkComputePipelineCreateInfo create{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                    create.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                    create.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                    create.stage.module = shader.value;
                    create.stage.pName = "main";
                    create.layout = m_layout;
                    VkPipeline value{};
                    check(vkCreateComputePipelines(device, m_context->pipelineCache, 1, &create, nullptr, &value), "create stream output pipeline");
                    lag.describe([&] { return "stream output pipeline " + (m_context->notes ? m_context->notes->name(module.id) : "?"); });
                    return value;
                }
                std::shared_ptr<StreamOutReadback> run(const StreamOutDraw &draw, const SpirvModule &module)
                {
                    const auto device = m_context->device;
                    auto pipeline = m_pipelines.find(module.id);
                    if (pipeline == m_pipelines.end()) {
                        const auto value = createPipeline(module);
                        if (m_context->notes && draw.shader.recipe) {
                            m_context->notes->module(module.id, {ShaderStage::Compute, draw.shader.recipe, {}});
                            m_context->notes->pipeline(module.id, 0, {});
                        }
                        if (m_pipelines.size() >= 128) {
                            for (const auto &slot: m_slots)
                                m_context->wait(slot->fence);
                            vkDestroyPipeline(device, m_pipelines.begin()->second, nullptr);
                            m_pipelines.erase(m_pipelines.begin());
                        }
                        pipeline = m_pipelines.emplace(module.id, value).first;
                    }
                    struct Dispatch {
                            unsigned count, first, inputs, span;
                            std::array<unsigned, 4> offsets;
                    };
                    Dispatch dispatch{draw.count, draw.first, draw.inputCount, draw.vertexSpan, {}};
                    VkDeviceSize outputBytes{};
                    for (unsigned i = 0; i < 4; ++i) {
                        dispatch.offsets[i] = unsigned(outputBytes / 4);
                        outputBytes += draw.buffers[i].size();
                    }
                    const std::array<VkDeviceSize, 3> sizes{Latte::kStageConstantFloats * sizeof(float), draw.attributes.size_bytes(), outputBytes};
                    std::array<VkDeviceSize, 3> capacities;
                    for (unsigned i = 0; i < sizes.size(); ++i)
                        capacities[i] = std::bit_ceil(std::max<VkDeviceSize>(16, sizes[i]));
                    const auto slot = acquire(capacities);
                    if (!slot)
                        return {};
                    reserve(*slot, 0, sizes[0], VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
                    reserve(*slot, 1, draw.attributes.size_bytes(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
                    reserve(*slot, 2, outputBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
                    std::memset(slot->buffers[0]->mapped, 0, Latte::kStageConstantFloats * sizeof(float));
                    if (!draw.registers.empty())
                        std::memcpy(slot->buffers[0]->mapped, draw.registers.data(), draw.registers.size_bytes());
                    if (!draw.uniforms.empty())
                        std::memcpy(static_cast<float *>(slot->buffers[0]->mapped) + std::size_t(256 + 16 + 16) * 4, draw.uniforms.data(),
                                    draw.uniforms.size_bytes());
                    if (!draw.attributes.empty())
                        std::memcpy(slot->buffers[1]->mapped, draw.attributes.data(), draw.attributes.size_bytes());
                    for (unsigned i = 0; i < 4; ++i)
                        if (!draw.buffers[i].empty())
                            std::memcpy(static_cast<std::uint8_t *>(slot->buffers[2]->mapped) + std::size_t(dispatch.offsets[i]) * 4,
                                        draw.buffers[i].data(), draw.buffers[i].size());
                    std::array<VkDescriptorBufferInfo, 3> buffers{};
                    std::array<VkWriteDescriptorSet, 3> writes{};
                    for (unsigned i = 0; i < 3; ++i) {
                        const VkDeviceSize bytes = i == 0   ? Latte::kStageConstantFloats * sizeof(float)
                                                   : i == 1 ? draw.attributes.size_bytes()
                                                            : outputBytes;
                        buffers[i] = {slot->buffers[i]->buffer, 0, std::max<VkDeviceSize>(16, bytes)};
                        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                        writes[i].dstSet = slot->set;
                        writes[i].dstBinding = i;
                        writes[i].descriptorCount = 1;
                        writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                        writes[i].pBufferInfo = &buffers[i];
                    }
                    vkUpdateDescriptorSets(device, writes.size(), writes.data(), 0, nullptr);
                    check(vkResetCommandBuffer(slot->command, 0), "reset stream output commands");
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    check(vkBeginCommandBuffer(slot->command, &begin), "begin stream output commands");
                    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    barrier.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
                    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    vkCmdPipelineBarrier(slot->command, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, nullptr,
                                         0, nullptr);
                    vkCmdBindPipeline(slot->command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline->second);
                    vkCmdBindDescriptorSets(slot->command, VK_PIPELINE_BIND_POINT_COMPUTE, m_layout, 0, 1, &slot->set, 0, nullptr);
                    vkCmdPushConstants(slot->command, m_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dispatch), &dispatch);
                    vkCmdDispatch(slot->command, (draw.count + 63) / 64, 1, 1);
                    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                    vkCmdPipelineBarrier(slot->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr,
                                         0, nullptr);
                    check(vkEndCommandBuffer(slot->command), "end stream output commands");
                    slot->fence = m_context->enqueue(slot->command);
                    std::array<std::size_t, 4> outputSizes{};
                    for (unsigned i = 0; i < 4; ++i)
                        outputSizes[i] = draw.buffers[i].size();
                    return std::make_shared<StreamOutReadback>([slot, outputSizes, offsets = dispatch.offsets, mask = draw.shader.streamBufferMask] {
                        slot->context->wait(slot->fence);
                        StreamOutResult result;
                        result.usedMask = mask;
                        for (unsigned i = 0; i < 4; ++i) {
                            const auto *bytes = static_cast<const std::uint8_t *>(slot->buffers[2]->mapped) + std::size_t(offsets[i]) * 4;
                            result.buffers[i].assign(bytes, bytes + outputSizes[i]);
                        }
                        return result;
                    });
                }
        };

        struct ColorImage {
                std::shared_ptr<Context> context;
                VkImage image{};
                VkDeviceMemory memory{};
                VkImageView attachmentView{}; // color attachment view shared by every bundle rendering into this image
                bool initialized{}; // rendered at least once: TRANSFER_SRC_OPTIMAL between draws, else UNDEFINED
                bool direct{}; // created by DirectRenderer and not adopted by a bundle since: rendered in place
                unsigned width{}, height{};
                std::uint64_t version{};
                // The version draws of feedbackEpoch sample while they render into this image.
                std::uint64_t feedbackEpoch{}, feedbackVersion{};
                VkFormat format{VK_FORMAT_R8G8B8A8_UNORM};
                DepthFormat depthFormat{DepthFormat::Float32};
                std::map<std::array<unsigned, 5>, VkImageView> samplingViews;
                VkImageView samplingView(VkComponentMapping components, bool array = false)
                {
                    const std::array<unsigned, 5> key{unsigned(components.r), unsigned(components.g), unsigned(components.b), unsigned(components.a),
                                                      array};
                    if (const auto found = samplingViews.find(key); found != samplingViews.end())
                        return found->second;
                    VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                    info.image = image;
                    info.viewType = array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
                    info.format = format;
                    info.components = components;
                    info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    VkImageView view{};
                    check(vkCreateImageView(context->device, &info, nullptr, &view), "create resident sampling view");
                    samplingViews.emplace(key, view);
                    return view;
                }
                ~ColorImage()
                {
                    if (attachmentView)
                        vkDestroyImageView(context->device, attachmentView, nullptr);
                    for (const auto &[key, view]: samplingViews)
                        vkDestroyImageView(context->device, view, nullptr);
                    if (image)
                        vkDestroyImage(context->device, image, nullptr);
                    if (memory)
                        vkFreeMemory(context->device, memory, nullptr);
                }
        };
        class DirectRenderer;
        struct NativeImage final : RasterImage {
                enum class Aspect : std::uint8_t { Color, Depth, Stencil };
                std::shared_ptr<ColorImage> storage;
                std::uint64_t version;
                unsigned pitch;
                std::shared_ptr<const std::vector<std::uint8_t>> padding;
                NativeImage(std::shared_ptr<ColorImage> image, unsigned rowPitch, std::shared_ptr<const std::vector<std::uint8_t>> rowPadding) :
                    storage(std::move(image)), version(storage->version), pitch(rowPitch), padding(std::move(rowPadding))
                {
                }
                // An aspect of a direct image, which `owner` reads. `padding` holds that aspect's rows.
                NativeImage(std::shared_ptr<DirectRenderer> owner, Aspect part, std::shared_ptr<ColorImage> image, unsigned rowPitch,
                            std::shared_ptr<const std::vector<std::uint8_t>> rowPadding) :
                    NativeImage(std::move(image), rowPitch, std::move(rowPadding))
                {
                    renderer = std::move(owner);
                    aspect = part;
                }
                std::shared_ptr<DirectRenderer> renderer;
                Aspect aspect{Aspect::Color};
                [[nodiscard]] std::vector<std::uint8_t> read() const override;
                [[nodiscard]] std::shared_ptr<StagedReadback> stage(bool encodeSrgb) const override;
                [[nodiscard]] bool canScanOut() const override
                {
                    return renderer && aspect == Aspect::Color && storage->format == VK_FORMAT_R8G8B8A8_UNORM;
                }
                [[nodiscard]] std::vector<std::uint8_t> scanOut(const std::array<std::uint8_t, 256> *rgbTable) const override;
        };

        // The layers of a RenderedLayers list as direct draws use them: resident images at a fixed
        // version, or null with the bytes of the layer's CPU version.
        struct LayerSet {
                const Context *context{};
                unsigned width{}, height{}, layers{}, pitch{};
                VkFormat format{};
                struct Entry {
                        std::shared_ptr<ColorImage> image;
                        std::uint64_t version{};
                        std::shared_ptr<const void> owner; // the image, or the readback holding `bytes`
                        std::span<const std::uint8_t> bytes;
                        std::size_t pitch{}; // of `bytes` rows
                };
                std::vector<Entry> entries;
                // Copies assembled from this set, one per view of it. Only used while recording.
                struct Assembled {
                        VkComponentMapping components{};
                        unsigned view{};
                        std::weak_ptr<void> image;
                        std::uint64_t content{};
                };
                mutable std::vector<Assembled> assembled;

                bool current(const Context *owner, unsigned w, unsigned h, unsigned count, unsigned rowPitch, VkFormat layerFormat) const
                {
                    if (context != owner || width != w || height != h || layers != count || pitch != rowPitch || format != layerFormat)
                        return false;
                    return std::ranges::none_of(entries, [](const Entry &entry) { return entry.image && entry.image->version != entry.version; });
                }
        };

        class DrawResources : public std::enable_shared_from_this<DrawResources> {
            public:
                struct Texture {
                        std::uint32_t binding;
                        std::vector<float> rgba;
                        std::span<const std::byte> snapshot;
                        std::size_t sourcePitch{};
                        VkFormat format{VK_FORMAT_R32G32B32A32_SFLOAT};
                        VkComponentMapping components{};
                        unsigned width{}, height{};
                        unsigned layers{1}; // depth slices for volume textures
                        bool array{}, volume{};
                        bool cube{};
                        bool planar{}; // an array view of one 2D surface (see TextureBinding::planarPath)
                        std::vector<std::span<const std::byte>> mips;
                        VkSamplerAddressMode addressU{}, addressV{}, addressW{VK_SAMPLER_ADDRESS_MODE_REPEAT};
                        VkBorderColor borderColor{VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK};
                        VkFilter filter = VK_FILTER_NEAREST;
                        VkFilter minFilter = VK_FILTER_NEAREST;
                        VkSamplerMipmapMode mipFilter{VK_SAMPLER_MIPMAP_MODE_NEAREST};
                        float minLod{}, maxLod{}, lodBias{};
                        std::shared_ptr<ColorImage> rendered;
                        // Levels x layers for direct draws.
                        std::shared_ptr<const LayerSet> layerSet;
                        // Version sampled, fixed when the draw is queued: later draws advance the
                        // image's own counter before this one is recorded.
                        std::uint64_t renderedVersion{};
                        std::uint64_t feedbackEpoch{};
                        void captureVersion() { renderedVersion = rendered ? rendered->version : 0; }
                        // Samples a copy of an image the draw renders into: the one an earlier draw of the
                        // same epoch made, found by its version, or a new one.
                        void captureFeedback()
                        {
                            if (!feedbackEpoch)
                                return;
                            if (rendered->feedbackEpoch != feedbackEpoch) {
                                rendered->feedbackEpoch = feedbackEpoch;
                                rendered->feedbackVersion = rendered->version;
                            }
                            renderedVersion = rendered->feedbackVersion;
                        }
                        unsigned renderedLevels{1};
                        unsigned levelCount() const { return std::max(unsigned(mips.size() + 1), renderedLevels); }
                        std::shared_ptr<const void> snapshotOwner;

                        TextureCacheKey cacheKey() const
                        {
                            TextureCacheKey key;
                            const std::array<std::uint64_t, 14> header{reinterpret_cast<std::uintptr_t>(snapshotOwner.get()),
                                                                       reinterpret_cast<std::uintptr_t>(snapshot.data()),
                                                                       width,
                                                                       height,
                                                                       layers,
                                                                       unsigned(format),
                                                                       sourcePitch,
                                                                       unsigned(components.r),
                                                                       unsigned(components.g),
                                                                       unsigned(components.b),
                                                                       unsigned(components.a),
                                                                       unsigned(array),
                                                                       unsigned(volume),
                                                                       unsigned(cube)};
                            std::copy(header.begin(), header.end(), key.storage.begin());
                            for (const auto mip: mips) {
                                key.storage[key.count++] = reinterpret_cast<std::uintptr_t>(mip.data());
                                key.storage[key.count++] = mip.size();
                            }
                            return key;
                        }

                        std::size_t rowBytes() const
                        {
                            if (const auto blockBytes = blockElementBytes(format))
                                return std::size_t((width + 3) / 4) * blockBytes;
                            const unsigned bytes = format == VK_FORMAT_R8_UNORM              ? 1
                                                   : format == VK_FORMAT_R8G8_UNORM          ? 2
                                                   : format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16
                                                   : format == VK_FORMAT_R32G32_SFLOAT       ? 8
                                                   : format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8
                                                   : format == VK_FORMAT_R16_SFLOAT          ? 2
                                                   : format == VK_FORMAT_R16_UNORM           ? 2
                                                   : format == VK_FORMAT_R16G16B16A16_UNORM  ? 8
                                                                                             : 4;
                            return std::size_t(width) * bytes;
                        }
                        unsigned rows() const { return blockElementBytes(format) ? (height + 3) / 4 : height; }
                        std::size_t bytes() const
                        {
                            auto size = rowBytes() * rows() * layers;
                            for (const auto mip: mips)
                                size += mip.size_bytes();
                            return size;
                        }
                        bool matches(const void *previous) const
                        {
                            const auto *source = snapshot.empty() ? reinterpret_cast<const std::byte *>(rgba.data()) : snapshot.data();
                            const auto pitch = snapshot.empty() ? rowBytes() : sourcePitch;
                            for (unsigned y = 0; y < rows() * layers; ++y)
                                if (std::memcmp(static_cast<const std::byte *>(previous) + y * rowBytes(), source + y * pitch, rowBytes()) != 0)
                                    return false;
                            auto offset = rowBytes() * rows() * layers;
                            for (const auto mip: mips) {
                                if (std::memcmp(static_cast<const std::byte *>(previous) + offset, mip.data(), mip.size_bytes()) != 0)
                                    return false;
                                offset += mip.size_bytes();
                            }
                            return true;
                        }
                        void copyTo(void *destination) const
                        {
                            if (snapshot.empty()) {
                                std::memcpy(destination, rgba.data(), rowBytes() * rows() * layers);
                            } else if (sourcePitch == rowBytes()) {
                                std::memcpy(destination, snapshot.data(), rowBytes() * rows() * layers);
                            } else {
                                for (unsigned y = 0; y < rows() * layers; ++y)
                                    std::memcpy(static_cast<std::byte *>(destination) + y * rowBytes(), snapshot.data() + y * sourcePitch,
                                                rowBytes());
                            }
                            auto offset = rowBytes() * rows() * layers;
                            for (const auto mip: mips) {
                                std::memcpy(static_cast<std::byte *>(destination) + offset, mip.data(), mip.size_bytes());
                                offset += mip.size_bytes();
                            }
                        }
                };
                explicit DrawResources(std::shared_ptr<Context> ctx) :
                    contextOwner(std::move(ctx)), context(*contextOwner), physical(context.physical), device(context.device), queue(context.queue),
                    pipelineCache(context.pipelineCache), family(context.family)
                {
                }
                DrawResources(const DrawResources &) = delete;
                DrawResources &operator=(const DrawResources &) = delete;
                ~DrawResources()
                {
                    try {
                        context.wait(batch, false); // Static teardown can follow profiler TLS destruction.
                    } catch (...) {
                        context.drainNoThrow();
                    }
                    batch.reset();
                    if (gpuQueries)
                        vkDestroyQueryPool(device, gpuQueries, nullptr);
                    if (pipeline && !cachedPipeline)
                        vkDestroyPipeline(device, pipeline, nullptr);
                    if (layout && !cachedPipeline)
                        vkDestroyPipelineLayout(device, layout, nullptr);
                    for (auto module: modules)
                        vkDestroyShaderModule(device, module, nullptr);
                    if (descriptorPool)
                        vkDestroyDescriptorPool(device, descriptorPool, nullptr);
                    if (!cachedPipeline)
                        for (const auto set: setLayouts)
                            vkDestroyDescriptorSetLayout(device, set, nullptr);
                    if (framebuffer && !colorImage)
                        vkDestroyFramebuffer(device, framebuffer, nullptr);
                    for (const auto &entry: framebuffers)
                        vkDestroyFramebuffer(device, entry.second, nullptr);
                    if (pass)
                        vkDestroyRenderPass(device, pass, nullptr);
                    if (depthView)
                        vkDestroyImageView(device, depthView, nullptr);
                    if (depthQuantizePool)
                        vkDestroyDescriptorPool(device, depthQuantizePool, nullptr);
                    for (auto sampler: samplers)
                        vkDestroySampler(device, sampler, nullptr);
                    for (std::size_t i = 0; i < textureViews.size(); ++i)
                        if (!cachedTextures[i])
                            vkDestroyImageView(device, textureViews[i], nullptr);
                    for (std::size_t i = 0; i < textureImages.size(); ++i)
                        if (!cachedTextures[i])
                            vkDestroyImage(device, textureImages[i], nullptr);
                    for (auto buffer: buffers)
                        vkDestroyBuffer(device, buffer, nullptr);
                    for (auto memory: memories)
                        vkFreeMemory(device, memory, nullptr);
                    if (pool)
                        vkDestroyCommandPool(device, pool, nullptr);
                    if (readbackPool)
                        vkDestroyCommandPool(device, readbackPool, nullptr);
                }

                // Only the first constantFloats/vertexConstantFloats values are defined and read by
                // the bundle's shaders; the rest of each uniform buffer is never accessed.
                void initialize(const SpirvModule &vertex, const SpirvModule &fragment,
                                const std::array<float, Latte::kStageConstantFloats> &constants,
                                const std::array<float, Latte::kStageConstantFloats> &vertexConstants, std::size_t constantFloats,
                                std::size_t vertexConstantFloats, const std::vector<Texture> &textures, const RasterDraw &draw,
                                const std::shared_ptr<ColorImage> &targetSource, const std::shared_ptr<ColorImage> &depthSource, bool overwriteTarget)
                {
                    fullOverwrite = overwriteTarget;
                    const auto *profile = std::getenv("WEMU_NATIVE_GPU_TIMING");
                    if (profile && profile[0] == '1' && context.timestampBits) {
                        VkQueryPoolCreateInfo query{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
                        query.queryType = VK_QUERY_TYPE_TIMESTAMP;
                        query.queryCount = 2;
                        check(vkCreateQueryPool(device, &query, nullptr, &gpuQueries), "create GPU timing queries");
                    }
                    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                    pi.queueFamilyIndex = family;
                    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
                    check(vkCreateCommandPool(device, &pi, nullptr, &pool), "create command pool");
                    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                    ai.commandPool = pool;
                    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                    ai.commandBufferCount = 1;
                    check(vkAllocateCommandBuffers(device, &ai, &command), "allocate commands");
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    check(vkBeginCommandBuffer(command, &begin), "begin commands");

                    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                    ci.imageType = VK_IMAGE_TYPE_2D;
                    ci.mipLevels = ci.arrayLayers = 1;
                    ci.samples = VK_SAMPLE_COUNT_1_BIT;
                    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
                    VkMemoryRequirements req{};
                    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
                    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    if (!depthOnly(draw)) {
                        ci.imageType = VK_IMAGE_TYPE_2D;
                        ci.format = colorVkFormat(draw.colorFormat);
                        ci.extent = {draw.width, draw.height, 1};
                        ci.mipLevels = ci.arrayLayers = 1;
                        ci.samples = VK_SAMPLE_COUNT_1_BIT;
                        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
                        ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                   VK_IMAGE_USAGE_SAMPLED_BIT;
                        colorImage = std::make_shared<ColorImage>();
                        colorImage->context = contextOwner;
                        colorImage->width = draw.width;
                        colorImage->height = draw.height;
                        colorImage->format = ci.format;
                        check(vkCreateImage(device, &ci, nullptr, &colorImage->image), "create image");
                        image = colorImage->image;

                        vkGetImageMemoryRequirements(device, image, &req);
                        colorImage->memory = allocate(req, 0, 0, false);
                        check(vkBindImageMemory(device, image, colorImage->memory, 0), "bind image");

                        vi.image = image;
                        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
                        vi.format = ci.format;
                        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        check(vkCreateImageView(device, &vi, nullptr, &view), "create view");
                        colorImage->attachmentView = view;
                    }
                    if (draw.depth.test) {
                        depthImage = std::make_shared<ColorImage>();
                        depthImage->context = contextOwner;
                        depthImage->width = draw.depth.width;
                        depthImage->height = draw.depth.height;
                        depthImage->format = depthVkFormat(draw.depth.format);
                        depthImage->depthFormat = draw.depth.format;
                        ci.format = depthImage->format;
                        ci.extent = {draw.depth.width, draw.depth.height, 1};
                        ci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                        check(vkCreateImage(device, &ci, nullptr, &depthImage->image), "create depth image");
                        vkGetImageMemoryRequirements(device, depthImage->image, &req);
                        depthImage->memory = allocate(req, 0, 0, false);
                        check(vkBindImageMemory(device, depthImage->image, depthImage->memory, 0), "bind depth image");
                        vi.image = depthImage->image;
                        vi.format = ci.format;
                        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                        check(vkCreateImageView(device, &vi, nullptr, &depthView), "create depth view");
                        const auto bytes = std::size_t(draw.depth.pitch) * draw.depth.height * sizeof(float);
                        depthUpload = buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, depthUploadMemory);
                        depthReadback = buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, depthReadbackMemory, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
                        if (!depthSource)
                            uploadDepth(draw.depth);
                        if (draw.depth.format != DepthFormat::Float32 && draw.depth.write)
                            initializeDepthQuantization(draw.depth);
                    }
                    VkAttachmentDescription attachment{};
                    attachment.format = colorVkFormat(draw.colorFormat);
                    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
                    attachment.loadOp = fullOverwrite ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD;
                    attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                    attachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    VkAttachmentReference color{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
                    auto depthAttachment = attachment;
                    depthAttachment.format = draw.depth.test ? depthImage->format : VK_FORMAT_UNDEFINED;
                    depthAttachment.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    VkAttachmentDescription attachments[]{attachment, depthAttachment};
                    VkAttachmentReference depthReference{depthOnly(draw) ? 0u : 1u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
                    VkSubpassDescription subpass{};
                    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                    subpass.colorAttachmentCount = depthOnly(draw) ? 0 : 1;
                    subpass.pColorAttachments = &color;
                    subpass.pDepthStencilAttachment = draw.depth.test ? &depthReference : nullptr;
                    VkSubpassDependency dependency{};
                    dependency.srcSubpass = 0;
                    dependency.dstSubpass = VK_SUBPASS_EXTERNAL;
                    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                    dependency.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
                    dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                    dependency.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    VkRenderPassCreateInfo ri{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
                    ri.attachmentCount = depthOnly(draw) ? 1 : draw.depth.test ? 2 : 1;
                    ri.pAttachments = attachments + unsigned(depthOnly(draw));
                    ri.subpassCount = 1;
                    ri.pSubpasses = &subpass;
                    ri.dependencyCount = 1;
                    ri.pDependencies = &dependency;
                    check(vkCreateRenderPass(device, &ri, nullptr, &pass), "create render pass");
                    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
                    fi.renderPass = pass;
                    const VkImageView views[]{view, depthView};
                    fi.attachmentCount = ri.attachmentCount;
                    fi.pAttachments = views + unsigned(depthOnly(draw));
                    fi.width = attachmentExtent(draw).width;
                    fi.height = attachmentExtent(draw).height;
                    fi.layers = 1;
                    check(vkCreateFramebuffer(device, &fi, nullptr, &framebuffer), "create framebuffer");
                    framebufferExtent = {fi.width, fi.height};
                    if (colorImage)
                        framebuffers.emplace_back(colorImage, framebuffer);

                    uniform = buffer(sizeof(constants), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, uniformMemory);
                    void *mapped = nullptr;
                    check(vkMapMemory(device, uniformMemory, 0, sizeof(constants), 0, &mapped), "map constants");
                    copyStageConstants(mapped, constants, constantFloats, draw.shader.constantRegisters);
                    vkUnmapMemory(device, uniformMemory);
                    if (draw.vertexStage.shader) {
                        vertexUniform = buffer(sizeof(vertexConstants), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, vertexUniformMemory);
                        uploadConstants(vertexUniformMemory, vertexConstants, vertexConstantFloats, draw.vertexStage.shader->constantRegisters);
                    }
                    if (!depthOnly(draw))
                        readback = buffer(draw.target.size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT, readbackMemory, VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
                    // Clipping changes the submitted count as a model rotates. Reuse
                    // a capacity bucket instead of allocating every attachment again
                    // for each small count change. Only live vertices are uploaded/drawn.
                    vertexBuffer =
                            buffer(std::bit_ceil(draw.vertices.size()) * sizeof(RasterDraw::Vertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, vertexMemory);
                    upload(vertexMemory, draw.vertices.data(), draw.vertices.size_bytes());
                    if (!draw.indices.empty()) {
                        indexBuffer =
                                buffer(std::bit_ceil(draw.indices.size()) * sizeof(std::uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indexMemory);
                        upload(indexMemory, draw.indices.data(), draw.indices.size_bytes());
                    }
                    if (!depthOnly(draw)) {
                        targetBuffer = buffer(draw.target.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, targetMemory);
                        if (!fullOverwrite && !targetSource)
                            upload(targetMemory, draw.target.data(), draw.target.size());
                    }
                    // Dimensions/scissors are dynamic, and attachment load ops
                    // do not affect render-pass compatibility. Share one pipeline
                    // across these draw variants instead of compiling each size.
                    Context::PipelineKey key{vertex.id, fragment.id, {}, draw.channelMask};
                    key.blend = blendKey(draw.blend);
                    key.depth = depthKey(draw.depth);
                    key.depthBias = draw.depthBias.enabled;
                    key.topology = unsigned(draw.topology);
                    key.colorFormat = unsigned(draw.colorFormat);
                    key.cull = unsigned(draw.cullFront) | (unsigned(draw.cullBack) << 1) | (unsigned(draw.frontFaceClockwise) << 2);
                    std::vector<unsigned> textureBindings;
                    for (const auto &texture: textures) {
                        key.bindings.push_back(texture.binding);
                        textureBindings.push_back(texture.binding);
                    }
                    const auto &cached = context.pipelineFor(key, vertex, fragment, draw, textureBindings, pass);
                    setLayouts = cached.setLayouts;
                    layout = cached.layout;
                    pipeline = cached.pipeline;
                    cachedPipeline = true;
                    VkDescriptorPoolSize sizes[]{{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2},
                                                 {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, static_cast<std::uint32_t>(textures.size())}};
                    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                    dpi.maxSets = 2;
                    dpi.poolSizeCount = textures.empty() ? 1 : 2;
                    dpi.pPoolSizes = sizes;
                    check(vkCreateDescriptorPool(device, &dpi, nullptr, &descriptorPool), "create descriptors");
                    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    dai.descriptorPool = descriptorPool;
                    dai.descriptorSetCount = unsigned(setLayouts.size());
                    dai.pSetLayouts = setLayouts.data();
                    check(vkAllocateDescriptorSets(device, &dai, descriptors.data()), "allocate descriptor");
                    VkDescriptorBufferInfo bi{uniform, 0, sizeof(constants)};
                    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    write.dstSet = descriptors[0];
                    write.descriptorCount = 1;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                    write.pBufferInfo = &bi;
                    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
                    if (draw.vertexStage.shader) {
                        VkDescriptorBufferInfo info{vertexUniform, 0, sizeof(vertexConstants)};
                        write.dstSet = descriptors[1];
                        write.dstBinding = kVertexBindings;
                        write.pBufferInfo = &info;
                        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
                    }
                    for (const auto &texture: textures)
                        uploadTexture(texture);
                }

                bool ownsImage(const std::shared_ptr<ColorImage> &candidate) const { return colorImage == candidate || depthImage == candidate; }
                const std::shared_ptr<ColorImage> &color() const { return colorImage; }

                // Render the next draw directly into `target`, the current version of its color
                // surface, instead of copying it into this bundle's own image. The images are
                // exchanged with `owner` (the bundle that produced `target`, if still cached), so
                // every image keeps exactly one owner. The caller guarantees the draw supersedes
                // the readback ticket of `target`'s current version (the replayer replaces it
                // with this draw's result), so nothing reads that version afterwards.
                void adopt(const std::shared_ptr<ColorImage> &target, DrawResources *owner)
                {
                    auto previous = std::exchange(colorImage, target);
                    target->direct = false; // this bundle may overwrite it when reused
                    image = target->image;
                    retainedTarget = true;
                    if (owner) {
                        owner->colorImage = std::move(previous);
                        owner->image = owner->colorImage->image;
                    }
                }

                VkFramebuffer framebufferFor(const std::shared_ptr<ColorImage> &target)
                {
                    // Called after this bundle's previous submission completed, so framebuffers of
                    // released images are no longer in use.
                    std::erase_if(framebuffers, [&](const auto &entry) {
                        if (!entry.first.expired())
                            return false;
                        vkDestroyFramebuffer(device, entry.second, nullptr);
                        return true;
                    });
                    for (const auto &[owner, cached]: framebuffers)
                        if (owner.lock() == target)
                            return cached;
                    if (!target->attachmentView) {
                        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                        vi.image = target->image;
                        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
                        vi.format = target->format;
                        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        check(vkCreateImageView(device, &vi, nullptr, &target->attachmentView), "create adopted view");
                    }
                    const VkImageView views[]{target->attachmentView, depthView};
                    VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
                    fi.renderPass = pass;
                    fi.attachmentCount = depthView ? 2 : 1;
                    fi.pAttachments = views;
                    fi.width = framebufferExtent.width;
                    fi.height = framebufferExtent.height;
                    fi.layers = 1;
                    VkFramebuffer created{};
                    check(vkCreateFramebuffer(device, &fi, nullptr, &created), "create adopted framebuffer");
                    framebuffers.emplace_back(target, created);
                    return created;
                }
                // True when refreshing this bundle cannot block on the GPU (non-blocking fence query).
                bool idle() const
                {
                    if (!batch || batch->completed)
                        return true;
                    if (!batch->submitted)
                        return false;
                    if (vkGetFenceStatus(device, batch->fence) != VK_SUCCESS)
                        return false;
                    batch->completed = true;
                    return true;
                }
                bool needsReadbackPreservation() const
                {
                    return (!readbackValid && !pendingReadback.expired()) || (!depthReadbackValid && !pendingDepthReadback.expired());
                }


                RasterResult execute(const RasterDraw &draw, bool deferReadback, const std::shared_ptr<ColorImage> &targetSource,
                                     bool allowLazyReadback, const std::shared_ptr<const NativeImage> &targetSnapshot,
                                     const std::shared_ptr<ColorImage> &depthSource)
                {
                    const bool hasColor = !depthOnly(draw);
                    const bool lazyReadback = allowLazyReadback && deferReadback;
                    // Padding is not represented by VkImage. Preserve it independently
                    // of active pixels, and share it unchanged through target chains.
                    std::shared_ptr<const std::vector<std::uint8_t>> padding;
                    if (targetSnapshot) {
                        padding = targetSnapshot->padding;
                    } else if (draw.pitch > draw.width) {
                        const auto rowBytes = std::size_t(draw.pitch - draw.width) * colorElementBytes(draw.colorFormat);
                        auto snapshot = std::make_shared<std::vector<std::uint8_t>>(rowBytes * draw.height);
                        for (unsigned y = 0; y < draw.height; ++y)
                            std::memcpy(snapshot->data() + y * rowBytes,
                                        draw.target.data() + (std::size_t(y) * draw.pitch + draw.width) * colorElementBytes(draw.colorFormat),
                                        rowBytes);
                        padding = std::move(snapshot);
                    }
                    const auto region = !hasColor ? VkRect2D{} : targetSource ? VkRect2D{{0, 0}, {draw.width, draw.height}} : readbackRegion(draw);
                    const bool partial = region.extent.width != draw.width || region.extent.height != draw.height;
                    if (hasColor && partial && !lazyReadback) {
                        // Keep a complete CPU snapshot for result assembly and exact target
                        // retention checks. Only the bounded draw region can change on GPU.
                        upload(readbackMemory, draw.target.data(), draw.target.size());
                        VkMemoryBarrier hostWrites{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                        hostWrites.srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
                        hostWrites.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &hostWrites, 0, nullptr, 0,
                                             nullptr);
                    }
                    if (hasColor) {
                        VkImageMemoryBarrier targetBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                        targetBarrier.srcQueueFamilyIndex = targetBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        targetBarrier.image = image;
                        targetBarrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        // Layout state belongs to the image: bundles can exchange images (adopt()).
                        const bool initialized = colorImage->initialized;
                        targetBarrier.oldLayout = initialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
                        if (fullOverwrite) {
                            targetBarrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                            targetBarrier.srcAccessMask = initialized ? VK_ACCESS_TRANSFER_READ_BIT : 0;
                            targetBarrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                            vkCmdPipelineBarrier(command, initialized ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &targetBarrier);
                            ++context.fullOverwriteDraws;
                        } else {
                            if (!retainedTarget) {
                                targetBarrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                                targetBarrier.srcAccessMask = initialized ? VK_ACCESS_TRANSFER_READ_BIT : 0;
                                targetBarrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                                vkCmdPipelineBarrier(command, initialized ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &targetBarrier);
                                if (targetSource) {
                                    VkImageCopy copy{};
                                    copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                                    copy.extent = {draw.width, draw.height, 1};
                                    vkCmdCopyImage(command, targetSource->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image,
                                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                                    sampledImages.push_back(targetSource);
                                    ++context.targetCopyTransfers;
                                } else {
                                    VkBufferImageCopy targetCopy{};
                                    targetCopy.bufferRowLength = draw.pitch;
                                    targetCopy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                                    targetCopy.imageExtent = {draw.width, draw.height, 1};
                                    vkCmdCopyBufferToImage(command, targetBuffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &targetCopy);
                                    ++context.targetUploadTransfers;
                                }
                                targetBarrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                            }
                            targetBarrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                            targetBarrier.srcAccessMask = retainedTarget ? VK_ACCESS_MEMORY_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
                            targetBarrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                            vkCmdPipelineBarrier(command, retainedTarget ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr, 1, &targetBarrier);
                        }
                    }
                    if (draw.depth.test)
                        prepareDepth(draw.depth, depthSource);
                    if (gpuQueries) {
                        vkCmdResetQueryPool(command, gpuQueries, 0, 2);
                        vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, gpuQueries, 0);
                        gpuTimingPending = true;
                        gpuTimingWidth = draw.width;
                        gpuTimingHeight = draw.height;
                        gpuTimingVertices = draw.vertices.size();
                        gpuTimingVertexShader = bool(draw.vertexStage.shader);
                        gpuTimingFragmentBytes = draw.shader.source.size();
                    }
                    VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
                    rp.renderPass = pass;
                    rp.framebuffer = colorImage ? framebufferFor(colorImage) : framebuffer;
                    rp.renderArea.extent = attachmentExtent(draw);
                    transitionDirectTextures(true);
                    vkCmdBeginRenderPass(command, &rp, VK_SUBPASS_CONTENTS_INLINE);
                    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                    const VkViewport viewport{0, 0, float(rasterWidth(draw)), float(rasterHeight(draw)), 0, 1};
                    const auto scissor = clippedScissor(draw);
                    vkCmdSetViewport(command, 0, 1, &viewport);
                    vkCmdSetScissor(command, 0, 1, &scissor);
                    vkCmdSetDepthBias(command, draw.depthBias.enabled && draw.depth.format == DepthFormat::Float32 ? draw.depthBias.constant : 0.f,
                                      draw.depthBias.enabled && draw.depth.format == DepthFormat::Float32 ? draw.depthBias.clamp : 0.f,
                                      draw.depthBias.enabled && draw.depth.format == DepthFormat::Float32 ? draw.depthBias.slope : 0.f);
                    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, unsigned(descriptors.size()), descriptors.data(), 0,
                                            nullptr);
                    const float scale[]{2.0f / float(rasterWidth(draw)), 2.0f / float(rasterHeight(draw)), draw.depth.test ? 1.f : 0.f};
                    struct VertexPush {
                            float scale[3], unused;
                            float window[4], depth[2], alphaReference;
                            std::int32_t alphaFunction;
                            std::int32_t inputs[16];
                            float bias[4];
                    } push{};
                    std::copy(std::begin(scale), std::end(scale), push.scale);
                    push.window[0] = draw.vertexStage.viewport[0];
                    push.window[1] = draw.vertexStage.viewport[1];
                    push.window[2] = draw.vertexStage.viewport[2] * .5f;
                    push.window[3] = draw.vertexStage.viewport[3] * .5f;
                    push.depth[0] = draw.vertexStage.viewport[4];
                    push.depth[1] = draw.vertexStage.viewport[5];
                    push.alphaReference = draw.alphaTest.reference;
                    push.alphaFunction = std::int32_t(draw.alphaTest.function);
                    std::fill(std::begin(push.inputs), std::end(push.inputs), -1);
                    std::copy_n(draw.vertexStage.inputParams.begin(), draw.vertexStage.inputCount, push.inputs);
                    if (draw.depthBias.enabled && draw.depth.format != DepthFormat::Float32) {
                        push.bias[0] = draw.depthBias.constant / (draw.depth.format == DepthFormat::UNorm16 ? 65535.f : 16777215.f);
                        push.bias[1] = draw.depthBias.slope;
                        push.bias[2] = draw.depthBias.clamp;
                    }
                    static_assert(sizeof(push) == 128);
                    vkCmdPushConstants(command, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
                    const VkDeviceSize offset = 0;
                    vkCmdBindVertexBuffers(command, 0, 1, &vertexBuffer, &offset);
                    if (draw.indices.empty()) {
                        vkCmdDraw(command, draw.vertices.size(), 1, 0, 0);
                    } else {
                        vkCmdBindIndexBuffer(command, indexBuffer, 0, VK_INDEX_TYPE_UINT32);
                        vkCmdDrawIndexed(command, draw.indices.size(), 1, 0, 0, 0);
                    }
                    vkCmdEndRenderPass(command);
                    transitionDirectTextures(false);
                    if (gpuQueries)
                        vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gpuQueries, 1);
                    if (draw.depth.test && draw.depth.write && draw.depth.format != DepthFormat::Float32)
                        quantizeDepthImage(draw.depth);
                    if (draw.depth.test && draw.depth.write && !lazyReadback)
                        copyDepth(draw.depth.width, draw.depth.height, draw.depth.pitch);
                    VkBufferImageCopy copy{};
                    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    copy.imageOffset = {region.offset.x, region.offset.y, 0};
                    copy.imageExtent = {region.extent.width, region.extent.height, 1};
                    copy.bufferOffset = (VkDeviceSize(region.offset.y) * draw.pitch + region.offset.x) * colorElementBytes(draw.colorFormat);
                    copy.bufferRowLength = draw.pitch;
                    if (!lazyReadback && region.extent.width && region.extent.height) {
                        vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
                        ++context.readbackTransfers;
                    }
                    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                    if (!lazyReadback)
                        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0,
                                             nullptr);
                    check(vkEndCommandBuffer(command), "end commands");
                    batch = context.enqueue(command);
                    for (const auto &texture: cachedTextures)
                        if (texture && texture->producer.lock().get() == this)
                            texture->ready = true;
                    submitted = true;
                    if (colorImage)
                        colorImage->initialized = true;
                    readbackValid = hasColor && !lazyReadback;
                    depthReadbackValid = !lazyReadback;
                    if (colorImage)
                        ++colorImage->version;
                    if (depthImage)
                        ++depthImage->version;
                    RasterResult result;
                    if (draw.depth.test && draw.depth.write) {
                        const auto padding = depthPadding(draw.depth);
                        result.depthReadback = std::make_shared<RasterReadback>(
                                draw.depth.target.size_bytes(),
                                [self = shared_from_this(), width = draw.depth.width, height = draw.depth.height, pitch = draw.depth.pitch, padding] {
                                    return self->readDepth(width, height, pitch, padding);
                                },
                                std::make_shared<NativeImage>(depthImage, draw.depth.pitch, padding));
                        pendingDepthReadback = result.depthReadback;
                    }
                    if (!hasColor) {
                        // The guest color binding is unused. Preserve its exact version
                        // without allocating, uploading or copying a color attachment.
                        result.readback = draw.renderedTarget;
                        if (!result.readback)
                            result.rgba.assign(draw.target.begin(), draw.target.end());
                        if (!deferReadback) {
                            result.resolve();
                            result.resolveDepth();
                        }
                        return result;
                    }
                    if (!deferReadback) {
                        pendingReadback.reset();
                        result.rgba = readPixels(colorImage, draw.width, draw.height, draw.pitch, padding);
                        result.resolveDepth();
                        return result;
                    }
                    auto ticket = std::make_shared<RasterReadback>(
                            draw.target.size(),
                            [self = shared_from_this(), target = colorImage, padding, width = draw.width, height = draw.height, pitch = draw.pitch] {
                                return self->readPixels(target, width, height, pitch, padding);
                            },
                            std::make_shared<NativeImage>(colorImage, draw.pitch, padding));
                    pendingReadback = ticket;
                    result.readback = std::move(ticket);
                    return result;
                }

                void finishPending()
                {
                    if (auto pending = pendingReadback.lock())
                        pending->resolve();
                    if (auto pending = pendingDepthReadback.lock())
                        pending->resolve();
                    wait();
                }

                void uploadDepth(const RasterDraw::Depth &depth)
                {
                    void *mapped = nullptr;
                    check(vkMapMemory(device, depthUploadMemory, 0, depth.target.size_bytes(), 0, &mapped), "map depth upload");
                    std::memcpy(mapped, depth.target.data(), depth.target.size_bytes());
                    vkUnmapMemory(device, depthUploadMemory);
                }

                void initializeDepthQuantization(const RasterDraw::Depth &depth)
                {
                    context.initializeDepthQuantizer();
                    const auto bytes = std::size_t(depth.width) * depth.height * sizeof(float);
                    depthQuantizeBuffer =
                            buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                   depthQuantizeMemory, 0, true);
                    VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
                    VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                    poolInfo.maxSets = poolInfo.poolSizeCount = 1;
                    poolInfo.pPoolSizes = &size;
                    check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &depthQuantizePool), "create depth quantizer pool");
                    VkDescriptorSetAllocateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                    setInfo.descriptorPool = depthQuantizePool;
                    setInfo.descriptorSetCount = 1;
                    setInfo.pSetLayouts = &context.depthQuantizeSetLayout;
                    check(vkAllocateDescriptorSets(device, &setInfo, &depthQuantizeSet), "allocate depth quantizer descriptor");
                    VkDescriptorBufferInfo info{depthQuantizeBuffer, 0, bytes};
                    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    write.dstSet = depthQuantizeSet;
                    write.descriptorCount = 1;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    write.pBufferInfo = &info;
                    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
                }

                void quantizeDepthImage(const RasterDraw::Depth &depth)
                {
                    VkBufferImageCopy copy{};
                    copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                    copy.imageExtent = {depth.width, depth.height, 1};
                    vkCmdCopyImageToBuffer(command, depthImage->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depthQuantizeBuffer, 1, &copy);
                    VkMemoryBarrier memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    memory.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    memory.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
                    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &memory, 0, nullptr, 0,
                                         nullptr);
                    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, context.depthQuantizePipeline);
                    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, context.depthQuantizeLayout, 0, 1, &depthQuantizeSet, 0,
                                            nullptr);
                    struct Dimensions {
                            unsigned width, height;
                            float maximum;
                    } dimensions{depth.width, depth.height, depth.format == DepthFormat::UNorm16 ? 65535.f : 16777215.f};
                    vkCmdPushConstants(command, context.depthQuantizeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dimensions), &dimensions);
                    vkCmdDispatch(command, (depth.width + 7) / 8, (depth.height + 7) / 8, 1);
                    memory.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                    memory.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &memory, 0, nullptr, 0,
                                         nullptr);
                    VkImageMemoryBarrier image{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                    image.srcQueueFamilyIndex = image.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    image.image = depthImage->image;
                    image.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
                    image.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    image.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    image.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    image.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                         &image);
                    vkCmdCopyBufferToImage(command, depthQuantizeBuffer, depthImage->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                    image.oldLayout = image.newLayout;
                    image.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    image.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    image.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                         &image);
                }

                void prepareDepth(const RasterDraw::Depth &depth, const std::shared_ptr<ColorImage> &source)
                {
                    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    barrier.image = depthImage->image;
                    barrier.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
                    barrier.oldLayout = submitted ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
                    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    barrier.srcAccessMask = submitted ? VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT : 0;
                    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    vkCmdPipelineBarrier(command, submitted ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                    if (source) {
                        VkImageCopy copy{};
                        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                        copy.extent = {depth.width, depth.height, 1};
                        vkCmdCopyImage(command, source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, depthImage->image,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                        sampledImages.push_back(source);
                    } else {
                        VkBufferImageCopy copy{};
                        copy.bufferRowLength = depth.pitch;
                        copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                        copy.imageExtent = {depth.width, depth.height, 1};
                        vkCmdCopyBufferToImage(command, depthUpload, depthImage->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                    }
                    barrier.oldLayout = barrier.newLayout;
                    barrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    barrier.dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT, 0, 0, nullptr, 0,
                                         nullptr, 1, &barrier);
                }

                void copyDepth(unsigned width, unsigned height, unsigned pitch, VkCommandBuffer destination = VK_NULL_HANDLE)
                {
                    VkBufferImageCopy copy{};
                    copy.bufferRowLength = pitch;
                    copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                    copy.imageExtent = {width, height, 1};
                    vkCmdCopyImageToBuffer(destination ? destination : command, depthImage->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           depthReadback, 1, &copy);
                    ++context.readbackTransfers;
                }

                std::shared_ptr<const std::vector<std::uint8_t>> depthPadding(const RasterDraw::Depth &depth)
                {
                    if (depth.rendered) {
                        const auto native = std::dynamic_pointer_cast<const NativeImage>(depth.rendered->image());
                        if (native && native->storage->format == depthImage->format)
                            return native->padding;
                    }
                    if (depth.pitch == depth.width)
                        return {};
                    const auto rowBytes = std::size_t(depth.pitch - depth.width) * sizeof(float);
                    auto padding = std::make_shared<std::vector<std::uint8_t>>(rowBytes * depth.height);
                    for (unsigned y = 0; y < depth.height; ++y)
                        std::memcpy(padding->data() + y * rowBytes, depth.target.data() + std::size_t(y) * depth.pitch + depth.width, rowBytes);
                    return padding;
                }

                VkCommandBuffer beginReadback()
                {
                    if (!readbackPool) {
                        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                        poolInfo.queueFamilyIndex = family;
                        check(vkCreateCommandPool(device, &poolInfo, nullptr, &readbackPool), "create readback pool");
                        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                        allocate.commandPool = readbackPool;
                        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                        allocate.commandBufferCount = 1;
                        check(vkAllocateCommandBuffers(device, &allocate, &readbackCommand), "allocate readback command");
                    } else {
                        // Every copy waits before returning, so this pool is idle.
                        check(vkResetCommandPool(device, readbackPool, 0), "reset readback pool");
                    }
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    check(vkBeginCommandBuffer(readbackCommand, &begin), "begin readback command");
                    return readbackCommand;
                }
                void completeReadback(VkCommandBuffer copyCommand)
                {
                    const auto producer = batch;
                    check(vkEndCommandBuffer(copyCommand), "end readback command");
                    batch = context.enqueue(copyCommand);
                    wait();
                    // This queue's copy fence covers earlier submissions too. Mark
                    // the producer token complete without another host fence wait.
                    if (producer)
                        producer->completed = true;
                }

                std::vector<std::uint8_t> readDepth(unsigned width, unsigned height, unsigned pitch,
                                                    const std::shared_ptr<const std::vector<std::uint8_t>> &padding)
                {
                    Profile::Scope reading(Profile::Stage::Readback);
                    if (!depthReadbackValid) {
                        const auto copyCommand = beginReadback();
                        copyDepth(width, height, pitch, copyCommand);
                        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                        vkCmdPipelineBarrier(copyCommand, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0,
                                             nullptr);
                        completeReadback(copyCommand);
                        depthReadbackValid = true;
                    } else {
                        wait();
                    }
                    const auto elementBytes = sizeof(float);
                    std::vector<std::uint8_t> result(std::size_t(pitch) * height * sizeof(float));
                    void *mapped = nullptr;
                    check(vkMapMemory(device, depthReadbackMemory, 0, std::size_t(pitch) * height * elementBytes, 0, &mapped), "map depth readback");
                    const auto *source = static_cast<const std::uint8_t *>(mapped);
                    for (unsigned y = 0; y < height; ++y)
                        if (std::endian::native == std::endian::little)
                            std::memcpy(result.data() + std::size_t(y) * pitch * sizeof(float), source + std::size_t(y) * pitch * sizeof(float),
                                        std::size_t(width) * sizeof(float));
                        else
                            for (unsigned x = 0; x < width; ++x) {
                                const auto index = std::size_t(y) * pitch + x;
                                std::uint32_t word{};
                                for (unsigned b = 0; b < elementBytes; ++b)
                                    word |= std::uint32_t(source[index * elementBytes + b]) << (b * 8);
                                const auto value = unpackDepth(word, DepthFormat::Float32);
                                std::memcpy(result.data() + index * sizeof(float), &value, sizeof(value));
                            }
                    vkUnmapMemory(device, depthReadbackMemory);
                    if (padding) {
                        const auto rowBytes = std::size_t(pitch - width) * sizeof(float);
                        for (unsigned y = 0; y < height; ++y)
                            std::memcpy(result.data() + (std::size_t(y) * pitch + width) * sizeof(float), padding->data() + y * rowBytes, rowBytes);
                    }
                    return result;
                }

                std::vector<std::uint8_t> readPixels(const std::shared_ptr<ColorImage> &target, unsigned width, unsigned height, unsigned pitch,
                                                     const std::shared_ptr<const std::vector<std::uint8_t>> &padding)
                {
                    Profile::Scope reading(Profile::Stage::Readback);
                    if (!readbackValid) {
                        // The image is still this ticket's version: reuse resolves live
                        // tickets before overwriting it. Discarded tickets need no transfer.
                        const auto copyCommand = beginReadback();
                        VkBufferImageCopy copy{};
                        copy.bufferRowLength = pitch;
                        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        copy.imageExtent = {width, height, 1};
                        vkCmdCopyImageToBuffer(copyCommand, target->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
                        ++context.readbackTransfers;
                        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                        vkCmdPipelineBarrier(copyCommand, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0,
                                             nullptr);
                        completeReadback(copyCommand);
                        readbackValid = true;
                    } else {
                        wait();
                    }
                    std::vector<std::uint8_t> result(std::size_t(pitch) * height * imageElementBytes(target->format));
                    void *mapped = nullptr;
                    check(vkMapMemory(device, readbackMemory, 0, result.size(), 0, &mapped), "map readback");
                    for (unsigned y = 0; y < height; ++y)
                        std::memcpy(result.data() + std::size_t(y) * pitch * imageElementBytes(target->format),
                                    static_cast<const std::uint8_t *>(mapped) + std::size_t(y) * pitch * imageElementBytes(target->format),
                                    std::size_t(width) * imageElementBytes(target->format));
                    vkUnmapMemory(device, readbackMemory);
                    if (padding) {
                        const auto rowBytes = std::size_t(pitch - width) * imageElementBytes(target->format);
                        for (unsigned y = 0; y < height; ++y)
                            std::memcpy(result.data() + (std::size_t(y) * pitch + width) * imageElementBytes(target->format),
                                        padding->data() + y * rowBytes, rowBytes);
                    }
                    return result;
                }

                bool refresh(const std::array<float, Latte::kStageConstantFloats> &constants,
                             const std::array<float, Latte::kStageConstantFloats> &vertexConstants, std::size_t constantFloats,
                             std::size_t vertexConstantFloats, const std::vector<Texture> &textures, const RasterDraw &draw, bool retainTextures,
                             const std::shared_ptr<ColorImage> &targetSource, const std::shared_ptr<ColorImage> &depthSource)
                {
                    finishPending();
                    directImages.clear();
                    check(vkResetCommandPool(device, pool, 0), "reset commands");
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    check(vkBeginCommandBuffer(command, &begin), "begin commands");
                    uploadConstants(uniformMemory, constants, constantFloats, draw.shader.constantRegisters);
                    if (draw.vertexStage.shader)
                        uploadConstants(vertexUniformMemory, vertexConstants, vertexConstantFloats, draw.vertexStage.shader->constantRegisters);
                    upload(vertexMemory, draw.vertices.data(), draw.vertices.size_bytes());
                    if (!draw.indices.empty())
                        upload(indexMemory, draw.indices.data(), draw.indices.size_bytes());
                    retainedTarget = !depthOnly(draw) && !fullOverwrite && (targetSource ? targetSource == colorImage : targetMatchesReadback(draw));
                    if (!depthOnly(draw) && !fullOverwrite && !targetSource && !retainedTarget)
                        upload(targetMemory, draw.target.data(), draw.target.size());
                    if (draw.depth.test && !depthSource)
                        uploadDepth(draw.depth);
                    for (std::size_t i = 0; i < textures.size(); ++i) {
                        const auto &texture = textures[i];
                        if (cachedTextures[i]) {
                            bindCachedTexture(i, texture);
                            continue;
                        }
                        if (bindDirectTexture(i, texture)) {
                            textureStagingValid[i] = false;
                            continue;
                        }
                        bindTextureDescriptor(texture.binding, samplers[i], textureViews[i]);
                        if (texture.rendered) {
                            recordTextureUpload(textureImages[i], textureStagingBuffers[i], texture.width, texture.height,
                                                !textureImageInitialized[i], texture.rendered, texture.layers);
                            textureImageInitialized[i] = true;
                            textureStagingValid[i] = false;
                            continue;
                        }
                        if (retainTextures && textureStagingValid[i]) {
                            void *mapped = nullptr;
                            check(vkMapMemory(device, textureStagingMemories[i], 0, texture.bytes(), 0, &mapped), "map texture comparison");
                            const bool unchanged = texture.matches(mapped);
                            vkUnmapMemory(device, textureStagingMemories[i]);
                            if (unchanged) {
                                ++retainedTextures;
                                retainedTextureBytes += texture.bytes();
                                continue;
                            }
                        }
                        uploadTextureData(textureStagingMemories[i], texture);
                        textureStagingValid[i] = true;
                        recordTextureUpload(textureImages[i], textureStagingBuffers[i], texture.width, texture.height, !textureImageInitialized[i],
                                            {}, texture.layers, texture.volume, unsigned(texture.mips.size() + 1), texture.format);
                        textureImageInitialized[i] = true;
                    }
                    return retainedTarget;
                }

            private:
                void wait()
                {
                    context.wait(batch);
                    batch.reset();
                    if (gpuTimingPending) {
                        std::array<std::uint64_t, 2> stamps{};
                        check(vkGetQueryPoolResults(device, gpuQueries, 0, 2, sizeof(stamps), stamps.data(), sizeof(std::uint64_t),
                                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
                              "read GPU timestamps");
                        const auto mask = context.timestampBits == 64 ? ~std::uint64_t{} : (std::uint64_t{1} << context.timestampBits) - 1;
                        const auto us = double((stamps[1] - stamps[0]) & mask) * context.timestampPeriod / 1000.0;
                        Utils::Log::error("[NATIVE_GPU_TIME] target={}x{} vertices={} vertex_shader={} fragment_bytes={} gpu_us={}", gpuTimingWidth,
                                          gpuTimingHeight, gpuTimingVertices, gpuTimingVertexShader, gpuTimingFragmentBytes, us);
                        gpuTimingPending = false;
                    }
                    sampledImages.clear();
                    directImages.clear();
                }
                bool targetMatchesReadback(const RasterDraw &draw)
                {
                    if (!submitted || !readbackValid)
                        return false;
                    void *mapped = nullptr;
                    check(vkMapMemory(device, readbackMemory, 0, draw.target.size(), 0, &mapped), "map target comparison");
                    bool equal = true;
                    for (unsigned y = 0; y < draw.height; ++y) {
                        const auto offset = std::size_t(y) * draw.pitch * colorElementBytes(draw.colorFormat);
                        if (std::memcmp(draw.target.data() + offset, static_cast<const std::uint8_t *>(mapped) + offset,
                                        std::size_t(draw.width) * colorElementBytes(draw.colorFormat)) != 0) {
                            equal = false;
                            break;
                        }
                    }
                    vkUnmapMemory(device, readbackMemory);
                    return equal;
                }
                void uploadTextureData(VkDeviceMemory memory, const Texture &texture)
                {
                    void *mapped = nullptr;
                    check(vkMapMemory(device, memory, 0, texture.bytes(), 0, &mapped), "map texture staging");
                    texture.copyTo(mapped);
                    vkUnmapMemory(device, memory);
                }
                void uploadConstants(VkDeviceMemory memory, const std::array<float, Latte::kStageConstantFloats> &values, std::size_t definedFloats,
                                     unsigned registers)
                {
                    void *mapped = nullptr;
                    check(vkMapMemory(device, memory, 0, definedFloats * sizeof(float), 0, &mapped), "map constants upload");
                    copyStageConstants(mapped, values, definedFloats, registers);
                    vkUnmapMemory(device, memory);
                }
                void upload(VkDeviceMemory memory, const void *data, std::size_t size)
                {
                    void *mapped = nullptr;
                    check(vkMapMemory(device, memory, 0, size, 0, &mapped), "map upload");
                    std::memcpy(mapped, data, size);
                    vkUnmapMemory(device, memory);
                }
                VkSampler makeSampler(const Texture &texture)
                {
                    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
                    si.magFilter = texture.filter;
                    si.minFilter = texture.minFilter;
                    si.mipmapMode = texture.mipFilter;
                    si.minLod = texture.minLod;
                    si.maxLod = texture.maxLod;
                    si.mipLodBias = texture.lodBias;
                    si.addressModeU = texture.addressU;
                    si.addressModeV = texture.addressV;
                    si.addressModeW = texture.addressW;
                    si.borderColor = texture.borderColor;
                    VkSampler sampler{};
                    check(vkCreateSampler(device, &si, nullptr, &sampler), "create sampler");
                    samplers.push_back(sampler);
                    return sampler;
                }

                std::shared_ptr<CachedTexture> cachedTexture(const Texture &texture, const std::shared_ptr<CachedTexture> &previous)
                {
                    auto key = texture.cacheKey();
                    if (previous && std::ranges::equal(previous->key, key.words()) && previous->ready) {
                        ++context.textureHits;
                        return previous;
                    }
                    if (auto found = context.textures.find(key.words()); found != context.textures.end()) {
                        if (found->second.value->ready || found->second.value->producer.lock().get() == this) {
                            found->second.used = ++context.textureClock;
                            ++context.textureHits;
                            return found->second.value;
                        }
                        context.textureBytes -= found->second.bytes;
                        context.textures.erase(found);
                    }
                    if (const auto retained = context.retainedTextures.find(key.words()); retained != context.retainedTextures.end())
                        if (auto value = retained->second.lock(); value && (value->ready || value->producer.lock().get() == this)) {
                            ++context.textureHits;
                            return value;
                        }
                    const auto bytes = texture.bytes() * 2;
                    context.evictTextures(bytes);
                    auto result = std::make_shared<CachedTexture>();
                    result->device = device;
                    result->owner = texture.snapshotOwner;
                    auto ownedKey = key.owned();
                    result->key = ownedKey;
                    result->producer = shared_from_this();
                    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                    ci.imageType = texture.volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
                    ci.flags = texture.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
                    ci.format = texture.format;
                    ci.extent = {texture.width, texture.height, texture.volume ? texture.layers : 1};
                    ci.mipLevels = unsigned(texture.mips.size() + 1);
                    ci.arrayLayers = texture.volume ? 1 : texture.layers;
                    ci.samples = VK_SAMPLE_COUNT_1_BIT;
                    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
                    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                    check(vkCreateImage(device, &ci, nullptr, &result->image), "create shared texture");
                    VkMemoryRequirements req{};
                    vkGetImageMemoryRequirements(device, result->image, &req);
                    // Immutable sampled images never need host mapping or CPU
                    // readback. Prefer VRAM instead of the first compatible heap,
                    // which can be system memory on a discrete GPU.
                    result->imageMemory = allocate(req, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, false);
                    check(vkBindImageMemory(device, result->image, result->imageMemory, 0), "bind shared texture");
                    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                    vi.image = result->image;
                    vi.viewType = texture.cube     ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                                  : texture.volume ? VK_IMAGE_VIEW_TYPE_3D
                                  : texture.array  ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                   : VK_IMAGE_VIEW_TYPE_2D;
                    vi.format = ci.format;
                    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, ci.mipLevels, 0, ci.arrayLayers};
                    vi.components = texture.components;
                    check(vkCreateImageView(device, &vi, nullptr, &result->view), "create shared texture view");
                    result->staging = buffer(texture.bytes(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, result->stagingMemory,
                                             VK_MEMORY_PROPERTY_HOST_CACHED_BIT, false, false);
                    uploadTextureData(result->stagingMemory, texture);
                    recordTextureUpload(result->image, result->staging, texture.width, texture.height, true, {}, texture.layers, texture.volume,
                                        ci.mipLevels, texture.format);
                    result->bytes = bytes;
                    result->usage = context.textureMemory;
                    result->usage->bytes.fetch_add(bytes, std::memory_order_relaxed);
                    context.admitTexture(std::move(ownedKey), result);
                    return result;
                }

                void bindCachedTexture(std::size_t index, const Texture &texture)
                {
                    auto shared = cachedTexture(texture, cachedTextures[index]);
                    textureImages[index] = shared->image;
                    textureViews[index] = shared->view;
                    textureStagingBuffers[index] = shared->staging;
                    textureStagingMemories[index] = shared->stagingMemory;
                    cachedTextures[index] = std::move(shared);
                    bindTextureDescriptor(texture.binding, samplers[index], textureViews[index]);
                }

                void uploadTexture(const Texture &texture)
                {
                    cachedTextures.push_back({});
                    if (texture.snapshotOwner && !texture.snapshot.empty() && !texture.rendered) {
                        textureImages.push_back({});
                        textureViews.push_back({});
                        textureStagingBuffers.push_back({});
                        textureStagingMemories.push_back({});
                        textureStagingValid.push_back(false);
                        textureImageInitialized.push_back(true);
                        makeSampler(texture);
                        bindCachedTexture(textureImages.size() - 1, texture);
                        return;
                    }
                    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                    ci.imageType = texture.volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
                    ci.flags = texture.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
                    ci.format = texture.format;
                    ci.extent = {texture.width, texture.height, texture.volume ? texture.layers : 1};
                    ci.mipLevels = unsigned(texture.mips.size() + 1);
                    ci.arrayLayers = texture.volume ? 1 : texture.layers;
                    ci.samples = VK_SAMPLE_COUNT_1_BIT;
                    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
                    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                    VkImage textureImage{};
                    check(vkCreateImage(device, &ci, nullptr, &textureImage), "create texture");
                    textureImages.push_back(textureImage);
                    VkMemoryRequirements req{};
                    vkGetImageMemoryRequirements(device, textureImage, &req);
                    check(vkBindImageMemory(device, textureImage, allocate(req, 0), 0), "bind texture");
                    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                    vi.image = textureImage;
                    vi.viewType = texture.cube     ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                                  : texture.volume ? VK_IMAGE_VIEW_TYPE_3D
                                  : texture.array  ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                   : VK_IMAGE_VIEW_TYPE_2D;
                    vi.format = ci.format;
                    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, ci.mipLevels, 0, ci.arrayLayers};
                    vi.components = texture.components;
                    VkImageView textureView{};
                    check(vkCreateImageView(device, &vi, nullptr, &textureView), "create texture view");
                    textureViews.push_back(textureView);
                    const auto sampler = makeSampler(texture);
                    VkDeviceMemory stagingMemory{};
                    const auto staging = buffer(texture.bytes(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, stagingMemory,
                                                VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
                    textureStagingBuffers.push_back(staging);
                    textureStagingMemories.push_back(stagingMemory);
                    textureStagingValid.push_back(false);
                    textureImageInitialized.push_back(false);
                    const auto index = textureImages.size() - 1;
                    if (bindDirectTexture(index, texture))
                        return;
                    if (!texture.rendered) {
                        uploadTextureData(stagingMemory, texture);
                        textureStagingValid[index] = true;
                    }
                    recordTextureUpload(textureImage, staging, texture.width, texture.height, true, texture.rendered, texture.layers, texture.volume,
                                        ci.mipLevels, texture.format);
                    textureImageInitialized[index] = true;
                    bindTextureDescriptor(texture.binding, sampler, textureView);
                }
                void bindTextureDescriptor(unsigned binding, VkSampler sampler, VkImageView textureView)
                {
                    VkDescriptorImageInfo info{sampler, textureView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    write.dstSet = descriptors[stageSet(binding)];
                    write.dstBinding = binding;
                    write.descriptorCount = 1;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &info;
                    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
                }
                bool bindDirectTexture(std::size_t index, const Texture &texture)
                {
                    static const bool enabled = [] {
                        const auto *value = std::getenv("WEMU_NATIVE_DIRECT_TEXTURES");
                        return !value || value[0] != '0';
                    }();
                    const auto &source = texture.rendered;
                    // Self-feedback must snapshot before the attachment is modified.
                    // Depth keeps the established D32-to-R32 conversion path.
                    if (!enabled || !source || (texture.array && !texture.planar) || texture.cube || !texture.mips.empty() || source == colorImage ||
                        source == depthImage || source->format != texture.format)
                        return false;
                    bindTextureDescriptor(texture.binding, samplers[index], source->samplingView(texture.components, texture.array));
                    if (std::find(directImages.begin(), directImages.end(), source) == directImages.end()) {
                        directImages.push_back(source);
                        sampledImages.push_back(source);
                    }
                    ++context.directTextureBindings;
                    context.directTextureBytes += texture.bytes();
                    return true;
                }
                void transitionDirectTextures(bool sampling)
                {
                    // Copy target/depth inputs first, then sample each source once
                    // regardless of how many stage bindings alias it. Restore the
                    // canonical transfer-source layout for future consumers.
                    for (const auto &source: directImages) {
                        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        barrier.image = source->image;
                        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        barrier.oldLayout = sampling ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        barrier.newLayout = sampling ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                        barrier.srcAccessMask = sampling ? VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_SHADER_READ_BIT;
                        barrier.dstAccessMask = sampling ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT;
                        vkCmdPipelineBarrier(command,
                                             sampling ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT
                                                      : VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                             sampling ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                                                      : VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             0, 0, nullptr, 0, nullptr, 1, &barrier);
                    }
                }
                void recordTextureUpload(VkImage textureImage, VkBuffer staging, unsigned width, unsigned height, bool initial,
                                         const std::shared_ptr<ColorImage> &source = {}, unsigned layers = 1, bool volume = false,
                                         unsigned levels = 1, VkFormat format = VK_FORMAT_R32G32B32A32_SFLOAT)
                {
                    const unsigned depth = volume ? layers : 1;
                    if (volume)
                        layers = 1;
                    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    barrier.image = textureImage;
                    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers};
                    barrier.oldLayout = initial ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                    barrier.srcAccessMask = initial ? 0 : VK_ACCESS_SHADER_READ_BIT;
                    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    vkCmdPipelineBarrier(command,
                                         initial ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                                                 : (VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT),
                                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                    if (source)
                        ++context.residentTextureCopies;
                    if (source && nativeDepthFormat(source->format)) {
                        auto found = depthTextureTransfers.find(staging);
                        if (found == depthTextureTransfers.end()) {
                            VkDeviceMemory memory{};
                            const auto scratch = buffer(VkDeviceSize(width) * height * sizeof(float),
                                                        VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, memory, 0, true);
                            found = depthTextureTransfers.emplace(staging, scratch).first;
                        }
                        const auto scratch = found->second;
                        VkBufferMemoryBarrier reuse{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
                        reuse.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                        reuse.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        reuse.srcQueueFamilyIndex = reuse.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        reuse.buffer = scratch;
                        reuse.size = VK_WHOLE_SIZE;
                        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &reuse, 0,
                                             nullptr);
                        VkBufferImageCopy copy{};
                        copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                        copy.imageExtent = {width, height, 1};
                        vkCmdCopyImageToBuffer(command, source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scratch, 1, &copy);
                        VkBufferMemoryBarrier dependency{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
                        dependency.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        dependency.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                        dependency.srcQueueFamilyIndex = dependency.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        dependency.buffer = scratch;
                        dependency.size = VK_WHOLE_SIZE;
                        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &dependency,
                                             0, nullptr);
                        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                        vkCmdCopyBufferToImage(command, scratch, textureImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                        sampledImages.push_back(source);
                    } else if (source) {
                        VkImageCopy copy{};
                        copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        copy.extent = {width, height, 1};
                        vkCmdCopyImage(command, source->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, textureImage,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                        sampledImages.push_back(source);
                    } else {
                        std::vector<VkBufferImageCopy> copies;
                        VkDeviceSize offset = 0;
                        for (unsigned level = 0; level < levels; ++level) {
                            VkBufferImageCopy copy{};
                            copy.bufferOffset = offset;
                            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, layers};
                            copy.imageExtent = {std::max(1u, width >> level), std::max(1u, height >> level), depth};
                            copies.push_back(copy);
                            // Block-compressed tails still occupy a complete 4x4 block.
                            const auto blockBytes = blockElementBytes(format);
                            offset += blockBytes ? VkDeviceSize((copy.imageExtent.width + 3) / 4) * ((copy.imageExtent.height + 3) / 4) * blockBytes
                                                 : VkDeviceSize(copy.imageExtent.width) * copy.imageExtent.height * depth * layers * imageElementBytes(format);
                        }
                        vkCmdCopyBufferToImage(command, staging, textureImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, unsigned(copies.size()),
                                               copies.data());
                    }
                    barrier.oldLayout = barrier.newLayout;
                    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                         &barrier);
                }

                static void check(VkResult result, const char *operation)
                {
                    if (result != VK_SUCCESS)
                        throw std::runtime_error(std::string(operation) + ": Vulkan result " + std::to_string(result));
                }
                VkDeviceMemory allocate(const VkMemoryRequirements &req, VkMemoryPropertyFlags flags, VkMemoryPropertyFlags preferred = 0,
                                        bool track = true)
                {
                    // Explicit device-only buffers prefer the local heap. On a discrete GPU, images in
                    // the first compatible (system memory) type are rendered and sampled across PCIe:
                    // MK8's character select spent ~75 ms per frame in fence waits. Integrated GPUs keep
                    // the established placement, where local images regressed total frame delivery.
                    // WEMU_NATIVE_DEVICE_LOCAL_IMAGES=0/1 overrides the choice.
                    if (!(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && !preferred) {
                        static const int localImages = [] {
                            const auto *value = std::getenv("WEMU_NATIVE_DEVICE_LOCAL_IMAGES");
                            return value ? int(value[0] == '1') : -1;
                        }();
                        if (localImages == 1 || (localImages < 0 && context.discrete))
                            preferred = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
                    }
                    VkPhysicalDeviceMemoryProperties props{};
                    vkGetPhysicalDeviceMemoryProperties(physical, &props);
                    for (unsigned pass = 0; pass < 2; ++pass) {
                        const auto required = flags | (pass ? 0 : preferred);
                        for (unsigned i = 0; i < props.memoryTypeCount; ++i) {
                            if (!(req.memoryTypeBits & (1u << i)) || (props.memoryTypes[i].propertyFlags & required) != required)
                                continue;
                            VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                            ai.allocationSize = req.size;
                            ai.memoryTypeIndex = i;
                            VkDeviceMemory memory{};
                            check(vkAllocateMemory(device, &ai, nullptr, &memory), "allocate memory");
                            if (track)
                                memories.push_back(memory);
                            return memory;
                        }
                    }
                    throw std::runtime_error("No suitable Vulkan memory type");
                }
                VkBuffer buffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkDeviceMemory &memory, VkMemoryPropertyFlags preferred = 0,
                                bool deviceOnly = false, bool track = true)
                {
                    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                    bi.size = bytes;
                    bi.usage = usage;
                    VkBuffer result{};
                    check(vkCreateBuffer(device, &bi, nullptr, &result), "create buffer");
                    if (track)
                        buffers.push_back(result);
                    VkMemoryRequirements req{};
                    vkGetBufferMemoryRequirements(device, result, &req);
                    try {
                        memory = allocate(req, deviceOnly ? 0 : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                          deviceOnly ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : preferred, track);
                        check(vkBindBufferMemory(device, result, memory, 0), "bind buffer");
                    } catch (...) {
                        if (!track)
                            vkDestroyBuffer(device, result, nullptr);
                        throw;
                    }
                    return result;
                }

                std::shared_ptr<Context> contextOwner;
                std::shared_ptr<ColorImage> colorImage;
                std::shared_ptr<ColorImage> depthImage;
                std::vector<std::shared_ptr<ColorImage>> sampledImages, directImages;
                std::map<VkBuffer, VkBuffer> depthTextureTransfers;
                Context &context;
                std::weak_ptr<RasterReadback> pendingReadback;
                std::weak_ptr<RasterReadback> pendingDepthReadback;
                std::shared_ptr<Context::BatchFence> batch;
                bool readbackValid{};
                bool depthReadbackValid{};
                VkQueryPool gpuQueries{};
                bool gpuTimingPending{}, gpuTimingVertexShader{};
                unsigned gpuTimingWidth{}, gpuTimingHeight{};
                std::size_t gpuTimingVertices{}, gpuTimingFragmentBytes{};
                bool cachedPipeline{};
                VkPhysicalDevice physical{};
                VkDevice device{};
                VkQueue queue{};
                VkCommandPool pool{}, readbackPool{};
                VkCommandBuffer command{}, readbackCommand{};
                VkImage image{};
                VkImageView view{};
                VkImageView depthView{};
                VkRenderPass pass{};
                VkFramebuffer framebuffer{};
                // Framebuffers for every color image this bundle has rendered into (see adopt()).
                std::vector<std::pair<std::weak_ptr<ColorImage>, VkFramebuffer>> framebuffers;
                VkExtent2D framebufferExtent{};
                std::array<VkDescriptorSetLayout, 2> setLayouts{}; // see stageSet()
                VkDescriptorPool descriptorPool{};
                std::array<VkDescriptorSet, 2> descriptors{};
                VkPipelineLayout layout{};
                VkPipeline pipeline{};
                VkBuffer uniform{}, readback{}, vertexBuffer{}, targetBuffer{}, indexBuffer{};
                VkDeviceMemory indexMemory{};
                VkDeviceMemory uniformMemory{}, vertexUniformMemory{}, vertexMemory{}, targetMemory{};
                VkBuffer vertexUniform{};
                VkBuffer depthUpload{}, depthReadback{};
                VkDeviceMemory depthUploadMemory{}, depthReadbackMemory{};
                VkBuffer depthQuantizeBuffer{};
                VkDeviceMemory depthQuantizeMemory{};
                VkDescriptorPool depthQuantizePool{};
                VkDescriptorSet depthQuantizeSet{};
                VkPipelineCache pipelineCache{};
                std::uint32_t family{};
                VkDeviceMemory readbackMemory{};
                std::vector<VkBuffer> buffers;
                std::vector<VkDeviceMemory> memories;
                std::vector<VkShaderModule> modules;
                std::vector<VkImage> textureImages;
                std::vector<VkBuffer> textureStagingBuffers;
                std::vector<VkDeviceMemory> textureStagingMemories;
                std::vector<bool> textureStagingValid, textureImageInitialized;
                std::vector<VkImageView> textureViews;
                std::vector<std::shared_ptr<CachedTexture>> cachedTextures;
                std::vector<VkSampler> samplers;
                bool submitted{};
                bool retainedTarget{}, fullOverwrite{};

            public:
                std::uint64_t retainedTextures{};
                std::uint64_t retainedTextureBytes{};
        };


        // Runs tasks one at a time, in submission order, on its own thread. The replay thread pushes
        // direct draw recordings and drains the queue before anything else touches their state.
        // After a failure the remaining tasks are dropped and the error is rethrown to the producer.
        class RecordQueue {
            public:
                RecordQueue() : m_thread([this] { run(); }) {}
                RecordQueue(const RecordQueue &) = delete;
                RecordQueue &operator=(const RecordQueue &) = delete;
                ~RecordQueue() { stop(); }
                void push(std::function<void()> task)
                {
                    throwIfLost();
                    std::unique_lock lock(m_mutex);
                    if (m_error)
                        std::rethrow_exception(std::exchange(m_error, {}));
                    // Tickets can outlive the backend: after stop(), tasks run on the caller.
                    if (m_stopped) {
                        lock.unlock();
                        task();
                        return;
                    }
                    m_tasks.push_back(std::move(task));
                    // A running worker takes this task with its next batch: waking costs a syscall.
                    const bool wake = m_sleeping;
                    lock.unlock();
                    if (wake)
                        m_work.notify_one();
                }
                // For statistics readers: a pending failure stays for the next push or drain.
                void pushNoThrow(std::function<void()> task) noexcept
                {
                    try {
                        std::unique_lock lock(m_mutex);
                        if (m_stopped) {
                            lock.unlock();
                            task();
                            return;
                        }
                        m_tasks.push_back(std::move(task));
                        const bool wake = m_sleeping;
                        lock.unlock();
                        if (wake)
                            m_work.notify_one();
                    } catch (...) {
                        // Out of memory: the task is lost, so the next push or drain reports it.
                        markLost();
                    }
                }
                // A task that could not be queued; the producer learns of it at its next push or drain.
                void markLost() noexcept { m_lost.store(true, std::memory_order_relaxed); }
                // Waits for every pushed task. A task cannot drain the queue it runs on.
                void drain()
                {
                    if (std::this_thread::get_id() == m_thread.get_id())
                        return;
                    std::unique_lock lock(m_mutex);
                    if (!m_tasks.empty() || m_busy) {
                        Profile::Scope waiting(Profile::Stage::GpuWait);
                        m_idle.wait(lock, [&] { return m_tasks.empty() && !m_busy; });
                    }
                    if (m_error)
                        std::rethrow_exception(std::exchange(m_error, {}));
                    throwIfLost();
                }
                // Readers of statistics only need the tasks to have run; errors stay for the producer.
                void settle() noexcept
                {
                    if (std::this_thread::get_id() == m_thread.get_id())
                        return;
                    std::unique_lock lock(m_mutex);
                    m_idle.wait(lock, [&] { return m_tasks.empty() && !m_busy; });
                }
                void stop() noexcept
                {
                    if (!m_thread.joinable())
                        return;
                    {
                        std::lock_guard lock(m_mutex);
                        m_stopping = true;
                    }
                    m_work.notify_one();
                    m_thread.join();
                    std::lock_guard lock(m_mutex);
                    m_stopped = true;
                }

            private:
                void throwIfLost()
                {
                    if (m_lost.exchange(false, std::memory_order_relaxed))
                        throw std::runtime_error("a direct draw recording was dropped: out of memory");
                }
                void run()
                {
#ifdef __linux__
                    pthread_setname_np(pthread_self(), "wemu-record");
#endif
                    std::unique_lock lock(m_mutex);
                    std::deque<std::function<void()>> batch;
                    while (true) {
                        m_sleeping = true;
                        m_work.wait(lock, [&] { return m_stopping || !m_tasks.empty(); });
                        m_sleeping = false;
                        if (m_tasks.empty())
                            return;
                        batch.swap(m_tasks);
                        m_busy = true;
                        bool failed = bool(m_error);
                        lock.unlock();
                        std::exception_ptr error;
                        for (auto &task: batch) {
                            try {
                                if (!failed)
                                    task();
                            } catch (...) {
                                error = std::current_exception();
                                failed = true;
                            }
                        }
                        batch.clear();
                        lock.lock();
                        if (error && !m_error)
                            m_error = error;
                        m_busy = false;
                        if (m_tasks.empty())
                            m_idle.notify_all();
                    }
                }
                std::mutex m_mutex;
                std::condition_variable m_work, m_idle;
                std::deque<std::function<void()>> m_tasks;
                std::exception_ptr m_error;
                std::atomic<bool> m_lost{};
                bool m_busy{}, m_sleeping{}, m_stopping{}, m_stopped{};
                std::thread m_thread;
        };

        // Fragment and vertex stage constants of one draw, in the fixed UBO layout (see renderImpl).
        struct StageConstants {
                std::array<float, Latte::kStageConstantFloats> fragment, vertex;
        };

        // One direct draw with everything its recording reads after renderImpl returns. Borrowed
        // spans of the RasterDraw point into owners kept here, or into copies made for this draw;
        // draw.shader is not read once queued (its constant register count is kept instead).
        struct QueuedDraw {
                // Reused by DirectRenderer::acquire: draw is emplaced per use, buffers keep their storage.
                std::optional<RasterDraw> draw;
                std::shared_ptr<const SpirvModule> vertex, fragment;
                std::unique_ptr<StageConstants> constants;
                std::size_t constantFloats{}, vertexConstantFloats{};
                unsigned constantRegisters{};
                std::uint64_t shaderHash{};
                std::vector<DrawResources::Texture> textures;
                std::shared_ptr<ColorImage> targetSource;
                std::shared_ptr<const NativeImage> targetSnapshot;
                std::shared_ptr<ColorImage> depthSource;
                bool overwriteTarget{}, supersedes{};
                std::optional<std::array<float, 4>> targetClear;
                // Attachments chosen when the draw was queued, with whether each held content then.
                std::shared_ptr<ColorImage> color, depth;
                bool colorInPlace{}, depthInPlace{}, colorInitialized{}, depthInitialized{};
                // Module of draw.split.shader, when this pass may be fused with the others.
                std::shared_ptr<const SpirvModule> fusedFragment;
                std::vector<Context::FusedTarget> fused; // earlier passes this draw renders too
                bool held{}; // waits for its draw's last pass, with no depth image of its own yet
                std::vector<std::shared_ptr<const void>> owners;
                std::vector<std::vector<std::byte>> copies;
                void reset()
                {
                    draw.reset();
                    vertex.reset();
                    fragment.reset();
                    textures.clear();
                    targetSource.reset();
                    targetSnapshot.reset();
                    depthSource.reset();
                    targetClear.reset();
                    color.reset();
                    depth.reset();
                    fusedFragment.reset();
                    fused.clear();
                    held = false;
                    owners.clear();
                    copies.clear();
                }
                template<class T>
                std::span<const T> own(std::span<const T> data)
                {
                    if (data.empty())
                        return data;
                    auto &bytes = copies.emplace_back(data.size_bytes());
                    std::memcpy(bytes.data(), data.data(), data.size_bytes());
                    return {reinterpret_cast<const T *>(bytes.data()), data.size()};
                }
        };

        // Records draws whose attachments can stay resident into shared command buffers, instead of
        // a cached bundle per draw shape (each owning target-sized images and buffers). Images this
        // path creates (ColorImage::direct) are rendered in place: the replayer supersedes the
        // previous version's ticket. Other resident images are copied once into a direct image.
        // Constants, vertices, indices and private texels are suballocated from the open segment's
        // upload buffer and descriptor sets from its pools. A segment is submitted every few dozen
        // draws, and always before bundle work or readbacks, so queue order follows replay order.
        class DirectRenderer : public std::enable_shared_from_this<DirectRenderer> {
                friend NativeImage; // reads the images this renderer made
            public:
                struct Inputs {
                        const RasterDraw &draw;
                        const SpirvModule &vertex, &fragment;
                        const std::array<float, Latte::kStageConstantFloats> &constants, &vertexConstants;
                        std::size_t constantFloats{}, vertexConstantFloats{};
                        const std::vector<DrawResources::Texture> &textures;
                        std::shared_ptr<ColorImage> targetSource;
                        std::shared_ptr<const NativeImage> targetSnapshot;
                        std::shared_ptr<ColorImage> depthSource;
                        bool overwriteTarget{};
                        // The replayer drops the previous versions' tickets, so their images can be
                        // rendered in place. Verification keeps them and gets copies instead.
                        bool supersedes{};
                        // The target is a deferred clear (ClearedImage): clear the new image to this.
                        std::optional<std::array<float, 4>> targetClear;
                };

                explicit DirectRenderer(std::shared_ptr<Context> owner) :
                    contextOwner(std::move(owner)), context(*contextOwner), device(context.device)
                {
                    VkPhysicalDeviceProperties properties{};
                    vkGetPhysicalDeviceProperties(context.physical, &properties);
                    alignment = std::max<VkDeviceSize>(
                            {256, properties.limits.minUniformBufferOffsetAlignment, properties.limits.optimalBufferCopyOffsetAlignment});
                    static const unsigned configured = [] {
                        const auto *value = std::getenv("WEMU_NATIVE_SEGMENT_DRAWS");
                        return value ? std::max(1u, unsigned(std::strtoul(value, nullptr, 10))) : 48u;
                    }();
                    drawsPerSegment = configured;
                }
                DirectRenderer(const DirectRenderer &) = delete;
                DirectRenderer &operator=(const DirectRenderer &) = delete;
                ~DirectRenderer()
                {
                    try {
                        submit();
                    } catch (...) {
                        // The failed segment was never queued; the drain below still waits for earlier work.
                        segments[current].recording = false;
                    }
                    context.drainNoThrow();
                    for (auto &segment: segments) {
                        segment.retained.clear();
                        for (auto pool: segment.descriptorPools)
                            vkDestroyDescriptorPool(device, pool, nullptr);
                        if (segment.pool)
                            vkDestroyCommandPool(device, segment.pool, nullptr);
                        destroyBuffer(segment.buffer, segment.memory);
                    }
                    if (readbackPool)
                        vkDestroyCommandPool(device, readbackPool, nullptr);
                    destroyBuffer(readbackBuffer, readbackMemory);
                    if (scanEncoderPipeline)
                        vkDestroyPipeline(device, scanEncoderPipeline, nullptr);
                    if (scanEncoderLayout)
                        vkDestroyPipelineLayout(device, scanEncoderLayout, nullptr);
                    if (scanEncoderSetLayout)
                        vkDestroyDescriptorSetLayout(device, scanEncoderSetLayout, nullptr);
                    if (scanEncoderPool)
                        vkDestroyDescriptorPool(device, scanEncoderPool, nullptr);
                    destroyBuffer(scratchBuffer, scratchMemory);
                    for (const auto &[key, entry]: framebuffers)
                        vkDestroyFramebuffer(device, entry.framebuffer, nullptr);
                    for (const auto &[key, pass]: passes)
                        vkDestroyRenderPass(device, pass, nullptr);
                    for (const auto &[key, sampler]: samplers)
                        vkDestroySampler(device, sampler, nullptr);
                    scratchTextures.clear();
                }

                // Queues everything recorded so far. Bundle submissions and readbacks call this first.
                void submit()
                {
                    auto &segment = segments[current];
                    if (!segment.recording)
                        return;
                    endPass(segment.command);
                    check(vkEndCommandBuffer(segment.command), "end direct commands");
                    segment.fence = context.enqueue(segment.command);
                    context.flush();
                    segment.recording = false;
                    current = (current + 1) % segments.size();
                }

                std::uint64_t draws() const { return renderedDraws; }
                std::uint64_t passMerges() const { return mergedDraws; }
                std::uint64_t imageReuses() const { return reusedTargetImages; }

                // Set once: direct draws are then recorded on the queue's thread.
                std::shared_ptr<RecordQueue> recorder;
                static constexpr std::size_t kBatchDraws = 8; // per handover: the record queue's lock is shared
                std::vector<QueuedDraw *> batch;
                std::deque<std::shared_ptr<QueuedDraw>> inFlight; // queued, oldest first
                std::vector<std::shared_ptr<QueuedDraw>> spare;
                std::atomic<std::uint64_t> recordedDraws{};
                std::uint64_t releasedDraws{};

                // An empty queued draw, reusing one already recorded when possible.
                std::shared_ptr<QueuedDraw> acquire()
                {
                    releaseRecorded();
                    std::shared_ptr<QueuedDraw> queued;
                    if (spare.empty())
                        queued = std::make_shared<QueuedDraw>();
                    else {
                        queued = std::move(spare.back());
                        spare.pop_back();
                    }
                    if (!queued->constants)
                        queued->constants = std::make_unique_for_overwrite<StageConstants>();
                    return queued;
                }

                // Formats of the attachments a draw writes, in location order.
                static std::vector<VkFormat> colorFormats(const QueuedDraw &queued)
                {
                    std::vector<VkFormat> formats;
                    for (const auto &target: queued.fused)
                        formats.push_back(colorVkFormat(target.format));
                    if (!depthOnly(*queued.draw))
                        formats.push_back(colorVkFormat(queued.draw->colorFormat));
                    return formats;
                }
                VkRenderPass pipelinePass(const RasterDraw &draw, const std::vector<VkFormat> &formats)
                {
                    return renderPass(formats, draw.depth.test ? directDepthFormat(draw.depth.format) : VK_FORMAT_UNDEFINED);
                }
                // The pass prefetchPipeline() would use for a draw with this state.
                VkRenderPass recipePass(const RasterDraw &draw, std::span<const Context::FusedTarget> fused, std::span<const unsigned> unwritten)
                {
                    std::vector<VkFormat> formats;
                    for (const auto &target: fused)
                        formats.push_back(colorVkFormat(target.format));
                    if (!depthOnly(draw))
                        formats.push_back(colorVkFormat(draw.colorFormat));
                    for (const auto format: unwritten)
                        formats.push_back(VkFormat(format));
                    return pipelinePass(draw, formats);
                }
                static unsigned cullKey(const RasterDraw &draw)
                {
                    return unsigned(draw.cullFront) | (unsigned(draw.cullBack) << 1) | (unsigned(draw.frontFaceClockwise) << 2);
                }
                // The pipeline a draw records with, in a pass whose attachments have these formats: the
                // draw's own first, then those it leaves untouched.
                static Context::PipelineKey pipelineKey(const QueuedDraw &queued, const std::vector<VkFormat> &formats)
                {
                    const auto &draw = *queued.draw;
                    Context::PipelineKey key{
                            queued.vertex->id, (queued.fused.empty() ? queued.fragment : queued.fusedFragment)->id, {}, draw.channelMask};
                    for (const auto &target: queued.fused) {
                        auto &entry = key.fused.emplace_back();
                        entry[0] = unsigned(target.format);
                        entry[1] = target.channelMask;
                        std::ranges::copy(blendKey(target.blend), entry.begin() + 2);
                    }
                    for (auto i = queued.fused.size() + !depthOnly(draw); i < formats.size(); ++i)
                        key.unwritten.push_back(unsigned(formats[i]));
                    key.blend = blendKey(draw.blend);
                    key.depth = depthKey(draw.depth);
                    key.depth[8] = unsigned(draw.depth.test && draw.depth.format == DepthFormat::UNorm24);
                    key.depthBias = draw.depthBias.enabled;
                    key.topology = unsigned(draw.topology);
                    key.colorFormat = unsigned(draw.colorFormat);
                    key.cull = cullKey(draw);
                    key.attributeStride = draw.vertexStage.attributeStride;
                    key.bindings.reserve(queued.textures.size());
                    for (const auto &texture: queued.textures)
                        key.bindings.push_back(texture.binding);
                    return key;
                }

                // A new pipeline starts compiling when its first draw is queued, while earlier draws are
                // still recorded. Its key depends on the pass the draw will be recorded in: one with more
                // attachments stays open for draws writing the first ones only (see record()). Follow the
                // attachments of the last draws to foresee it; a wrong guess compiles while recording.
                struct ExpectedPass {
                        std::vector<const ColorImage *> colors;
                        const ColorImage *depth{};
                        VkExtent2D extent{};
                        std::vector<VkFormat> formats;
                } expected;
                std::unordered_set<std::uint64_t> prefetched; // hashes of the states seen so far
                void prefetchPipeline(const QueuedDraw &queued)
                {
                    const auto &draw = *queued.draw;
                    const bool hasColor = !depthOnly(draw);
                    const auto targets = queued.fused.size() + hasColor;
                    const auto target = [&](std::size_t i) { return i < queued.fused.size() ? queued.fused[i].color.get() : queued.color.get(); };
                    const auto *depth = draw.depth.test ? queued.depth.get() : nullptr;
                    const auto extent = attachmentExtent(draw);
                    bool continues = expected.colors.size() >= targets && (expected.colors.size() == targets || context.independentBlend) &&
                                     expected.depth == depth && expected.extent.width == extent.width && expected.extent.height == extent.height;
                    for (std::size_t i = 0; continues && i < targets; ++i)
                        continues = expected.colors[i] == target(i);
                    if (!continues) {
                        expected = {{}, depth, extent, colorFormats(queued)};
                        for (std::size_t i = 0; i < targets; ++i)
                            expected.colors.push_back(target(i));
                    }
                    // Most draws repeat a state: hashing it costs less than building its key and taking the lock.
                    std::uint64_t hash = 0;
                    const auto mix = [&hash](std::uint64_t value) {
                        hash = (hash ^ value) * 0x9E3779B97F4A7C15ull;
                        hash ^= hash >> 32;
                    };
                    const auto &fragment = queued.fused.empty() ? queued.fragment : queued.fusedFragment;
                    mix(queued.vertex->id);
                    mix(fragment->id);
                    const auto mixBlend = [&](unsigned channelMask, ColorFormat format, const RasterDraw::Blend &blend) {
                        mix(std::uint64_t(channelMask) << 32 | unsigned(format));
                        for (const auto word: blendKey(blend))
                            mix(word);
                    };
                    for (const auto &pass: queued.fused)
                        mixBlend(pass.channelMask, pass.format, pass.blend);
                    mixBlend(draw.channelMask, draw.colorFormat, draw.blend);
                    for (const auto word: depthKey(draw.depth))
                        mix(word);
                    mix(std::uint64_t(draw.vertexStage.attributeStride) << 32 | unsigned(draw.depth.format) << 8 | unsigned(draw.topology) << 4 |
                        cullKey(draw) << 1 | unsigned(draw.depthBias.enabled));
                    for (const auto &texture: queued.textures)
                        mix(texture.binding);
                    for (auto i = targets; i < expected.formats.size(); ++i)
                        mix(unsigned(expected.formats[i]));
                    if (!prefetched.insert(hash).second)
                        return;
                    context.prefetchPipeline(pipelineKey(queued, expected.formats), queued.vertex, fragment, draw, queued.fused,
                                             pipelinePass(draw, expected.formats));
                }

                RasterResult queue(std::shared_ptr<QueuedDraw> queued)
                {
                    for (auto &texture: queued->textures) {
                        texture.captureVersion();
                        if (texture.rendered &&
                            ((!depthOnly(*queued->draw) && queued->supersedes && texture.rendered == queued->targetSource) ||
                             std::ranges::any_of(queued->fused, [&](const auto &target) { return texture.rendered == target.color; })))
                            texture.captureFeedback();
                    }
                    const auto &split = queued->draw->split;
                    // Another draw, or a pass out of sequence: the held passes render on their own.
                    if (!held.empty() && (!queued->fused.empty() || !queued->fusedFragment || split.index != held.size() ||
                                          queued->fusedFragment != held.back()->fusedFragment || split.count != held.back()->draw->split.count))
                        flushHeld();
                    queued->held = holdable(*queued);
                    auto result = prepare(*queued);
                    if (queued->held) {
                        held.push_back(std::move(queued));
                        return result;
                    }
                    if (!held.empty()) {
                        if (split.index + 1 == split.count && fusable(*queued)) {
                            for (auto &pass: held) {
                                queued->fused.push_back({pass->color, pass->colorInPlace ? nullptr : pass->targetSource, pass->draw->colorFormat, pass->draw->channelMask, pass->draw->blend});
                                pass->reset();
                                spare.push_back(std::move(pass));
                                ++context.fusedColorPasses;
                            }
                            held.clear();
                        } else
                            flushHeld();
                    }
                    enqueue(std::move(queued));
                    return result;
                }
                void enqueue(std::shared_ptr<QueuedDraw> queued)
                {
                    if (recorder && context.compiler)
                        prefetchPipeline(*queued);
                    if (!recorder) {
                        record(*queued);
                        queued->reset();
                        spare.push_back(std::move(queued));
                        return;
                    }
                    batch.push_back(queued.get());
                    inFlight.push_back(std::move(queued));
                    if (batch.size() >= kBatchDraws)
                        handOver();
                }

                // Passes of a split draw waiting for its last one. They only write their own color and
                // share the depth version the last pass replaces, so rendering all of them as
                // attachments of that pass gives the same images without copying depth for each pass
                // (BotW's G-buffer copied a 1280x720 depth surface 1550 times per frame).
                std::vector<std::shared_ptr<QueuedDraw>> held;
                bool holdable(const QueuedDraw &queued) const
                {
                    const auto &draw = *queued.draw;
                    return queued.fusedFragment && draw.split.index + 1 < draw.split.count && draw.split.index == held.size() &&
                           queued.targetSource && queued.targetSource->direct && queued.targetSource->initialized && !depthOnly(draw) &&
                           (!draw.depth.test || (queued.depthSource && queued.depthSource->direct && queued.depthSource->initialized &&
                                                 draw.depth.rendered && !draw.depth.stencil.test && !draw.depth.stencil.clear));
                }
                bool fusable(const QueuedDraw &queued) const
                {
                    const auto &draw = *queued.draw;
                    unsigned bytes = colorElementBytes(draw.colorFormat);
                    for (const auto &pass: held) {
                        const auto &other = *pass->draw;
                        if (other.width != draw.width || other.height != draw.height || other.depth.test != draw.depth.test ||
                            pass->depthSource != queued.depthSource || pass->color == queued.color ||
                            (!context.independentBlend &&
                             (other.channelMask != draw.channelMask || blendKey(other.blend) != blendKey(draw.blend))))
                            return false;
                        bytes += colorElementBytes(other.colorFormat);
                    }
                    // Tile memory bounds the attachments of one pass on Apple GPUs.
                    return queued.colorInPlace && (!draw.depth.test || queued.depthInPlace) && !draw.depth.stencil.clear && bytes <= 64 &&
                           held.size() < context.deviceProperties.limits.maxColorAttachments &&
                           held.size() < context.deviceProperties.limits.maxFragmentOutputAttachments;
                }
                // Queues the held passes as separate draws, each with its own copy of the depth.
                void flushHeld()
                {
                    for (auto &pass: std::exchange(held, {})) {
                        if (pass->draw->depth.test && !pass->depthInPlace) {
                            pass->depth = createDepth(*pass->draw);
                            pass->depthInitialized = false;
                            pass->depth->initialized = true;
                        }
                        pass->held = false;
                        enqueue(std::move(pass));
                    }
                }
                // One copy started by stage(); slots are reused once their reader let go of them.
                struct StageSlot {
                        std::shared_ptr<Context> context;
                        VkCommandPool pool{};
                        VkCommandBuffer command{};
                        VkBuffer buffer{};
                        VkDeviceMemory memory{};
                        VkDeviceSize capacity{};
                        const std::uint8_t *mapped{};
                        std::shared_ptr<ColorImage> image, encoded; // kept until the copy completed
                        std::shared_ptr<Context::BatchFence> fence;
                        std::atomic<bool> reading{};
                        // Set once the record thread submitted the copy, after which `fence` is valid.
                        std::shared_future<void> submitted;
                        bool ready(std::chrono::nanoseconds timeout)
                        {
                            if (submitted.wait_for(timeout) != std::future_status::ready)
                                return false;
                            submitted.get();
                            return context->waitFor(fence, timeout);
                        }
                        ~StageSlot()
                        {
                            try {
                                context->wait(fence);
                            } catch (...) {
                                // A lost device has nothing left to run.
                            }
                            if (pool)
                                vkDestroyCommandPool(context->device, pool, nullptr);
                            if (buffer)
                                vkDestroyBuffer(context->device, buffer, nullptr);
                            if (memory)
                                vkFreeMemory(context->device, memory, nullptr);
                        }
                };
                class Staged final : public StagedReadback {
                    public:
                        Staged(std::shared_ptr<StageSlot> slot, std::size_t bytes, bool depth16) :
                            m_slot(std::move(slot)), m_bytes(bytes), m_encoded(m_slot->encoded), m_depth16(depth16)
                        {
                            m_slot->reading.store(true, std::memory_order_relaxed);
                        }
                        ~Staged() override { m_slot->reading.store(false, std::memory_order_release); }
                        bool ready(std::chrono::nanoseconds timeout) override { return m_slot->ready(timeout); }
                        std::span<const std::uint8_t> pixels() override
                        {
                            m_slot->submitted.get();
                            m_slot->context->wait(m_slot->fence);
                            if (!m_depth16)
                                return {m_slot->mapped, m_bytes};
                            if (m_depths.empty())
                                unpackDepth16(m_slot->mapped, m_bytes / 2, m_depths);
                            return m_depths;
                        }
                        [[nodiscard]] bool encoded() const override { return m_encoded; }

                    private:
                        std::shared_ptr<StageSlot> m_slot;
                        std::size_t m_bytes;
                        bool m_encoded, m_depth16;
                        std::vector<std::uint8_t> m_depths;
                };
                // `depthAspect` copies the depths, as floats, of a depth image.
                std::shared_ptr<StagedReadback> stage(const std::shared_ptr<ColorImage> &image, unsigned width, unsigned height, unsigned pitch,
                                                      bool encodeSrgb, bool depthAspect = false)
                {
                    Profile::Scope reading(Profile::Stage::Readback);
                    flushHeld();
                    const bool depth16 = image->format == VK_FORMAT_D16_UNORM;
                    const VkDeviceSize bytes =
                            VkDeviceSize(pitch) * height * (depth16 ? 2 : depthAspect ? sizeof(float) : imageElementBytes(image->format));
                    std::shared_ptr<StageSlot> slot;
                    for (const auto &candidate: stageSlots)
                        if (!candidate->reading.load(std::memory_order_acquire) && candidate->ready({})) {
                            slot = candidate;
                            break;
                        }
                    if (!slot) {
                        slot = std::make_shared<StageSlot>();
                        slot->context = contextOwner;
                        VkCommandPoolCreateInfo info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                        info.queueFamilyIndex = context.family;
                        check(vkCreateCommandPool(device, &info, nullptr, &slot->pool), "create staged readback pool");
                        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                        allocate.commandPool = slot->pool;
                        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                        allocate.commandBufferCount = 1;
                        check(vkAllocateCommandBuffers(device, &allocate, &slot->command), "allocate staged readback");
                        stageSlots.push_back(slot);
                    } else
                        check(vkResetCommandPool(device, slot->pool, 0), "reset staged readback pool");
                    slot->fence.reset();
                    if (slot->capacity < bytes) {
                        destroyBuffer(slot->buffer, slot->memory);
                        slot->capacity = 0;
                        slot->buffer = createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, slot->memory,
                                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
                        void *mapped = nullptr;
                        check(vkMapMemory(device, slot->memory, 0, VK_WHOLE_SIZE, 0, &mapped), "map staged readback");
                        slot->mapped = static_cast<const std::uint8_t *>(mapped);
                        slot->capacity = bytes;
                    }
                    slot->image = image;
                    slot->encoded = encodeSrgb && image->format == VK_FORMAT_R8G8B8A8_UNORM
                                            ? createImage(width, height, VK_FORMAT_R8G8B8A8_SRGB, false)
                                            : nullptr;
                    ++context.readbackTransfers;
                    // The copy follows the draws queued so far, without waiting for their recording.
                    auto submitted = std::make_shared<std::promise<void>>();
                    slot->submitted = submitted->get_future().share();
                    auto result = std::make_shared<Staged>(slot, std::size_t(bytes), depth16);
                    const VkImageAspectFlags aspect = depthAspect ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
                    auto copy = [this, slot, submitted = std::move(submitted), width, height, pitch, aspect] {
                        submit();
                        recordReadback(slot->command, slot->image->image, aspect, width, height, pitch, slot->buffer,
                                       slot->encoded ? slot->encoded->image : VK_NULL_HANDLE);
                        slot->fence = context.enqueue(slot->command);
                        context.flush();
                        submitted->set_value();
                    };
                    if (recorder) {
                        handOver();
                        recorder->push(std::move(copy));
                    } else
                        copy();
                    return result;
                }
                // With `encoded`, an SRGB image, the target goes through it: a blit encodes linear colors.
                void recordReadback(VkCommandBuffer command, VkImage image, VkImageAspectFlags aspect, unsigned width, unsigned height,
                                    unsigned pitch, VkBuffer buffer, VkImage encoded = VK_NULL_HANDLE)
                {
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    check(vkBeginCommandBuffer(command, &begin), "begin direct readback");
                    if (encoded) {
                        VkImageMemoryBarrier layout{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                        layout.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        layout.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                        layout.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                        layout.srcQueueFamilyIndex = layout.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        layout.image = encoded;
                        layout.subresourceRange = {aspect, 0, 1, 0, 1};
                        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                             &layout);
                        VkImageBlit blit{};
                        blit.srcSubresource = blit.dstSubresource = {aspect, 0, 0, 1};
                        blit.srcOffsets[1] = blit.dstOffsets[1] = {int(width), int(height), 1};
                        vkCmdBlitImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, encoded, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                                       VK_FILTER_NEAREST);
                        layout.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        layout.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                        layout.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                        layout.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                             &layout);
                        image = encoded;
                    }
                    VkBufferImageCopy copy{};
                    copy.bufferRowLength = pitch;
                    copy.imageSubresource = {aspect, 0, 0, 1};
                    copy.imageExtent = {width, height, 1};
                    vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
                    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
                    check(vkEndCommandBuffer(command), "end direct readback");
                }
                std::shared_ptr<ColorImage> createDepth(const RasterDraw &draw)
                {
                    auto image = createImage(draw.depth.width, draw.depth.height, directDepthFormat(draw.depth.format), true);
                    image->depthFormat = draw.depth.format;
                    return image;
                }
                // Gives the batched draws to the record thread. The queue stops before this renderer is
                // destroyed, and each draw stays in inFlight until recorded: tasks own no references.
                void handOver(bool rethrow = true)
                {
                    if (batch.empty())
                        return;
                    auto task = [this, draws = std::exchange(batch, {})] {
                        for (auto *draw: draws) {
                            record(*draw);
                            if constexpr (kRecorderReleases)
                                draw->reset();
                            recordedDraws.fetch_add(1, std::memory_order_release);
                        }
                    };
                    if (rethrow)
                        recorder->push(std::move(task));
                    else
                        recorder->pushNoThrow(std::move(task));
                }
                // For destruction and statistics readers: a failure is reported by the next push or drain.
                void handOverNoThrow() noexcept
                {
                    try {
                        handOver(false);
                    } catch (...) {
                        recorder->markLost();
                    }
                }
                // Recorded draws are recycled on the thread that allocated their buffers, which glibc's
                // allocator does without cross-thread locking, and their images become reusable. macOS's
                // allocator has no such cost: there the record thread, which has time left, releases them.
#if defined(__APPLE__)
                static constexpr bool kRecorderReleases = true;
#else
                static constexpr bool kRecorderReleases = false;
#endif
                void releaseRecorded()
                {
                    const auto recorded = recordedDraws.load(std::memory_order_acquire);
                    while (releasedDraws < recorded) {
                        auto &queued = inFlight.front();
                        if constexpr (!kRecorderReleases)
                            queued->reset();
                        if (spare.size() < 256)
                            spare.push_back(std::move(queued));
                        inFlight.pop_front();
                        ++releasedDraws;
                    }
                }
                // Once the record thread stopped. Queued draws refer to readbacks that own this renderer:
                // the ones left would keep it, and its context, alive after the backend.
                void releaseDraws() noexcept
                {
                    batch.clear();
                    held.clear();
                    inFlight.clear();
                    spare.clear();
                    releasedDraws = recordedDraws.load(std::memory_order_acquire);
                }
                // Draws not handed over yet are recorded before the queue drains.
                void drainRecorder()
                {
                    flushHeld();
                    handOver();
                    recorder->drain();
                    releaseRecorded();
                }

                // Submits everything queued so far, for work other than direct draws that must follow it.
                void flushQueued()
                {
                    flushHeld();
                    if (recorder)
                        drainRecorder();
                    submit();
                }

                // Chooses the draw's attachments and versions and returns its tickets; the commands are
                // recorded later, in queue order, by record().
                RasterResult prepare(QueuedDraw &queued)
                {
                    if (!queued.draw)
                        throw std::logic_error("queued direct draw without a draw");
                    const auto &draw = *queued.draw;
                    const bool hasColor = !depthOnly(draw);
                    const bool colorInPlace = hasColor && queued.targetSource && queued.targetSource->direct && queued.supersedes;
                    const bool depthInPlace = draw.depth.test && queued.depthSource && queued.depthSource->direct &&
                                              ((queued.supersedes && !draw.depth.preserveInput) || (!draw.depth.write && !draw.depth.stencil.test));
                    queued.colorInPlace = colorInPlace;
                    queued.depthInPlace = depthInPlace;
                    if (hasColor) {
                        queued.color =
                                colorInPlace ? queued.targetSource : createImage(draw.width, draw.height, colorVkFormat(draw.colorFormat), false);
                        queued.colorInitialized = queued.color->initialized;
                    }
                    if (draw.depth.test) {
                        if (depthInPlace)
                            queued.depth = queued.depthSource;
                        else if (!queued.held)
                            queued.depth = createDepth(draw);
                        queued.depthInitialized = queued.depth && queued.depth->initialized;
                    }
                    RasterResult result;
                    if (queued.held && draw.depth.test && !depthInPlace) {
                        // The caller keeps the version it passed: only the last pass replaces it.
                        result.depthReadback = draw.depth.rendered;
                        result.stencilReadback = draw.depth.stencil.rendered;
                    } else if (const auto &depth = queued.depth) {
                        depth->initialized = true;
                        // A read-only draw that had to upload or copy its depth still returns the new
                        // image, so later draws find the surface resident instead of uploading again.
                        if (draw.depth.write || draw.depth.stencil.test || draw.depth.stencil.clear || !depthInPlace) {
                            if (draw.depth.write || draw.depth.stencil.test || draw.depth.stencil.clear)
                                ++depth->version;
                            result.depthReadback = std::make_shared<RasterReadback>(
                                    draw.depth.target.size_bytes(), std::make_shared<NativeImage>(shared_from_this(), NativeImage::Aspect::Depth, depth,
                                                                                                  draw.depth.pitch, depthPadding(draw.depth)));
                            if (stencilStorage(depth->format)) {
                                auto stencilPadding = std::make_shared<std::vector<std::uint8_t>>();
                                if (draw.depth.pitch > draw.depth.width && !draw.depth.stencil.target.empty())
                                    for (unsigned y = 0; y < draw.depth.height; ++y) {
                                        const auto rowPadding = draw.depth.stencil.target.subspan(
                                                std::size_t(y) * draw.depth.pitch + draw.depth.width, draw.depth.pitch - draw.depth.width);
                                        stencilPadding->insert(stencilPadding->end(), rowPadding.begin(), rowPadding.end());
                                    }
                                result.stencilReadback = std::make_shared<RasterReadback>(
                                        draw.depth.stencil.target.size(),
                                        std::make_shared<NativeImage>(shared_from_this(), NativeImage::Aspect::Stencil, depth, draw.depth.pitch,
                                                                      std::move(stencilPadding)));
                            }
                        }
                    }
                    ++renderedDraws;
                    const auto &color = queued.color;
                    if (!color) {
                        // The guest color binding is unused: preserve its exact version.
                        result.readback = draw.renderedTarget;
                        if (!result.readback)
                            result.unchangedTarget = draw.target.size();
                        return result;
                    }
                    color->initialized = true;
                    ++color->version;
                    // Attachments are rendered in place: record() finds them in queued.fused.
                    for (std::size_t i = 0; i < queued.fused.size(); ++i) {
                        const auto &image = queued.fused[i].color;
                        const auto &attachment = draw.attachments[i];
                        ++image->version;
                        ++context.fusedColorPasses;
                        result.attachments.push_back(
                                colorVersion(image, attachment.pitch, attachment.rendered->size(),
                                             std::static_pointer_cast<const NativeImage>(attachment.rendered->image())->padding));
                    }
                    std::shared_ptr<const std::vector<std::uint8_t>> padding;
                    if (queued.targetSnapshot)
                        padding = queued.targetSnapshot->padding;
                    else
                        padding = colorPadding(draw.target, draw.width, draw.height, draw.pitch, draw.colorFormat);
                    result.readback = colorVersion(color, draw.pitch, draw.target.size(), std::move(padding));
                    return result;
                }
                // The columns of a target past its width, which stay on the CPU.
                static std::shared_ptr<const std::vector<std::uint8_t>> colorPadding(std::span<const std::uint8_t> target, unsigned width,
                                                                                     unsigned height, unsigned pitch, ColorFormat format)
                {
                    if (pitch <= width)
                        return {};
                    const auto elementBytes = colorElementBytes(format);
                    const auto rowBytes = std::size_t(pitch - width) * elementBytes;
                    auto padding = std::make_shared<std::vector<std::uint8_t>>(rowBytes * height);
                    for (unsigned y = 0; y < height; ++y)
                        std::memcpy(padding->data() + y * rowBytes, target.data() + (std::size_t(y) * pitch + width) * elementBytes, rowBytes);
                    return padding;
                }
                // An image to render in place, starting from these pixels or this color.
                std::shared_ptr<RasterReadback> createTarget(std::span<const std::uint8_t> pixels, unsigned width, unsigned height, unsigned pitch,
                                                             ColorFormat format, std::optional<std::array<float, 4>> cleared)
                {
                    flushHeld();
                    auto image = createImage(width, height, colorVkFormat(format), false);
                    image->initialized = true;
                    ++image->version;
                    auto result = colorVersion(image, pitch, pixels.size(), colorPadding(pixels, width, height, pitch, format));
                    std::vector<std::uint8_t> upload;
                    if (!cleared)
                        upload.assign(pixels.begin(), pixels.end());
                    auto task = [this, image = std::move(image), upload = std::move(upload), pitch, cleared] {
                        const auto bytes = (upload.size() + alignment - 1) / alignment * alignment;
                        auto &segment = open(bytes);
                        endPass(segment.command);
                        if (cleared) {
                            clearImage(segment.command, *image, *cleared);
                            ++context.targetClears;
                        } else {
                            std::memcpy(segment.mapped + segment.used, upload.data(), upload.size());
                            uploadImage(segment.command, *image, segment.buffer, segment.used, pitch, false);
                            segment.used += bytes;
                            ++context.targetUploadTransfers;
                        }
                        imageBarrier(segment.command, image->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                        segment.retained.push_back(image);
                    };
                    if (recorder) {
                        handOver();
                        recorder->push(std::move(task));
                    } else
                        task();
                    return result;
                }
                // The ticket of a color image's current version.
                std::shared_ptr<RasterReadback> colorVersion(const std::shared_ptr<ColorImage> &image, unsigned pitch, std::size_t bytes,
                                                             std::shared_ptr<const std::vector<std::uint8_t>> padding)
                {
                    return std::make_shared<RasterReadback>(
                            bytes, std::make_shared<NativeImage>(shared_from_this(), NativeImage::Aspect::Color, image, pitch, std::move(padding)));
                }

                void record(const QueuedDraw &queued)
                {
                    const Inputs in{*queued.draw,
                                    *queued.vertex,
                                    *queued.fragment,
                                    queued.constants->fragment,
                                    queued.constants->vertex,
                                    queued.constantFloats,
                                    queued.vertexConstantFloats,
                                    queued.textures,
                                    queued.targetSource,
                                    queued.targetSnapshot,
                                    queued.depthSource,
                                    queued.overwriteTarget,
                                    queued.supersedes,
                                    queued.targetClear};
                    static const bool profile = [] {
                        const auto *setting = std::getenv("WEMU_NATIVE_DIRECT_PROFILE");
                        return setting && setting[0] == '1';
                    }();
                    std::array<std::chrono::steady_clock::time_point, 10> marks;
                    const auto mark = [&](unsigned slot) {
                        if (profile)
                            marks[slot] = std::chrono::steady_clock::now();
                    };
                    mark(0);
                    const auto &draw = in.draw;
                    const bool hasColor = !depthOnly(draw);
                    const bool colorInPlace = queued.colorInPlace;
                    const bool colorCopy = hasColor && in.targetSource && !colorInPlace;
                    const bool colorUpload = hasColor && !in.targetSource && !in.overwriteTarget;
                    const bool depthInPlace = queued.depthInPlace;
                    const bool depthCopy = draw.depth.test && in.depthSource && !depthInPlace;
                    const bool depthUpload = draw.depth.test && !in.depthSource;

                    // Classify textures before recording, so the whole draw fits in one segment.
                    enum class Source : std::uint8_t { Shared, Direct, Copy, Private };
                    std::vector<Source> sources(in.textures.size());
                    std::vector<std::shared_ptr<CachedTexture>> shared(in.textures.size());
                    std::vector<std::shared_ptr<ScratchTexture>> assembled(in.textures.size());
                    VkDeviceSize need = 0;
                    const auto reserve = [&](VkDeviceSize bytes) { need += (bytes + alignment - 1) / alignment * alignment; };
                    reserve(sizeof(in.constants));
                    if (draw.vertexStage.shader)
                        reserve(sizeof(in.vertexConstants));
                    const bool compact = draw.vertexStage.attributeStride != 0;
                    const auto vertexBytes = compact ? draw.vertexStage.attributes.size_bytes() : draw.vertices.size_bytes();
                    const void *vertexData = compact ? static_cast<const void *>(draw.vertexStage.attributes.data()) : draw.vertices.data();
                    // Owned compact arrays live in the vertex arena while their owner does: later
                    // draws bind that copy instead of uploading the same arrays again.
                    std::shared_ptr<VertexAllocation> residentVertices;
                    VkDeviceSize residentIndexOffset{};
                    const auto *vertexOwner = compact ? draw.vertexStage.attributesOwner.get() : nullptr;
                    if (vertexOwner)
                        if (const auto found = vertexCache.find(vertexOwner); found != vertexCache.end()) {
                            if (!found->second.owner.expired() && found->second.attributeBytes == vertexBytes &&
                                found->second.indexBytes == draw.indices.size_bytes()) {
                                found->second.used = ++vertexClock;
                                residentVertices = found->second.allocation;
                                residentIndexOffset = found->second.indexOffset;
                                ++context.residentVertexHits;
                            } else {
                                vertexCacheBytes -= found->second.allocation->bytes;
                                vertexCache.erase(found);
                            }
                        }
                    if (!residentVertices) {
                        reserve(vertexBytes);
                        reserve(draw.indices.size_bytes());
                    }
                    if (compact)
                        reserve(sizeof(compactAttributeDefaults));
                    if (colorUpload && !in.targetClear)
                        reserve(draw.target.size());
                    if (depthUpload && !draw.depth.clear)
                        reserve(draw.depth.target.size_bytes());
                    if (depthUpload && draw.depth.format == DepthFormat::UNorm24 && !draw.depth.stencil.clear)
                        reserve(draw.depth.stencil.target.size());
                    static const bool directTextures = [] {
                        const auto *value = std::getenv("WEMU_NATIVE_DIRECT_TEXTURES");
                        return !value || value[0] != '0';
                    }();
                    for (std::size_t i = 0; i < in.textures.size(); ++i) {
                        const auto &texture = in.textures[i];
                        if (texture.layerSet) {
                            sources[i] = Source::Copy;
                            assembled[i] = findAssembled(texture);
                            continue;
                        }
                        if (texture.rendered) {
                            // Sampling an attachment of this draw would be a feedback loop: copy it first.
                            const bool attached = (hasColor && texture.rendered == in.targetSource) || texture.rendered == in.depthSource ||
                                                  std::ranges::any_of(queued.fused, [&](const auto &target) { return texture.rendered == target.color; });
                            sources[i] = directTextures && !attached && (!texture.array || texture.planar) && !texture.cube && texture.mips.empty() &&
                                                         texture.rendered->format == texture.format
                                                 ? Source::Direct
                                                 : Source::Copy;
                            if (sources[i] == Source::Copy)
                                assembled[i] = findAssembled(texture);
                            continue;
                        }
                        if (texture.snapshotOwner && !texture.snapshot.empty()) {
                            sources[i] = Source::Shared;
                            shared[i] = findSharedTexture(texture);
                            if (!shared[i])
                                reserve(texture.bytes());
                            continue;
                        }
                        sources[i] = Source::Private;
                        reserve(texture.bytes());
                    }
                    // Assembled arrays this draw must refresh: start from the superseded copy of the
                    // same array, once every copy the draw samples as is has been set aside.
                    std::vector<AssembledBase> bases(in.textures.size());
                    for (std::size_t i = 0; i < in.textures.size(); ++i) {
                        const auto &texture = in.textures[i];
                        if (!texture.layerSet || assembled[i])
                            continue;
                        // Another binding of the same view samples the copy made for the first one.
                        const auto key = assembledKey(texture);
                        bool repeated = false;
                        for (std::size_t j = 0; !repeated && j < i; ++j)
                            repeated = in.textures[j].layerSet && !assembled[j] && assembledKey(in.textures[j]) == key;
                        if (repeated)
                            continue;
                        bases[i] = takeAssembledBase(texture, assembled);
                        for (std::size_t layer = 0; layer < texture.layerSet->entries.size(); ++layer)
                            if (!bases[i].keeps(layer))
                                reserve(texture.layerSet->entries[layer].bytes.size());
                    }

                    // A draw recording no transfer or layout change, into the attachments of the render
                    // pass left open, continues it: a pass and two full barriers per draw were most of
                    // the driver's time in a MK8 race (4500 draws per frame).
                    bool passFree = (colorInPlace || !hasColor) && (depthInPlace || !draw.depth.test) && !draw.depth.stencil.clear &&
                                    !(vertexOwner && !residentVertices) &&
                                    std::ranges::none_of(queued.fused, [](const auto &target) { return bool(target.source); });
                    // Rendered images the pass already samples keep their layout until it ends.
                    for (std::size_t i = 0; passFree && i < sources.size(); ++i)
                        passFree = shared[i] || assembled[i] ||
                                   (sources[i] == Source::Direct && openPass &&
                                    std::ranges::find(openPass->sampled, in.textures[i].rendered) != openPass->sampled.end());
                    mark(1);
                    auto &segment = open(need);
                    mark(2);
                    const auto command = segment.command;
                    const auto extent = attachmentExtent(draw);
                    // The draw's targets must be the first attachments of the pass, in order: it can then
                    // leave further ones untouched. BotW's G-buffer alternates materials writing three
                    // and four targets, each change of which closed a full-screen pass.
                    const std::size_t targets = queued.fused.size() + hasColor;
                    const auto attachedFirst = [&] {
                        if (openPass->colors.size() < targets || (openPass->colors.size() > targets && !context.independentBlend))
                            return false;
                        for (std::size_t i = 0; i < queued.fused.size(); ++i)
                            if (openPass->colors[i] != queued.fused[i].color.get())
                                return false;
                        return !hasColor || openPass->colors[targets - 1] == in.targetSource.get();
                    };
                    const bool continuesPass = passFree && openPass && attachedFirst() &&
                                               openPass->depth == (draw.depth.test ? in.depthSource.get() : nullptr) &&
                                               openPass->extent.width == extent.width && openPass->extent.height == extent.height;
                    if (!continuesPass)
                        endPass(command);
                    const auto pushUpload = [&](const void *data, std::size_t bytes, std::size_t reserved) {
                        const auto offset = segment.used;
                        if (bytes)
                            std::memcpy(segment.mapped + offset, data, bytes);
                        segment.used += (std::max(bytes, reserved) + alignment - 1) / alignment * alignment;
                        return offset;
                    };
                    const auto constantsOffset = pushUpload(nullptr, 0, sizeof(in.constants));
                    copyStageConstants(segment.mapped + constantsOffset, in.constants, in.constantFloats, queued.constantRegisters);
                    VkDeviceSize vertexConstantsOffset{};
                    if (draw.vertexStage.shader) {
                        vertexConstantsOffset = pushUpload(nullptr, 0, sizeof(in.vertexConstants));
                        copyStageConstants(segment.mapped + vertexConstantsOffset, in.vertexConstants, in.vertexConstantFloats,
                                           draw.vertexStage.shader->constantRegisters);
                    }
                    const auto verticesOffset = residentVertices ? VkDeviceSize{} : pushUpload(vertexData, vertexBytes, 0);
                    const auto defaultsOffset =
                            compact ? pushUpload(compactAttributeDefaults.data(), sizeof(compactAttributeDefaults), 0) : VkDeviceSize{};
                    const auto indicesOffset =
                            residentVertices || draw.indices.empty() ? VkDeviceSize{} : pushUpload(draw.indices.data(), draw.indices.size_bytes(), 0);
                    bool copiedVertices = false;
                    if (vertexOwner && !residentVertices) {
                        const auto indexOffset = (vertexBytes + alignment - 1) / alignment * alignment;
                        if (auto allocation = allocateVertices(indexOffset + draw.indices.size_bytes())) {
                            const VkBufferCopy copies[]{{verticesOffset, allocation->offset, vertexBytes},
                                                        {indicesOffset, allocation->offset + indexOffset, draw.indices.size_bytes()}};
                            vkCmdCopyBuffer(command, segment.buffer, allocation->buffer, draw.indices.empty() ? 1 : 2, copies);
                            copiedVertices = true;
                            vertexCacheBytes += allocation->bytes;
                            vertexCache[vertexOwner] = {draw.vertexStage.attributesOwner, allocation,   indexOffset, vertexBytes,
                                                        draw.indices.size_bytes(),        ++vertexClock};
                            residentVertices = std::move(allocation);
                            residentIndexOffset = indexOffset;
                        }
                    }
                    if (residentVertices)
                        segment.retained.push_back(residentVertices);

                    // Textures first: their transfers must precede the render pass.
                    mark(3);
                    std::vector<VkDescriptorImageInfo> imageInfos(in.textures.size());
                    std::vector<std::shared_ptr<ColorImage>> sampled;
                    for (std::size_t i = 0; i < in.textures.size(); ++i) {
                        const auto &texture = in.textures[i];
                        imageInfos[i].sampler = sampler(texture);
                        imageInfos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        switch (sources[i]) {
                            case Source::Shared:
                                if (!shared[i])
                                    shared[i] = createSharedTexture(texture, segment, pushUpload);
                                imageInfos[i].imageView = shared[i]->view;
                                segment.retained.push_back(shared[i]);
                                break;
                            case Source::Direct:
                                imageInfos[i].imageView = texture.rendered->samplingView(texture.components, texture.array);
                                if (std::find(sampled.begin(), sampled.end(), texture.rendered) == sampled.end())
                                    sampled.push_back(texture.rendered);
                                segment.retained.push_back(texture.rendered);
                                ++context.directTextureBindings;
                                context.directTextureBytes += texture.bytes();
                                break;
                            case Source::Copy:
                            case Source::Private: {
                                // Every draw sampling a rendered array, cube or mip chain assembled it
                                // again: reuse the copy while its sources keep their versions.
                                if (sources[i] == Source::Copy && !assembled[i])
                                    assembled[i] = findAssembled(texture); // by an earlier binding of this draw
                                if (assembled[i]) {
                                    imageInfos[i].imageView = assembled[i]->view;
                                    segment.retained.push_back(assembled[i]);
                                    ++context.assembledTextureHits;
                                    break;
                                }
                                auto scratch = bases[i].image ? bases[i].image : scratchTexture(texture);
                                ++scratch->content;
                                if (sources[i] == Source::Copy)
                                    copyRendered(command, texture, *scratch, bases[i], [&](std::span<const std::uint8_t> bytes) {
                                        return std::pair{segment.buffer, pushUpload(bytes.data(), bytes.size(), 0)};
                                    });
                                else {
                                    const auto offset = pushUpload(nullptr, 0, texture.bytes());
                                    texture.copyTo(segment.mapped + offset);
                                    uploadTexels(command, texture, scratch->image, segment.buffer, offset, true);
                                }
                                imageInfos[i].imageView = scratch->view;
                                if (sources[i] == Source::Copy)
                                    rememberAssembled(texture, scratch);
                                segment.retained.push_back(std::move(scratch));
                                if (sources[i] == Source::Copy) {
                                    if (texture.rendered)
                                        segment.retained.push_back(texture.rendered);
                                    if (texture.layerSet)
                                        segment.retained.push_back(texture.layerSet);
                                    ++context.residentTextureCopies;
                                }
                                break;
                            }
                        }
                    }

                    // Attachments: render in place, or start a direct image from a copy or CPU bytes.
                    mark(4);
                    const auto &color = queued.color, &depth = queued.depth;
                    VkImageLayout colorLayout = VK_IMAGE_LAYOUT_UNDEFINED, depthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                    if (hasColor) {
                        if (colorInPlace)
                            colorLayout = queued.colorInitialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
                        else {
                            if (colorCopy) {
                                copyImage(command, *in.targetSource, *color, false);
                                segment.retained.push_back(in.targetSource);
                                ++context.targetCopyTransfers;
                                colorLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                            } else if (colorUpload && in.targetClear) {
                                clearImage(command, *color, *in.targetClear);
                                ++context.targetClears;
                                colorLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                            } else if (colorUpload) {
                                const auto offset = pushUpload(draw.target.data(), draw.target.size(), 0);
                                uploadImage(command, *color, segment.buffer, offset, draw.pitch, false);
                                ++context.targetUploadTransfers;
                                colorLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                            } else
                                ++context.fullOverwriteDraws;
                        }
                    }
                    for (const auto &target: queued.fused)
                        if (target.source) {
                            copyImage(command, *target.source, *target.color, false);
                            segment.retained.push_back(target.source);
                            ++context.targetCopyTransfers;
                        }
                    if (draw.depth.test) {
                        if (depthInPlace)
                            depthLayout = queued.depthInitialized ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
                        else {
                            if (depthCopy) {
                                copyImage(command, *in.depthSource, *depth, true);
                                segment.retained.push_back(in.depthSource);
                            } else if (draw.depth.clear) {
                                clearDepthImage(command, *depth, *draw.depth.clear);
                                ++context.depthClears;
                            } else {
                                const auto depths = std::as_bytes(draw.depth.target);
                                const std::span bytes(reinterpret_cast<const std::uint8_t *>(depths.data()), depths.size());
                                const bool depth16 = depth->format == VK_FORMAT_D16_UNORM;
                                const auto offset = pushUpload(depth16 ? nullptr : bytes.data(), depth16 ? 0 : bytes.size(), bytes.size());
                                if (depth16)
                                    packDepth16(bytes, segment.mapped + offset);
                                uploadImage(command, *depth, segment.buffer, offset, draw.depth.pitch, true);
                            }
                            depthLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                            if (stencilStorage(depth->format) && !depthCopy && !draw.depth.stencil.clear) {
                                const auto offset = pushUpload(draw.depth.stencil.target.data(), draw.depth.stencil.target.size(), 0);
                                VkBufferImageCopy copy{};
                                copy.bufferOffset = offset;
                                copy.bufferRowLength = draw.depth.pitch;
                                copy.imageSubresource = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1};
                                copy.imageExtent = {draw.depth.width, draw.depth.height, 1};
                                vkCmdCopyBufferToImage(command, segment.buffer, depth->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                            }
                        }
                        if (stencilStorage(depth->format) && draw.depth.stencil.clear) {
                            imageBarrier(command, depth->image, depthAspects(depth->format), depthLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                            const VkClearDepthStencilValue value{0, *draw.depth.stencil.clear};
                            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
                            vkCmdClearDepthStencilImage(command, depth->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
                            depthLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                        }
                    }
                    mark(5);
                    std::vector<VkImageMemoryBarrier> barriers;
                    const auto transition = [&](const ColorImage &image, bool depthAspect, VkImageLayout from, VkImageLayout to) {
                        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        barrier.image = image.image;
                        barrier.subresourceRange = {depthAspect || nativeDepthFormat(image.format) ? depthAspects(image.format)
                                                                                                   : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT),
                                                    0, 1, 0, 1};
                        barrier.oldLayout = from;
                        barrier.newLayout = to;
                        barrier.srcAccessMask = from == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
                        barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                        barriers.push_back(barrier);
                    };
                    if (color)
                        transition(*color, false, colorLayout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                    for (const auto &target: queued.fused)
                        transition(*target.color, false, target.source ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                    if (depth)
                        transition(*depth, true, depthLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                    for (const auto &image: sampled)
                        transition(*image, false, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    const VkMemoryBarrier vertexCopy{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
                                                     VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT};
                    if (!continuesPass)
                        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                                             copiedVertices ? 1 : 0, &vertexCopy, 0, nullptr, unsigned(barriers.size()), barriers.data());

                    auto formats = colorFormats(queued);
                    if (continuesPass)
                        formats = openPass->formats;
                    const auto pass = pipelinePass(draw, formats);
                    const auto &fragment = queued.fused.empty() ? in.fragment : *queued.fusedFragment;
                    const auto key = pipelineKey(queued, formats);
                    const auto &pipeline = context.pipelineFor(key, in.vertex, fragment, draw, key.bindings, pass, queued.fused);

                    mark(6);
                    // Assembled vertices need no set of their own.
                    const auto descriptors = allocateDescriptors(segment, pipeline.setLayouts, draw.vertexStage.shader ? 2 : 1);
                    std::vector<VkWriteDescriptorSet> writes;
                    const VkDescriptorBufferInfo constantsInfo{segment.buffer, constantsOffset, sizeof(in.constants)};
                    const VkDescriptorBufferInfo vertexConstantsInfo{segment.buffer, vertexConstantsOffset, sizeof(in.vertexConstants)};
                    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    write.dstSet = descriptors[0];
                    write.descriptorCount = 1;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                    write.pBufferInfo = &constantsInfo;
                    writes.push_back(write);
                    if (draw.vertexStage.shader) {
                        write.dstSet = descriptors[1];
                        write.dstBinding = kVertexBindings;
                        write.pBufferInfo = &vertexConstantsInfo;
                        writes.push_back(write);
                    }
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pBufferInfo = nullptr;
                    for (std::size_t i = 0; i < in.textures.size(); ++i) {
                        write.dstBinding = in.textures[i].binding;
                        write.dstSet = descriptors[stageSet(write.dstBinding)];
                        write.pImageInfo = &imageInfos[i];
                        writes.push_back(write);
                    }
                    vkUpdateDescriptorSets(device, unsigned(writes.size()), writes.data(), 0, nullptr);
                    mark(7);

                    if (continuesPass)
                        ++mergedDraws;
                    else {
                        VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
                        begin.renderPass = pass;
                        begin.renderArea.extent = extent;
                        begin.framebuffer = framebuffer(pass, queued.fused, color, depth, extent);
                        vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
                        openPass = OpenPass{depth.get(), extent, {}, formats};
                        for (const auto &target: queued.fused)
                            openPass->colors.push_back(target.color.get());
                        if (color)
                            openPass->colors.push_back(color.get());
                        openPass->sampled = std::move(sampled);
                    }
                    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.pipeline);
                    const VkViewport viewport{0, 0, float(rasterWidth(draw)), float(rasterHeight(draw)), 0, 1};
                    const auto scissor = clippedScissor(draw);
                    vkCmdSetViewport(command, 0, 1, &viewport);
                    vkCmdSetScissor(command, 0, 1, &scissor);
                    const bool floatBias = draw.depthBias.enabled && draw.depth.format == DepthFormat::Float32;
                    vkCmdSetDepthBias(command, floatBias ? draw.depthBias.constant : 0.f, floatBias ? draw.depthBias.clamp : 0.f,
                                      floatBias ? draw.depthBias.slope : 0.f);
                    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.layout, 0, draw.vertexStage.shader ? 2 : 1,
                                            descriptors.data(), 0, nullptr);
                    struct VertexPush {
                            float scale[3], unused;
                            float window[4], depth[2], alphaReference;
                            std::int32_t alphaFunction;
                            std::int32_t inputs[16];
                            float bias[4];
                    } push{};
                    static_assert(sizeof(push) == 128);
                    push.scale[0] = 2.0f / float(rasterWidth(draw));
                    push.scale[1] = 2.0f / float(rasterHeight(draw));
                    push.scale[2] = draw.depth.test ? 1.f : 0.f;
                    push.window[0] = draw.vertexStage.viewport[0];
                    push.window[1] = draw.vertexStage.viewport[1];
                    push.window[2] = draw.vertexStage.viewport[2] * .5f;
                    push.window[3] = draw.vertexStage.viewport[3] * .5f;
                    push.depth[0] = draw.vertexStage.viewport[4];
                    push.depth[1] = draw.vertexStage.viewport[5];
                    push.alphaReference = draw.alphaTest.reference;
                    push.alphaFunction = std::int32_t(draw.alphaTest.function);
                    std::fill(std::begin(push.inputs), std::end(push.inputs), -1);
                    std::copy_n(draw.vertexStage.inputParams.begin(), draw.vertexStage.inputCount, push.inputs);
                    if (draw.depthBias.enabled && draw.depth.format != DepthFormat::Float32) {
                        push.bias[0] = draw.depthBias.constant / (draw.depth.format == DepthFormat::UNorm16 ? 65535.f : 16777215.f);
                        push.bias[1] = draw.depthBias.slope;
                        push.bias[2] = draw.depthBias.clamp;
                    }
                    vkCmdPushConstants(command, pipeline.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
                    const VkBuffer vertexBuffers[]{residentVertices ? residentVertices->buffer : segment.buffer, segment.buffer};
                    const VkDeviceSize vertexOffsets[]{residentVertices ? residentVertices->offset : verticesOffset, defaultsOffset};
                    vkCmdBindVertexBuffers(command, 0, compact ? 2 : 1, vertexBuffers, vertexOffsets);
                    if (draw.indices.empty())
                        vkCmdDraw(command, unsigned(vertexCount(draw)), 1, 0, 0);
                    else {
                        if (residentVertices)
                            vkCmdBindIndexBuffer(command, residentVertices->buffer, residentVertices->offset + residentIndexOffset,
                                                 VK_INDEX_TYPE_UINT32);
                        else
                            vkCmdBindIndexBuffer(command, segment.buffer, indicesOffset, VK_INDEX_TYPE_UINT32);
                        vkCmdDrawIndexed(command, unsigned(draw.indices.size()), 1, 0, 0, 0);
                    }
                    // The pass stays open for the next draw; endPass() returns the sampled images.
                    mark(8);
                    const auto report = [&] {
                        mark(9);
                        if (!profile)
                            return;
                        const auto us = [&](unsigned first, unsigned last) {
                            return std::chrono::duration_cast<std::chrono::microseconds>(marks[last] - marks[first]).count();
                        };
                        if (us(0, 9) >= 100)
                            Utils::Log::error("[NATIVE_DIRECT_PROFILE] ps={:016X} total_us={} setup_us={} open_us={} uploads_us={} textures_us={} "
                                              "attachments_us={} pipeline_us={} descriptors_us={} commands_us={} tickets_us={} textures={} "
                                              "sampled={} merged={}",
                                              queued.shaderHash, us(0, 9), us(0, 1), us(1, 2), us(2, 3), us(3, 4), us(4, 5), us(5, 6), us(6, 7),
                                              us(7, 8), us(8, 9), in.textures.size(), sampled.size(), continuesPass);
                    };
                    if (depth)
                        segment.retained.push_back(depth);
                    if (color)
                        segment.retained.push_back(color);
                    for (const auto &target: queued.fused)
                        segment.retained.push_back(target.color);
                    if (++segment.draws >= drawsPerSegment)
                        submit();
                    report();
                }

            private:
                // Device-local blocks for vertex arrays reused across draws. A range returns to its
                // block once neither the cache nor an in-flight segment refers to it.
                struct VertexArena {
                        struct Block {
                                VkBuffer buffer{};
                                VkDeviceMemory memory{};
                                VkDeviceSize size{};
                                std::map<VkDeviceSize, VkDeviceSize> free; // offset -> bytes
                        };
                        VkDevice device{};
                        std::vector<Block> blocks;
                        std::mutex mutex;
                        ~VertexArena()
                        {
                            for (auto &block: blocks) {
                                vkDestroyBuffer(device, block.buffer, nullptr);
                                vkFreeMemory(device, block.memory, nullptr);
                            }
                        }
                        void release(std::size_t index, VkDeviceSize offset, VkDeviceSize bytes)
                        {
                            std::lock_guard lock(mutex);
                            auto &free = blocks[index].free;
                            auto next = free.lower_bound(offset);
                            if (next != free.begin())
                                if (const auto previous = std::prev(next); previous->first + previous->second == offset) {
                                    offset = previous->first;
                                    bytes += previous->second;
                                    free.erase(previous);
                                }
                            if (next != free.end() && offset + bytes == next->first) {
                                bytes += next->second;
                                free.erase(next);
                            }
                            free.emplace(offset, bytes);
                        }
                };
                struct VertexAllocation {
                        std::shared_ptr<VertexArena> arena;
                        std::size_t block{};
                        VkDeviceSize offset{}, bytes{};
                        VkBuffer buffer{};
                        VertexAllocation(std::shared_ptr<VertexArena> owner, std::size_t index, VkDeviceSize start, VkDeviceSize size,
                                         VkBuffer target) : arena(std::move(owner)), block(index), offset(start), bytes(size), buffer(target)
                        {
                        }
                        VertexAllocation(const VertexAllocation &) = delete;
                        VertexAllocation &operator=(const VertexAllocation &) = delete;
                        ~VertexAllocation() { arena->release(block, offset, bytes); }
                };
                struct CachedVertices {
                        std::weak_ptr<const void> owner;
                        std::shared_ptr<VertexAllocation> allocation;
                        VkDeviceSize indexOffset{}, attributeBytes{}, indexBytes{};
                        std::uint64_t used{};
                };
                // Null when the arena is full, so the draw uploads its arrays as before.
                std::shared_ptr<VertexAllocation> allocateVertices(VkDeviceSize bytes)
                {
                    constexpr VkDeviceSize cacheBudget = 160ull << 20, arenaBudget = 256ull << 20, blockBytes = 64ull << 20;
                    bytes = (bytes + alignment - 1) / alignment * alignment;
                    if (bytes > blockBytes)
                        return {};
                    if (vertexCacheBytes + bytes > cacheBudget || vertexCache.size() >= 4096) {
                        // Dead owners first, then least recently used arrays down to three quarters.
                        std::erase_if(vertexCache, [&](const auto &entry) {
                            if (!entry.second.owner.expired())
                                return false;
                            vertexCacheBytes -= entry.second.allocation->bytes;
                            return true;
                        });
                        std::vector<std::pair<std::uint64_t, const void *>> order;
                        order.reserve(vertexCache.size());
                        for (const auto &[owner, cached]: vertexCache)
                            order.emplace_back(cached.used, owner);
                        std::ranges::sort(order);
                        for (const auto &[used, owner]: order) {
                            if (vertexCacheBytes + bytes <= cacheBudget / 4 * 3 && vertexCache.size() < 3072)
                                break;
                            const auto it = vertexCache.find(owner);
                            vertexCacheBytes -= it->second.allocation->bytes;
                            vertexCache.erase(it);
                        }
                    }
                    if (!vertexArena) {
                        vertexArena = std::make_shared<VertexArena>();
                        vertexArena->device = device;
                    }
                    std::lock_guard lock(vertexArena->mutex);
                    for (std::size_t index = 0; index < vertexArena->blocks.size(); ++index) {
                        auto &block = vertexArena->blocks[index];
                        for (auto it = block.free.begin(); it != block.free.end(); ++it)
                            if (it->second >= bytes) {
                                const auto [offset, size] = *it;
                                block.free.erase(it);
                                if (size > bytes)
                                    block.free.emplace(offset + bytes, size - bytes);
                                return std::make_shared<VertexAllocation>(vertexArena, index, offset, bytes, block.buffer);
                            }
                    }
                    if ((vertexArena->blocks.size() + 1) * blockBytes > arenaBudget)
                        return {};
                    VertexArena::Block block;
                    block.size = blockBytes;
                    block.buffer = createBuffer(
                            blockBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            block.memory, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                    block.free.emplace(bytes, blockBytes - bytes);
                    vertexArena->blocks.push_back(std::move(block));
                    return std::make_shared<VertexAllocation>(vertexArena, vertexArena->blocks.size() - 1, 0, bytes,
                                                              vertexArena->blocks.back().buffer);
                }
                struct Segment {
                        VkCommandPool pool{};
                        VkCommandBuffer command{};
                        std::shared_ptr<Context::BatchFence> fence;
                        std::vector<VkDescriptorPool> descriptorPools;
                        std::size_t descriptorPool{};
                        VkBuffer buffer{};
                        VkDeviceMemory memory{};
                        std::uint8_t *mapped{};
                        VkDeviceSize capacity{}, used{};
                        std::vector<std::shared_ptr<const void>> retained; // released once the fence completes
                        unsigned draws{};
                        bool recording{};
                };
                struct ScratchTexture;
                // An assembled copy about to be refreshed, and which of its layers stay as they are.
                struct AssembledBase {
                        std::shared_ptr<ScratchTexture> image;
                        std::vector<bool> kept;
                        bool keeps(std::size_t layer) const { return layer < kept.size() && kept[layer]; }
                };
                struct ScratchTexture {
                        std::uint64_t content{}, used{}; // times filled; assembledClock of its last use
                        VkDevice device{};
                        VkImage image{};
                        VkImageView view{};
                        VkDeviceMemory memory{};
                        ~ScratchTexture()
                        {
                            if (view)
                                vkDestroyImageView(device, view, nullptr);
                            if (image)
                                vkDestroyImage(device, image, nullptr);
                            if (memory)
                                vkFreeMemory(device, memory, nullptr);
                        }
                };
                struct FramebufferEntry {
                        std::weak_ptr<ColorImage> color, depth;
                        VkFramebuffer framebuffer{};
                        std::vector<std::weak_ptr<ColorImage>> fused;
                };

                Segment &open(VkDeviceSize need)
                {
                    if (segments[current].recording && segments[current].used + need <= segments[current].capacity)
                        return segments[current];
                    submit();
                    auto &segment = segments[current];
                    context.wait(segment.fence);
                    segment.fence.reset();
                    segment.retained.clear();
                    for (auto pool: segment.descriptorPools)
                        check(vkResetDescriptorPool(device, pool, 0), "reset direct descriptors");
                    segment.descriptorPool = 0;
                    if (!segment.pool) {
                        VkCommandPoolCreateInfo info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                        info.queueFamilyIndex = context.family;
                        check(vkCreateCommandPool(device, &info, nullptr, &segment.pool), "create direct command pool");
                        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                        allocate.commandPool = segment.pool;
                        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                        allocate.commandBufferCount = 1;
                        check(vkAllocateCommandBuffers(device, &allocate, &segment.command), "allocate direct commands");
                    } else
                        check(vkResetCommandPool(device, segment.pool, 0), "reset direct commands");
                    if (segment.capacity < need) {
                        destroyBuffer(segment.buffer, segment.memory);
                        segment.capacity = std::max<VkDeviceSize>(need, VkDeviceSize{32} << 20);
                        segment.buffer = createBuffer(segment.capacity,
                                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                                              VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                      segment.memory, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0);
                        void *mapped = nullptr;
                        check(vkMapMemory(device, segment.memory, 0, VK_WHOLE_SIZE, 0, &mapped), "map direct uploads");
                        segment.mapped = static_cast<std::uint8_t *>(mapped);
                    }
                    segment.used = 0;
                    segment.draws = 0;
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    check(vkBeginCommandBuffer(segment.command, &begin), "begin direct commands");
                    segment.recording = true;
                    return segment;
                }

                std::array<VkDescriptorSet, 2> allocateDescriptors(Segment &segment, const std::array<VkDescriptorSetLayout, 2> &layouts,
                                                                   unsigned count)
                {
                    for (;; ++segment.descriptorPool) {
                        if (segment.descriptorPool == segment.descriptorPools.size()) {
                            const VkDescriptorPoolSize sizes[]{{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 512},
                                                               {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2048}};
                            VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                            info.maxSets = 512;
                            info.poolSizeCount = 2;
                            info.pPoolSizes = sizes;
                            VkDescriptorPool pool{};
                            check(vkCreateDescriptorPool(device, &info, nullptr, &pool), "create direct descriptors");
                            segment.descriptorPools.push_back(pool);
                        }
                        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                        info.descriptorPool = segment.descriptorPools[segment.descriptorPool];
                        info.descriptorSetCount = count;
                        info.pSetLayouts = layouts.data();
                        std::array<VkDescriptorSet, 2> sets{};
                        const auto result = vkAllocateDescriptorSets(device, &info, sets.data());
                        if (result == VK_SUCCESS)
                            return sets;
                        if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)
                            check(result, "allocate direct descriptor");
                    }
                }

                VkDeviceMemory allocate(const VkMemoryRequirements &requirements, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred)
                {
                    VkPhysicalDeviceMemoryProperties properties{};
                    vkGetPhysicalDeviceMemoryProperties(context.physical, &properties);
                    for (unsigned pass = 0; pass < 2; ++pass) {
                        const auto flags = required | (pass ? 0 : preferred);
                        for (unsigned i = 0; i < properties.memoryTypeCount; ++i) {
                            if (!(requirements.memoryTypeBits & (1u << i)) || (properties.memoryTypes[i].propertyFlags & flags) != flags)
                                continue;
                            VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                            info.allocationSize = requirements.size;
                            info.memoryTypeIndex = i;
                            VkDeviceMemory memory{};
                            check(vkAllocateMemory(device, &info, nullptr, &memory), "allocate direct memory");
                            return memory;
                        }
                    }
                    throw std::runtime_error("No suitable Vulkan memory type");
                }
                VkMemoryPropertyFlags imagePlacement() const
                {
                    // Same placement policy as bundle images (see DrawResources::allocate).
                    static const int localImages = [] {
                        const auto *value = std::getenv("WEMU_NATIVE_DEVICE_LOCAL_IMAGES");
                        return value ? int(value[0] == '1') : -1;
                    }();
                    return localImages == 1 || (localImages < 0 && context.discrete) ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : 0;
                }
                VkBuffer createBuffer(VkDeviceSize bytes, VkBufferUsageFlags usage, VkDeviceMemory &memory, VkMemoryPropertyFlags required,
                                      VkMemoryPropertyFlags preferred)
                {
                    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                    info.size = bytes;
                    info.usage = usage;
                    VkBuffer buffer{};
                    check(vkCreateBuffer(device, &info, nullptr, &buffer), "create direct buffer");
                    VkMemoryRequirements requirements{};
                    vkGetBufferMemoryRequirements(device, buffer, &requirements);
                    try {
                        memory = allocate(requirements, required, preferred);
                        check(vkBindBufferMemory(device, buffer, memory, 0), "bind direct buffer");
                    } catch (...) {
                        vkDestroyBuffer(device, buffer, nullptr);
                        if (memory)
                            vkFreeMemory(device, memory, nullptr);
                        memory = {};
                        throw;
                    }
                    return buffer;
                }
                void destroyBuffer(VkBuffer &buffer, VkDeviceMemory &memory)
                {
                    if (buffer)
                        vkDestroyBuffer(device, buffer, nullptr);
                    if (memory)
                        vkFreeMemory(device, memory, nullptr);
                    buffer = {};
                    memory = {};
                }

                std::shared_ptr<ColorImage> createImage(unsigned width, unsigned height, VkFormat format, bool depthAspect)
                {
                    for (auto &entry: targetImages)
                        if (entry.image.use_count() == 1 && entry.image->width == width && entry.image->height == height &&
                            entry.image->format == format) {
                            std::atomic_thread_fence(std::memory_order_acquire); // after the last user, maybe on the record thread
                            // Segments retain every attachment until their completion fence has
                            // passed. Readback tickets and texture consumers also retain it, so an
                            // image owned only by this pool has no outstanding users.
                            entry.used = ++targetImageClock;
                            entry.image->initialized = false;
                            entry.image->direct = true;
                            entry.image->feedbackEpoch = 0;
                            ++entry.image->version;
                            ++reusedTargetImages;
                            return entry.image;
                        }
                    auto image = std::make_shared<ColorImage>();
                    image->context = contextOwner;
                    image->width = width;
                    image->height = height;
                    image->format = format;
                    image->direct = true;
                    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                    info.imageType = VK_IMAGE_TYPE_2D;
                    info.format = format;
                    info.extent = {width, height, 1};
                    info.mipLevels = info.arrayLayers = 1;
                    info.samples = VK_SAMPLE_COUNT_1_BIT;
                    info.tiling = VK_IMAGE_TILING_OPTIMAL;
                    info.usage = depthAspect ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                       VK_IMAGE_USAGE_TRANSFER_DST_BIT
                                             : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                       VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                    check(vkCreateImage(device, &info, nullptr, &image->image), "create direct image");
                    VkMemoryRequirements requirements{};
                    vkGetImageMemoryRequirements(device, image->image, &requirements);
                    image->memory = allocate(requirements, 0, imagePlacement());
                    check(vkBindImageMemory(device, image->image, image->memory, 0), "bind direct image");
                    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                    view.image = image->image;
                    view.viewType = VK_IMAGE_VIEW_TYPE_2D;
                    view.format = format;
                    view.subresourceRange = {depthAspect ? depthAspects(format) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
                    check(vkCreateImageView(device, &view, nullptr, &image->attachmentView), "create direct attachment view");
                    constexpr VkDeviceSize budget = VkDeviceSize{256} << 20;
                    if (requirements.size <= budget) {
                        while (targetImageBytes + requirements.size > budget) {
                            auto oldest = targetImages.end();
                            for (auto it = targetImages.begin(); it != targetImages.end(); ++it)
                                if (it->image.use_count() == 1 && (oldest == targetImages.end() || it->used < oldest->used))
                                    oldest = it;
                            if (oldest == targetImages.end())
                                break;
                            targetImageBytes -= oldest->bytes;
                            targetImages.erase(oldest);
                        }
                        if (targetImageBytes + requirements.size <= budget) {
                            targetImages.push_back({image, requirements.size, ++targetImageClock});
                            targetImageBytes += requirements.size;
                        }
                    }
                    return image;
                }
                void imageBarrier(VkCommandBuffer command, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to,
                                  unsigned levels = 1, unsigned layers = 1)
                {
                    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    barrier.image = image;
                    barrier.subresourceRange = {aspect, 0, levels, 0, layers};
                    barrier.oldLayout = from;
                    barrier.newLayout = to;
                    barrier.srcAccessMask = from == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT;
                    barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
                    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr,
                                         1, &barrier);
                }
                void copyImage(VkCommandBuffer command, const ColorImage &source, const ColorImage &destination, bool depthAspect)
                {
                    const VkImageAspectFlags aspects = depthAspect ? depthAspects(destination.format) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT);
                    imageBarrier(command, destination.image, aspects, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    std::array<VkImageCopy, 2> copies{};
                    copies[0].srcSubresource = copies[0].dstSubresource = {
                            depthAspect ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT), 0, 0, 1};
                    copies[0].extent = {std::min(source.width, destination.width), std::min(source.height, destination.height), 1};
                    unsigned count = 1;
                    if (depthAspect && stencilStorage(destination.format)) {
                        copies[1] = copies[0];
                        copies[1].srcSubresource.aspectMask = copies[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
                        count = 2;
                    }
                    vkCmdCopyImage(command, source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, destination.image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, copies.data());
                }
                void uploadImage(VkCommandBuffer command, const ColorImage &destination, VkBuffer buffer, VkDeviceSize offset, unsigned pitch,
                                 bool depthAspect)
                {
                    const VkImageAspectFlags aspect = depthAspect ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
                    imageBarrier(command, destination.image, depthAspect ? depthAspects(destination.format) : aspect, VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    VkBufferImageCopy copy{};
                    copy.bufferOffset = offset;
                    copy.bufferRowLength = pitch;
                    copy.imageSubresource = {aspect, 0, 0, 1};
                    copy.imageExtent = {destination.width, destination.height, 1};
                    vkCmdCopyBufferToImage(command, buffer, destination.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                }

                // A whole-target clear the replayer deferred, instead of uploading its CPU bytes.
                void clearImage(VkCommandBuffer command, const ColorImage &destination, const std::array<float, 4> &color)
                {
                    imageBarrier(command, destination.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    VkClearColorValue value{};
                    std::copy(color.begin(), color.end(), value.float32);
                    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    vkCmdClearColorImage(command, destination.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
                }

                // The depth counterpart of clearImage(): a stored (quantized) value, exact in D32.
                void clearDepthImage(VkCommandBuffer command, const ColorImage &destination, float depth)
                {
                    imageBarrier(command, destination.image, depthAspects(destination.format), VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                    const VkClearDepthStencilValue value{depth, 0};
                    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
                    vkCmdClearDepthStencilImage(command, destination.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
                }

                // Tightly packed texels (DrawResources::Texture::copyTo) into every level and layer.
                void uploadTexels(VkCommandBuffer command, const DrawResources::Texture &texture, VkImage image, VkBuffer buffer, VkDeviceSize offset,
                                  bool initial)
                {
                    const unsigned levels = unsigned(texture.mips.size() + 1);
                    const unsigned depth = texture.volume ? texture.layers : 1;
                    const unsigned layers = texture.volume ? 1 : texture.layers;
                    imageBarrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 initial ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 levels, layers);
                    std::vector<VkBufferImageCopy> copies;
                    for (unsigned level = 0; level < levels; ++level) {
                        VkBufferImageCopy copy{};
                        copy.bufferOffset = offset;
                        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, layers};
                        copy.imageExtent = {std::max(1u, texture.width >> level), std::max(1u, texture.height >> level), depth};
                        copies.push_back(copy);
                        // Block-compressed tails still occupy a complete 4x4 block.
                        const auto blockBytes = blockElementBytes(texture.format);
                        offset += blockBytes ? VkDeviceSize((copy.imageExtent.width + 3) / 4) * ((copy.imageExtent.height + 3) / 4) * blockBytes
                                             : VkDeviceSize(copy.imageExtent.width) * copy.imageExtent.height * depth * layers * imageElementBytes(texture.format);
                    }
                    vkCmdCopyBufferToImage(command, buffer, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, unsigned(copies.size()), copies.data());
                    imageBarrier(command, image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, levels, layers);
                }
                // Copies a resident image, or each layer (and level) of an array, into a sampled scratch
                // texture; depth goes through a device buffer to become the color texels of depthTexels(). Layers
                // without a resident image upload their CPU bytes through `upload`. Layers `base` already
                // holds are left alone.
                template<typename Upload>
                void copyRendered(VkCommandBuffer command, const DrawResources::Texture &texture, const ScratchTexture &scratch,
                                  const AssembledBase &base, Upload &&upload)
                {
                    const auto *set = texture.layerSet.get();
                    const unsigned levels = set ? texture.renderedLevels : 1u;
                    const unsigned layers = set ? unsigned(set->entries.size()) / levels : 1u;
                    imageBarrier(command, scratch.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                 base.image ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, layers);
                    for (unsigned entry = 0; entry < levels * layers; ++entry) {
                        if (base.keeps(entry))
                            continue;
                        const unsigned level = entry / layers, layer = entry % layers;
                        const unsigned width = std::max(1u, texture.width >> level), height = std::max(1u, texture.height >> level);
                        if (set && !set->entries[entry].image) {
                            const auto [buffer, offset] = upload(set->entries[entry].bytes);
                            VkBufferImageCopy copy{};
                            copy.bufferOffset = offset;
                            copy.bufferRowLength = unsigned(set->entries[entry].pitch / imageElementBytes(texture.format));
                            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
                            copy.imageExtent = {width, height, 1};
                            vkCmdCopyBufferToImage(command, buffer, scratch.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                            continue;
                        }
                        const auto &source = set ? *set->entries[entry].image : *texture.rendered;
                        if (nativeDepthFormat(source.format)) {
                            const VkDeviceSize bytes = VkDeviceSize(width) * height * sizeof(float);
                            if (scratchCapacity < bytes) {
                                destroyBuffer(scratchBuffer, scratchMemory);
                                scratchCapacity = std::max(bytes, VkDeviceSize{16} << 20);
                                scratchBuffer = createBuffer(scratchCapacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                             scratchMemory, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                            }
                            VkMemoryBarrier reuse{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                            reuse.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                            reuse.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
                            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &reuse, 0, nullptr, 0,
                                                 nullptr);
                            VkBufferImageCopy copy{};
                            copy.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
                            copy.imageExtent = {width, height, 1};
                            vkCmdCopyImageToBuffer(command, source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scratchBuffer, 1, &copy);
                            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &reuse, 0, nullptr, 0,
                                                 nullptr);
                            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
                            vkCmdCopyBufferToImage(command, scratchBuffer, scratch.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                        } else {
                            VkImageCopy copy{};
                            copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                            copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, layer, 1};
                            copy.extent = {width, height, 1};
                            vkCmdCopyImage(command, source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scratch.image,
                                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                        }
                    }
                    imageBarrier(command, scratch.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, levels, layers);
                }

                std::shared_ptr<CachedTexture> findSharedTexture(const DrawResources::Texture &texture)
                {
                    const auto key = texture.cacheKey();
                    if (auto found = context.textures.find(key.words()); found != context.textures.end() && found->second.value->ready) {
                        found->second.used = ++context.textureClock;
                        ++context.textureHits;
                        return found->second.value;
                    }
                    if (const auto retained = context.retainedTextures.find(key.words()); retained != context.retainedTextures.end())
                        if (auto value = retained->second.lock(); value && value->ready) {
                            ++context.textureHits;
                            return value;
                        }
                    return {};
                }
                template<typename Upload>
                std::shared_ptr<CachedTexture> createSharedTexture(const DrawResources::Texture &texture, Segment &segment, Upload &upload)
                {
                    auto key = texture.cacheKey();
                    if (const auto found = context.textures.find(key.words()); found != context.textures.end()) {
                        context.textureBytes -= found->second.bytes;
                        context.textures.erase(found);
                    }
                    const auto bytes = texture.bytes();
                    context.evictTextures(bytes);
                    auto result = std::make_shared<CachedTexture>();
                    result->device = device;
                    result->owner = texture.snapshotOwner;
                    auto ownedKey = key.owned();
                    result->key = ownedKey;
                    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                    info.imageType = texture.volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
                    info.flags = texture.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
                    info.format = texture.format;
                    info.extent = {texture.width, texture.height, texture.volume ? texture.layers : 1};
                    info.mipLevels = unsigned(texture.mips.size() + 1);
                    info.arrayLayers = texture.volume ? 1 : texture.layers;
                    info.samples = VK_SAMPLE_COUNT_1_BIT;
                    info.tiling = VK_IMAGE_TILING_OPTIMAL;
                    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                    check(vkCreateImage(device, &info, nullptr, &result->image), "create shared texture");
                    VkMemoryRequirements requirements{};
                    vkGetImageMemoryRequirements(device, result->image, &requirements);
                    result->imageMemory = allocate(requirements, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                    check(vkBindImageMemory(device, result->image, result->imageMemory, 0), "bind shared texture");
                    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                    view.image = result->image;
                    view.viewType = texture.cube     ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                                    : texture.volume ? VK_IMAGE_VIEW_TYPE_3D
                                    : texture.array  ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                     : VK_IMAGE_VIEW_TYPE_2D;
                    view.format = info.format;
                    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, info.mipLevels, 0, info.arrayLayers};
                    view.components = texture.components;
                    check(vkCreateImageView(device, &view, nullptr, &result->view), "create shared texture view");
                    const auto offset = upload(nullptr, 0, bytes);
                    texture.copyTo(segment.mapped + offset);
                    uploadTexels(segment.command, texture, result->image, segment.buffer, offset, true);
                    // Bundles close the open segment before recording, so the upload is already queued
                    // ahead of any other consumer.
                    result->ready = true;
                    result->bytes = bytes; // no staging copy is kept
                    result->usage = context.textureMemory;
                    result->usage->bytes.fetch_add(result->bytes, std::memory_order_relaxed);
                    context.admitTexture(std::move(ownedKey), result);
                    return result;
                }

                static unsigned viewKind(const DrawResources::Texture &texture)
                {
                    return unsigned(texture.array) | unsigned(texture.volume) << 1 | unsigned(texture.cube) << 2 | texture.renderedLevels << 3;
                }
                static LayerSet::Assembled *assembledView(const DrawResources::Texture &texture)
                {
                    const auto &c = texture.components;
                    for (auto &view: texture.layerSet->assembled)
                        if (view.view == viewKind(texture) && view.components.r == c.r && view.components.g == c.g && view.components.b == c.b &&
                            view.components.a == c.a)
                            return &view;
                    return nullptr;
                }
                // The assembled copy of these image versions, when one is still valid.
                std::shared_ptr<ScratchTexture> findAssembled(const DrawResources::Texture &texture)
                {
                    // Draws sharing a layer set find its copy without comparing every layer again.
                    if (const auto *view = texture.layerSet ? assembledView(texture) : nullptr)
                        if (auto image = std::static_pointer_cast<ScratchTexture>(view->image.lock()); image && image->content == view->content) {
                            image->used = ++assembledClock;
                            return image;
                        }
                    const auto found = assembledTextures.find(assembledKey(texture));
                    if (found == assembledTextures.end() ||
                        std::ranges::any_of(found->second.sources, [](const auto &source) { return source.expired(); }))
                        return {};
                    found->second.image->used = ++assembledClock;
                    if (texture.layerSet)
                        linkAssembled(texture, found->second.image);
                    return found->second.image;
                }
                static void linkAssembled(const DrawResources::Texture &texture, const std::shared_ptr<ScratchTexture> &image)
                {
                    auto *view = assembledView(texture);
                    if (!view)
                        view = &texture.layerSet->assembled.emplace_back(LayerSet::Assembled{texture.components, viewKind(texture), {}, 0});
                    view->image = image;
                    view->content = image->content;
                }
                void rememberAssembled(const DrawResources::Texture &texture, const std::shared_ptr<ScratchTexture> &image)
                {
                    if (assembledTextures.size() >= 64)
                        assembledTextures.erase(
                                std::ranges::min_element(assembledTextures, {}, [](const auto &entry) { return entry.second.image->used; }));
                    auto &entry = assembledTextures[assembledKey(texture)];
                    entry.sources.clear();
                    if (texture.layerSet)
                        for (const auto &layer: texture.layerSet->entries)
                            entry.sources.push_back(layer.owner);
                    else
                        entry.sources.push_back(texture.rendered);
                    entry.image = image;
                    image->used = ++assembledClock;
                    if (texture.layerSet)
                        linkAssembled(texture, image);
                }
                // Takes over the cached copy of an array most of whose layers kept their versions, to
                // refresh only the others: earlier draws sampled it before the barrier of that copy.
                // `inUse` lists the copies this draw samples unchanged.
                AssembledBase takeAssembledBase(const DrawResources::Texture &texture, std::span<const std::shared_ptr<ScratchTexture>> inUse)
                {
                    const auto key = assembledKey(texture);
                    const auto count = texture.layerSet->entries.size();
                    if (count < 2)
                        return {};
                    auto best = assembledTextures.end();
                    std::size_t bestKept = 0;
                    std::vector<bool> kept(count), bestKeeps;
                    for (auto it = assembledTextures.begin(); it != assembledTextures.end(); ++it) {
                        const auto &[words, entry] = *it;
                        if (words.size() != key.size() || entry.sources.size() != count ||
                            !std::equal(words.begin(), words.begin() + kAssembledShapeWords, key.begin()) ||
                            std::ranges::find(inUse, entry.image) != inUse.end())
                            continue;
                        std::size_t same = 0;
                        for (std::size_t layer = 0; layer < count; ++layer) {
                            const auto word = kAssembledShapeWords + std::ptrdiff_t(layer) * 2;
                            kept[layer] =
                                    std::equal(words.begin() + word, words.begin() + word + 2, key.begin() + word) && !entry.sources[layer].expired();
                            same += kept[layer];
                        }
                        if (same > bestKept) {
                            best = it;
                            bestKept = same;
                            bestKeeps = kept;
                        }
                    }
                    // Unrelated arrays may share a few layers: those keep their own copies.
                    if (bestKept * 2 < count)
                        return {};
                    AssembledBase base{std::move(best->second.image), std::move(bestKeeps)};
                    assembledTextures.erase(best);
                    ++context.assembledTextureRefreshes;
                    return base;
                }
                // Shape, then the address and version of each source: images, or the immutable
                // readbacks of CPU layers.
                static constexpr std::ptrdiff_t kAssembledShapeWords = 8;
                static std::vector<std::uint64_t> assembledKey(const DrawResources::Texture &texture)
                {
                    std::vector<std::uint64_t> key{texture.width,
                                                   texture.height,
                                                   texture.layers,
                                                   unsigned(texture.format),
                                                   texture.levelCount(),
                                                   texture.renderedLevels,
                                                   unsigned(texture.array) | unsigned(texture.volume) << 1 | unsigned(texture.cube) << 2,
                                                   unsigned(texture.components.r) | unsigned(texture.components.g) << 8 |
                                                           unsigned(texture.components.b) << 16 | std::uint64_t(texture.components.a) << 24};
                    if (const auto *set = texture.layerSet.get())
                        for (const auto &layer: set->entries)
                            key.insert(key.end(), {reinterpret_cast<std::uintptr_t>(layer.owner.get()), layer.version});
                    else
                        key.insert(key.end(), {reinterpret_cast<std::uintptr_t>(texture.rendered.get()), texture.renderedVersion});
                    return key;
                }

                std::shared_ptr<ScratchTexture> scratchTexture(const DrawResources::Texture &texture)
                {
                    const std::array<std::uint64_t, 10> key{texture.width,
                                                            texture.height,
                                                            texture.layers,
                                                            unsigned(texture.format),
                                                            texture.levelCount(),
                                                            unsigned(texture.array) | unsigned(texture.volume) << 1 | unsigned(texture.cube) << 2,
                                                            unsigned(texture.components.r),
                                                            unsigned(texture.components.g),
                                                            unsigned(texture.components.b),
                                                            unsigned(texture.components.a)};
                    auto &pool = scratchTextures[key];
                    // Retained by in-flight segments until their fences complete.
                    for (const auto &entry: pool)
                        if (entry.use_count() == 1)
                            return entry;
                    auto result = std::make_shared<ScratchTexture>();
                    result->device = device;
                    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                    info.imageType = texture.volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
                    info.flags = texture.cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
                    info.format = texture.format;
                    info.extent = {texture.width, texture.height, texture.volume ? texture.layers : 1};
                    info.mipLevels = texture.levelCount();
                    info.arrayLayers = texture.volume ? 1 : texture.layers;
                    info.samples = VK_SAMPLE_COUNT_1_BIT;
                    info.tiling = VK_IMAGE_TILING_OPTIMAL;
                    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                    check(vkCreateImage(device, &info, nullptr, &result->image), "create scratch texture");
                    VkMemoryRequirements requirements{};
                    vkGetImageMemoryRequirements(device, result->image, &requirements);
                    result->memory = allocate(requirements, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                    check(vkBindImageMemory(device, result->image, result->memory, 0), "bind scratch texture");
                    VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
                    view.image = result->image;
                    view.viewType = texture.cube     ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                                    : texture.volume ? VK_IMAGE_VIEW_TYPE_3D
                                    : texture.array  ? VK_IMAGE_VIEW_TYPE_2D_ARRAY
                                                     : VK_IMAGE_VIEW_TYPE_2D;
                    view.format = info.format;
                    view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, info.mipLevels, 0, info.arrayLayers};
                    view.components = texture.components;
                    check(vkCreateImageView(device, &view, nullptr, &result->view), "create scratch texture view");
                    if (pool.size() >= 16)
                        std::erase_if(pool, [](const auto &entry) { return entry.use_count() == 1; });
                    pool.push_back(result);
                    return result;
                }

                VkSampler sampler(const DrawResources::Texture &texture)
                {
                    const std::array<std::uint32_t, 10> key{unsigned(texture.filter),
                                                            unsigned(texture.minFilter),
                                                            unsigned(texture.mipFilter),
                                                            std::bit_cast<std::uint32_t>(texture.minLod),
                                                            std::bit_cast<std::uint32_t>(texture.maxLod),
                                                            std::bit_cast<std::uint32_t>(texture.lodBias),
                                                            unsigned(texture.addressU),
                                                            unsigned(texture.addressV),
                                                            unsigned(texture.addressW),
                                                            unsigned(texture.borderColor)};
                    if (const auto found = samplers.find(key); found != samplers.end())
                        return found->second;
                    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
                    info.magFilter = texture.filter;
                    info.minFilter = texture.minFilter;
                    info.mipmapMode = texture.mipFilter;
                    info.minLod = texture.minLod;
                    info.maxLod = texture.maxLod;
                    info.mipLodBias = texture.lodBias;
                    info.addressModeU = texture.addressU;
                    info.addressModeV = texture.addressV;
                    info.addressModeW = texture.addressW;
                    info.borderColor = texture.borderColor;
                    VkSampler created{};
                    check(vkCreateSampler(device, &info, nullptr, &created), "create direct sampler");
                    return samplers.emplace(key, created).first->second;
                }

                VkRenderPass renderPass(const std::vector<VkFormat> &colorFormats, VkFormat depthFormat)
                {
                    // The replay thread asks for passes of pipelines it prefetches while the record thread records.
                    std::lock_guard lock(passMutex);
                    const auto key = std::make_pair(colorFormats, depthFormat);
                    if (const auto found = passes.find(key); found != passes.end())
                        return found->second;
                    // Matches the bundle passes' attachment formats (render-pass compatibility), but
                    // always loads: images are rendered in place and stay TRANSFER_SRC between draws.
                    std::vector<VkAttachmentDescription> attachments;
                    std::vector<VkAttachmentReference> colorReferences;
                    VkAttachmentReference depthReference{0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
                    VkAttachmentDescription attachment{};
                    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
                    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
                    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                    attachment.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                    for (const auto colorFormat: colorFormats) {
                        colorReferences.push_back({unsigned(attachments.size()), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
                        attachment.format = colorFormat;
                        attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                        attachments.push_back(attachment);
                    }
                    if (depthFormat != VK_FORMAT_UNDEFINED) {
                        depthReference.attachment = unsigned(attachments.size());
                        if (stencilStorage(depthFormat)) {
                            attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                            attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
                        }
                        attachment.format = depthFormat;
                        attachment.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                        attachments.push_back(attachment);
                    }
                    VkSubpassDescription subpass{};
                    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
                    subpass.colorAttachmentCount = unsigned(colorReferences.size());
                    subpass.pColorAttachments = colorReferences.data();
                    subpass.pDepthStencilAttachment = depthFormat != VK_FORMAT_UNDEFINED ? &depthReference : nullptr;
                    VkSubpassDependency dependency{};
                    dependency.srcSubpass = 0;
                    dependency.dstSubpass = VK_SUBPASS_EXTERNAL;
                    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                              VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
                    dependency.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
                    dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                    dependency.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
                    info.attachmentCount = unsigned(attachments.size());
                    info.pAttachments = attachments.data();
                    info.subpassCount = 1;
                    info.pSubpasses = &subpass;
                    info.dependencyCount = 1;
                    info.pDependencies = &dependency;
                    VkRenderPass pass{};
                    check(vkCreateRenderPass(device, &info, nullptr, &pass), "create direct render pass");
                    return passes.emplace(key, pass).first->second;
                }

                VkFramebuffer framebuffer(VkRenderPass pass, std::span<const Context::FusedTarget> fused, const std::shared_ptr<ColorImage> &color,
                                          const std::shared_ptr<ColorImage> &depth, VkExtent2D extent)
                {
                    std::vector<VkImageView> views;
                    for (const auto &target: fused)
                        views.push_back(target.color->attachmentView);
                    if (color)
                        views.push_back(color->attachmentView);
                    if (depth)
                        views.push_back(depth->attachmentView);
                    const std::tuple key{pass, views, extent.width, extent.height};
                    if (const auto found = framebuffers.find(key); found != framebuffers.end()) {
                        // Views of released images can be recycled with the same handle.
                        if (found->second.color.lock() == color && found->second.depth.lock() == depth &&
                            std::ranges::equal(found->second.fused, fused, [](const auto &a, const auto &b) { return a.lock() == b.color; }))
                            return found->second.framebuffer;
                        vkDestroyFramebuffer(device, found->second.framebuffer, nullptr);
                        framebuffers.erase(found);
                    }
                    if (framebuffers.size() >= framebufferPurgeAt) {
                        // In-flight segments retain their images, so a framebuffer whose images are
                        // released is idle.
                        std::erase_if(framebuffers, [&](const auto &entry) {
                            if (!entry.second.color.expired() || !entry.second.depth.expired() ||
                                std::ranges::any_of(entry.second.fused, [](const auto &image) { return !image.expired(); }))
                                return false;
                            vkDestroyFramebuffer(device, entry.second.framebuffer, nullptr);
                            return true;
                        });
                        // A MK8 race keeps more than 1024 attachments alive: scanning them again at
                        // every new framebuffer cost 5% of the replay thread. Wait for the map to double.
                        framebufferPurgeAt = std::max<std::size_t>(1024, framebuffers.size() * 2);
                    }
                    VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
                    info.renderPass = pass;
                    info.attachmentCount = unsigned(views.size());
                    info.pAttachments = views.data();
                    info.width = extent.width;
                    info.height = extent.height;
                    info.layers = 1;
                    VkFramebuffer created{};
                    check(vkCreateFramebuffer(device, &info, nullptr, &created), "create direct framebuffer");
                    std::vector<std::weak_ptr<ColorImage>> images;
                    for (const auto &target: fused)
                        images.push_back(target.color);
                    framebuffers.emplace(key, FramebufferEntry{color, depth, created, std::move(images)});
                    return created;
                }

                std::shared_ptr<const std::vector<std::uint8_t>> depthPadding(const RasterDraw::Depth &depth) const
                {
                    if (depth.rendered)
                        if (const auto native = std::dynamic_pointer_cast<const NativeImage>(depth.rendered->image());
                            native && native->storage->format == directDepthFormat(depth.format))
                            return native->padding;
                    if (depth.pitch == depth.width)
                        return {};
                    const auto rowBytes = std::size_t(depth.pitch - depth.width) * sizeof(float);
                    auto padding = std::make_shared<std::vector<std::uint8_t>>(rowBytes * depth.height);
                    for (unsigned y = 0; y < depth.height; ++y)
                        std::memcpy(padding->data() + y * rowBytes, depth.target.data() + std::size_t(y) * depth.pitch + depth.width, rowBytes);
                    return padding;
                }

                std::vector<std::uint8_t> read(const std::shared_ptr<ColorImage> &image, bool depthAspect, unsigned width, unsigned height,
                                               unsigned pitch, const std::shared_ptr<const std::vector<std::uint8_t>> &padding,
                                               bool stencilAspect = false)
                {
                    Profile::Scope reading(Profile::Stage::Readback);
                    flushHeld();
                    // The image's draws are recorded once the queue has run up to them.
                    if (recorder)
                        drainRecorder();
                    submit();
                    const bool depth16 = image->format == VK_FORMAT_D16_UNORM;
                    const auto elementBytes = stencilAspect ? 1 : depth16 ? 2 : depthAspect ? sizeof(float) : imageElementBytes(image->format);
                    const VkDeviceSize bytes = VkDeviceSize(pitch) * height * elementBytes;
                    prepareReadback(bytes);
                    VkBufferImageCopy copy{};
                    copy.bufferRowLength = pitch;
                    copy.imageSubresource = {VkImageAspectFlags(stencilAspect ? VK_IMAGE_ASPECT_STENCIL_BIT
                                                                : depthAspect ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                              : VK_IMAGE_ASPECT_COLOR_BIT),
                                             0, 0, 1};
                    copy.imageExtent = {width, height, 1};
                    vkCmdCopyImageToBuffer(readbackCommand, image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackBuffer, 1, &copy);
                    finishReadback();
                    // Appended row by row: zero-filling the whole target first cost as much as the copy.
                    std::vector<std::uint8_t> result;
                    if (depth16) {
                        const auto paddingFloats = std::size_t(pitch - width) * sizeof(float);
                        result.reserve(std::size_t(pitch) * height * sizeof(float));
                        for (unsigned y = 0; y < height; ++y) {
                            unpackDepth16(readbackMapped + std::size_t(y) * pitch * 2, width, result);
                            if (padding && paddingFloats)
                                result.insert(result.end(), padding->data() + y * paddingFloats, padding->data() + (y + 1) * paddingFloats);
                            else
                                result.resize(result.size() + paddingFloats);
                        }
                        return result;
                    }
                    result.reserve(bytes);
                    const auto rowBytes = std::size_t(pitch) * elementBytes, pixelBytes = std::size_t(width) * elementBytes;
                    const auto paddingBytes = rowBytes - pixelBytes;
                    if (!paddingBytes)
                        result.assign(readbackMapped, readbackMapped + bytes);
                    for (unsigned y = 0; paddingBytes && y < height; ++y) {
                        result.insert(result.end(), readbackMapped + y * rowBytes, readbackMapped + y * rowBytes + pixelBytes);
                        if (padding)
                            result.insert(result.end(), padding->data() + y * paddingBytes, padding->data() + (y + 1) * paddingBytes);
                        else
                            result.resize(result.size() + paddingBytes);
                    }
                    return result;
                }

                // The TV image as the scan-out engine sends it: rows without padding, the RGB bytes
                // mapped through `rgbTable` (the replayer's sRGB encoding) by a compute pass that
                // writes the readback buffer directly, so no CPU pass touches the pixels.
                std::vector<std::uint8_t> readScanOut(const std::shared_ptr<ColorImage> &image, unsigned width, unsigned height,
                                                      const std::array<std::uint8_t, 256> *rgbTable)
                {
                    Profile::Scope reading(Profile::Stage::Readback);
                    flushHeld();
                    if (recorder)
                        drainRecorder();
                    submit();
                    const VkDeviceSize bytes = VkDeviceSize(width) * height * 4;
                    prepareReadback(bytes);
                    if (!rgbTable) {
                        VkBufferImageCopy copy{};
                        copy.bufferRowLength = width;
                        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        copy.imageExtent = {width, height, 1};
                        vkCmdCopyImageToBuffer(readbackCommand, image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readbackBuffer, 1, &copy);
                        finishReadback(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                        return {readbackMapped, readbackMapped + bytes};
                    }
                    initializeScanEncoder(*rgbTable);
                    VkDescriptorImageInfo source{VK_NULL_HANDLE, image->samplingView({}), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    VkDescriptorBufferInfo target{readbackBuffer, 0, bytes};
                    std::array<VkWriteDescriptorSet, 2> writes{};
                    for (unsigned i = 0; i < writes.size(); ++i) {
                        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                        writes[i].dstSet = scanEncoderSet;
                        writes[i].dstBinding = i;
                        writes[i].descriptorCount = 1;
                    }
                    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                    writes[0].pImageInfo = &source;
                    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    writes[1].pBufferInfo = &target;
                    vkUpdateDescriptorSets(device, unsigned(writes.size()), writes.data(), 0, nullptr);
                    // Rendered targets rest in TRANSFER_SRC_OPTIMAL between draws.
                    const auto layout = [&](VkImageLayout from, VkImageLayout to, VkPipelineStageFlags srcStage, VkAccessFlags srcAccess,
                                            VkPipelineStageFlags dstStage, VkAccessFlags dstAccess) {
                        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                        barrier.oldLayout = from;
                        barrier.newLayout = to;
                        barrier.srcAccessMask = srcAccess;
                        barrier.dstAccessMask = dstAccess;
                        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        barrier.image = image->image;
                        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        vkCmdPipelineBarrier(readbackCommand, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
                    };
                    layout(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                           VK_ACCESS_SHADER_READ_BIT);
                    vkCmdBindPipeline(readbackCommand, VK_PIPELINE_BIND_POINT_COMPUTE, scanEncoderPipeline);
                    vkCmdBindDescriptorSets(readbackCommand, VK_PIPELINE_BIND_POINT_COMPUTE, scanEncoderLayout, 0, 1, &scanEncoderSet, 0, nullptr);
                    const std::array<std::uint32_t, 2> extent{width, height};
                    vkCmdPushConstants(readbackCommand, scanEncoderLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(extent), extent.data());
                    vkCmdDispatch(readbackCommand, (width + 15) / 16, (height + 15) / 16, 1);
                    layout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT);
                    finishReadback(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
                    return {readbackMapped, readbackMapped + bytes};
                }

                void initializeScanEncoder(const std::array<std::uint8_t, 256> &table)
                {
                    if (scanEncoderPipeline && table == scanEncoderTable)
                        return;
                    if (scanEncoderPipeline) {
                        vkDestroyPipeline(device, scanEncoderPipeline, nullptr);
                        scanEncoderPipeline = VK_NULL_HANDLE;
                    }
                    if (!scanEncoderLayout) {
                        const std::array<VkDescriptorSetLayoutBinding, 2> bindings{
                                VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
                        VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
                        setInfo.bindingCount = unsigned(bindings.size());
                        setInfo.pBindings = bindings.data();
                        check(vkCreateDescriptorSetLayout(device, &setInfo, nullptr, &scanEncoderSetLayout), "create scan encoder descriptors");
                        const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, 8};
                        VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
                        layoutInfo.setLayoutCount = 1;
                        layoutInfo.pSetLayouts = &scanEncoderSetLayout;
                        layoutInfo.pushConstantRangeCount = 1;
                        layoutInfo.pPushConstantRanges = &range;
                        check(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &scanEncoderLayout), "create scan encoder layout");
                        const std::array<VkDescriptorPoolSize, 2> sizes{VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1},
                                                                        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
                        VkDescriptorPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                        poolInfo.maxSets = 1;
                        poolInfo.poolSizeCount = unsigned(sizes.size());
                        poolInfo.pPoolSizes = sizes.data();
                        check(vkCreateDescriptorPool(device, &poolInfo, nullptr, &scanEncoderPool), "create scan encoder pool");
                        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                        allocate.descriptorPool = scanEncoderPool;
                        allocate.descriptorSetCount = 1;
                        allocate.pSetLayouts = &scanEncoderSetLayout;
                        check(vkAllocateDescriptorSets(device, &allocate, &scanEncoderSet), "allocate scan encoder descriptor");
                    }
                    // The table is part of the shader: four bytes per word, exactly the replayer's values.
                    std::string words;
                    for (unsigned i = 0; i < 256; i += 4)
                        words += std::format("{}{}u", i ? "," : "",
                                             unsigned(table[i]) | unsigned(table[i + 1]) << 8 | unsigned(table[i + 2]) << 16 |
                                                     unsigned(table[i + 3]) << 24);
                    SpirvCompiler compiler;
                    const auto module = compiler.compile(ShaderStage::Compute, std::format(R"(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(local_size_x=16,local_size_y=16) in;
layout(set=0,binding=0) uniform texture2D source;
layout(set=0,binding=1,std430) writeonly buffer Pixels {{ uint values[]; }} pixels;
layout(push_constant) uniform Extent {{ uint width; uint height; }} extent;
const uint table[64]=uint[64]({});
uint encode(uint value) {{ return (table[value>>2]>>((value&3u)*8u))&255u; }}
void main() {{
    uvec2 p=gl_GlobalInvocationID.xy;
    if(p.x>=extent.width||p.y>=extent.height) return;
    uvec4 v=uvec4(round(clamp(texelFetch(source,ivec2(p),0),0.0,1.0)*255.0));
    pixels.values[p.y*extent.width+p.x]=encode(v.r)|encode(v.g)<<8|encode(v.b)<<16|v.a<<24;
}}
)",
                                                                                           words));
                    if (!*module)
                        throw std::runtime_error(module->error);
                    VkShaderModuleCreateInfo shaderInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                    shaderInfo.codeSize = module->words.size() * sizeof(std::uint32_t);
                    shaderInfo.pCode = module->words.data();
                    VkShaderModule shader{};
                    check(vkCreateShaderModule(device, &shaderInfo, nullptr, &shader), "create scan encoder shader");
                    VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
                    pipelineInfo.layout = scanEncoderLayout;
                    pipelineInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                    pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
                    pipelineInfo.stage.module = shader;
                    pipelineInfo.stage.pName = "main";
                    const auto created = vkCreateComputePipelines(device, context.pipelineCache, 1, &pipelineInfo, nullptr, &scanEncoderPipeline);
                    vkDestroyShaderModule(device, shader, nullptr);
                    check(created, "create scan encoder pipeline");
                    scanEncoderTable = table;
                }

                // Room for `bytes` in the readback buffer, and its command buffer recording.
                void prepareReadback(VkDeviceSize bytes)
                {
                    context.wait(readbackFence);
                    if (readbackCapacity < bytes) {
                        destroyBuffer(readbackBuffer, readbackMemory);
                        readbackCapacity = bytes;
                        readbackBuffer = createBuffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, readbackMemory,
                                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                                      VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
                        void *mapped = nullptr;
                        check(vkMapMemory(device, readbackMemory, 0, VK_WHOLE_SIZE, 0, &mapped), "map direct readback");
                        readbackMapped = static_cast<const std::uint8_t *>(mapped);
                    }
                    if (!readbackPool) {
                        VkCommandPoolCreateInfo info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
                        info.queueFamilyIndex = context.family;
                        check(vkCreateCommandPool(device, &info, nullptr, &readbackPool), "create direct readback pool");
                        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
                        allocate.commandPool = readbackPool;
                        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                        allocate.commandBufferCount = 1;
                        check(vkAllocateCommandBuffers(device, &allocate, &readbackCommand), "allocate direct readback");
                    } else
                        check(vkResetCommandPool(device, readbackPool, 0), "reset direct readback pool");
                    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    check(vkBeginCommandBuffer(readbackCommand, &begin), "begin direct readback");
                }

                // Makes the recorded copy visible to the host and waits for it.
                void finishReadback(VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT, VkAccessFlags access = VK_ACCESS_TRANSFER_WRITE_BIT)
                {
                    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    barrier.srcAccessMask = access;
                    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                    vkCmdPipelineBarrier(readbackCommand, stage, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
                    check(vkEndCommandBuffer(readbackCommand), "end direct readback");
                    readbackFence = context.enqueue(readbackCommand);
                    context.wait(readbackFence);
                    ++context.readbackTransfers;
                }

                std::shared_ptr<Context> contextOwner;
                Context &context;
                VkDevice device{};
                VkDeviceSize alignment{256};
                unsigned drawsPerSegment{48};
                std::array<Segment, 4> segments;
                // The render pass the last draw left open in the current segment. Its images are
                // retained by that segment, so their addresses identify them.
                struct OpenPass {
                        const ColorImage *depth{};
                        VkExtent2D extent{};
                        std::vector<const ColorImage *> colors; // by output location
                        std::vector<VkFormat> formats;
                        // Attachments of earlier draws read by this pass, in SHADER_READ_ONLY until it ends.
                        std::vector<std::shared_ptr<ColorImage>> sampled;
                };
                std::optional<OpenPass> openPass;
                std::uint64_t mergedDraws{};
                void endPass(VkCommandBuffer command)
                {
                    if (!openPass)
                        return;
                    vkCmdEndRenderPass(command);
                    for (const auto &image: openPass->sampled)
                        imageBarrier(command, image->image,
                                     nativeDepthFormat(image->format) ? depthAspects(image->format) : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT),
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                    openPass.reset();
                }
                std::size_t current{};
                std::uint64_t renderedDraws{};
                struct TargetImage {
                        std::shared_ptr<ColorImage> image;
                        VkDeviceSize bytes{};
                        std::uint64_t used{};
                };
                std::vector<TargetImage> targetImages;
                VkDeviceSize targetImageBytes{};
                std::uint64_t targetImageClock{}, reusedTargetImages{};
                std::vector<std::shared_ptr<StageSlot>> stageSlots;
                VkCommandPool readbackPool{};
                VkCommandBuffer readbackCommand{};
                std::shared_ptr<Context::BatchFence> readbackFence;
                VkBuffer readbackBuffer{};
                VkDeviceMemory readbackMemory{};
                VkDeviceSize readbackCapacity{};
                const std::uint8_t *readbackMapped{};
                VkBuffer scratchBuffer{};
                VkDeviceMemory scratchMemory{};
                VkDeviceSize scratchCapacity{};
                std::map<std::array<std::uint32_t, 10>, VkSampler> samplers;
                std::map<std::pair<std::vector<VkFormat>, VkFormat>, VkRenderPass> passes;
                std::mutex passMutex;
                // Scan-out encoder (readScanOut): compute pipeline with the encoding table built in.
                VkDescriptorSetLayout scanEncoderSetLayout{};
                VkPipelineLayout scanEncoderLayout{};
                VkPipeline scanEncoderPipeline{};
                VkDescriptorPool scanEncoderPool{};
                VkDescriptorSet scanEncoderSet{};
                std::array<std::uint8_t, 256> scanEncoderTable{};
                std::map<std::tuple<VkRenderPass, std::vector<VkImageView>, unsigned, unsigned>, FramebufferEntry> framebuffers;
                std::size_t framebufferPurgeAt{1024};
                std::map<std::array<std::uint64_t, 10>, std::vector<std::shared_ptr<ScratchTexture>>> scratchTextures;
                struct AssembledTexture {
                        std::vector<std::weak_ptr<const void>> sources; // as in the key; expired: addresses may be reused
                        std::shared_ptr<ScratchTexture> image;
                };
                std::unordered_map<std::vector<std::uint64_t>, AssembledTexture, KeyWordsHash> assembledTextures;
                std::uint64_t assembledClock{};
                std::shared_ptr<VertexArena> vertexArena;
                std::unordered_map<const void *, CachedVertices> vertexCache;
                VkDeviceSize vertexCacheBytes{};
                std::uint64_t vertexClock{};
        };
    } // namespace

    namespace {
        std::vector<std::uint8_t> NativeImage::read() const
        {
            if (!renderer)
                return RasterImage::read();
            return renderer->read(storage, aspect != Aspect::Color, storage->width, storage->height, pitch, padding, aspect == Aspect::Stencil);
        }
        std::shared_ptr<StagedReadback> NativeImage::stage(bool encodeSrgb) const
        {
            if (!renderer || aspect == Aspect::Stencil)
                return nullptr;
            const bool depth = aspect == Aspect::Depth;
            return renderer->stage(storage, storage->width, storage->height, pitch, encodeSrgb && !depth, depth);
        }
        std::vector<std::uint8_t> NativeImage::scanOut(const std::array<std::uint8_t, 256> *rgbTable) const
        {
            return renderer->readScanOut(storage, storage->width, storage->height, rgbTable);
        }

        // Gives a queued direct draw ownership of every input its recording reads (see QueuedDraw):
        // owners that keep borrowed bytes alive and immutable are retained, other bytes are copied.
        void keepInputs(QueuedDraw &queued, std::span<const RasterDraw::Texture> inputs, std::vector<DrawResources::Texture> textures)
        {
            if (!queued.draw)
                throw std::logic_error("queued direct draw without a draw");
            auto &draw = *queued.draw;
            const bool hasColor = !depthOnly(draw);
            if (hasColor && !queued.targetSource && !queued.overwriteTarget && !queued.targetClear)
                draw.target = queued.own(draw.target);
            const bool depthUpload = draw.depth.test && !queued.depthSource;
            if (depthUpload && !draw.depth.clear)
                draw.depth.target = queued.own(draw.depth.target);
            if (depthUpload && !draw.depth.stencil.clear)
                draw.depth.stencil.target = queued.own(draw.depth.stencil.target);
            // An attributes owner also owns the draw's indices.
            if (!draw.vertexStage.attributeStride || !draw.vertexStage.attributesOwner) {
                draw.vertexStage.attributes = queued.own(draw.vertexStage.attributes);
                draw.vertices = queued.own(draw.vertices);
                draw.indices = queued.own(draw.indices);
            }
            for (std::size_t i = 0; i < textures.size(); ++i) {
                auto &texture = textures[i];
                const auto &input = inputs[i];
                // Snapshot bytes belong to the input's owner, or to the readback tickets they were
                // resolved from; shared uploads are keyed by their address, so they are never copied.
                // Resident images and CPU layer versions are already held by the texture itself.
                bool owned = false;
                if (input.snapshotOwner) {
                    if (texture.snapshotOwner != input.snapshotOwner)
                        queued.owners.push_back(input.snapshotOwner);
                    owned = true;
                }
                if (input.rendered) {
                    if (!texture.rendered)
                        queued.owners.push_back(input.rendered);
                    owned = true;
                }
                if (!owned) {
                    texture.snapshot = queued.own(texture.snapshot);
                    for (auto &mip: texture.mips)
                        mip = queued.own(mip);
                }
            }
            queued.textures = std::move(textures);
            // Read through the copies above or the queued textures, never through these.
            draw.textures = {};
            draw.constants = {};
            draw.uniforms = {};
            draw.vertexStage.constants = {};
            draw.vertexStage.uniforms = {};
        }
    } // namespace

    struct VulkanRasterBackend::Impl {
            struct ResourceKey {
                    Context::PipelineKey pipeline;
                    unsigned width{}, height{}, pitch{}, vertexCapacity{}, indexCapacity{};
                    bool overwriteTarget{};
                    unsigned depthWidth{}, depthHeight{}, depthPitch{};
                    std::vector<std::uint32_t> textureShape;
                    unsigned chainSlot{};
                    bool sameDraw(const ResourceKey &other) const
                    {
                        return pipeline == other.pipeline && width == other.width && height == other.height && pitch == other.pitch &&
                               vertexCapacity == other.vertexCapacity && indexCapacity == other.indexCapacity &&
                               overwriteTarget == other.overwriteTarget && depthWidth == other.depthWidth && depthHeight == other.depthHeight &&
                               depthPitch == other.depthPitch && textureShape == other.textureShape;
                    }
                    auto operator<=>(const ResourceKey &) const = default;
            };
            SpirvCompiler compiler{SpirvCompiler::defaultCacheDirectory()}; // creates the directory `notes` writes to
            std::shared_ptr<RecipeNotes> notes = sessionExecutable().empty() ? nullptr : std::make_shared<RecipeNotes>(sessionExecutable());
            std::shared_ptr<Context> context;
            Context &readyContext()
            {
                if (!context) {
                    auto created = std::make_shared<Context>();
                    created->initialize();
                    created->notes = notes;
                    context = std::move(created);
                }
                return *context;
            }
            static std::string &sessionExecutable()
            {
                static std::string path;
                return path;
            }
            std::shared_ptr<DirectRenderer> direct; // destroyed before the context it shares
            // Records direct draws off the replay thread (WEMU_NATIVE_RECORD_THREAD=0 records inline).
            std::shared_ptr<RecordQueue> recorder;
            std::unique_ptr<StreamOutResources> streamOutput;
            // Compiled modules by lowered-source hash and source variant (see renderImpl).
            std::unordered_map<std::uint64_t, std::shared_ptr<const SpirvModule>> modules;
            struct ResourceEntry {
                    std::shared_ptr<DrawResources> value;
                    std::uint64_t bytes{}, used{};
            };
            std::map<ResourceKey, ResourceEntry> resources;
            std::uint64_t resourceClock{};
            std::uint64_t resourceHits{};
            std::uint64_t residentTargetCopies{};
            std::uint64_t retainedTargets{};
            std::uint64_t adoptedTargets{};
            std::uint64_t retainedTextures{};
            std::uint64_t retainedTextureBytes{};
            std::uint64_t cachedBytes{};
            std::string error;
            std::uint64_t completed{};
            bool retainTextures = true;
            bool lazyReadback = false;
            bool directDraws = true;
            ~Impl()
            {
                // Queued recordings use the renderer, context and caches below: record what is
                // batched, then stop. Later recordings (from tickets) run on their caller.
                if (recorder) {
                    if (direct) {
                        try {
                            direct->flushHeld();
                        } catch (...) {
                            // The draws left are dropped with the backend.
                        }
                        direct->handOverNoThrow();
                    }
                    recorder->settle();
                    recorder->stop();
                    if (direct)
                        direct->releaseDraws();
                }
            }
            // Statistics written while recording are read once the queued draws have run.
            void settle() const noexcept
            {
                if (!recorder)
                    return;
                if (direct)
                    direct->handOverNoThrow();
                recorder->settle();
            }
    };

    VulkanRasterBackend::VulkanRasterBackend(bool retainTextures, bool lazyReadback, bool directDraws) : m_impl(std::make_unique<Impl>())
    {
        m_impl->retainTextures = retainTextures;
        m_impl->lazyReadback = lazyReadback;
        m_impl->directDraws = directDraws;
    }
    VulkanRasterBackend::~VulkanRasterBackend() = default;
    void VulkanRasterBackend::recordRecipesOf(const std::string &executable) { Impl::sessionExecutable() = executable; }

    std::shared_ptr<RasterReadback> VulkanRasterBackend::residentTarget(std::span<const std::uint8_t> pixels, unsigned width, unsigned height,
                                                                        unsigned pitch, ColorFormat format, const ClearedImage *cleared)
    {
        // Before the first direct draw, there is nobody to record it.
        if (!m_impl->direct || !width || !height || pitch < width || pixels.size() != std::size_t(pitch) * height * colorElementBytes(format))
            return {};
        constexpr VkFormatFeatureFlags required =
                VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((m_impl->context->formatProperties(colorVkFormat(format)).optimalTilingFeatures & required) != required)
            return {};
        return m_impl->direct->createTarget(pixels, width, height, pitch, format, cleared ? std::optional(cleared->color) : std::nullopt);
    }
    std::vector<std::uint32_t> VulkanRasterBackend::plainState(unsigned attributes, unsigned targets)
    {
        Context::PipelineKey key;
        key.channelMask = targets ? 15 : 0;
        key.attributeStride = std::min(attributes, 16u);
        key.blend = blendKey({});
        RasterDraw::Depth depth;
        depth.test = depth.write = true;
        key.depth = depthKey(depth);
        for (unsigned i = 1; i < targets; ++i) {
            auto &target = key.fused.emplace_back();
            target[1] = 15;
            std::ranges::copy(key.blend, target.begin() + 2);
        }
        return key.stateWords();
    }
    VulkanRasterBackend::Prepared VulkanRasterBackend::prepare(const ShaderRecipes &recipes, std::size_t played, unsigned threads,
                                                               const std::function<bool(std::size_t, std::size_t)> &progress)
    {
        auto &context = m_impl->readyContext();
        if (!m_impl->direct)
            m_impl->direct = std::make_shared<DirectRenderer>(m_impl->context);
        if (!m_impl->streamOutput) {
            auto resources = std::make_unique<StreamOutResources>(m_impl->context);
            resources->initialize();
            m_impl->streamOutput = std::move(resources);
        }
        // Pipelines share shaders: the first thread that needs one lowers it, the others wait for it.
        struct Module {
                const ModuleRecipe *recipe{};
                std::once_flag once;
                std::shared_ptr<const SpirvModule> spirv; // null: this build does not translate it
                std::vector<std::uint32_t> bindings; // of its textures
                std::uint64_t source{}; // hash of its text
                std::atomic<std::size_t> uses{}; // pipelines left that need it
        };
        // Programs differing in unused words or registers give the same text. Without draw state worth
        // compiling, a pipeline whose two shaders are done already adds nothing, unless it prepares
        // the pair for every state.
        std::mutex sourceMutex;
        std::unordered_set<std::uint64_t> compiledSources;
        std::unordered_map<std::uint64_t, Module> modules;
        for (const auto &[name, recipe]: recipes.modules())
            modules[name].recipe = &recipe;
        for (const auto &pipeline: recipes.pipelines())
            for (const auto name: {pipeline.vertex, pipeline.fragment})
                if (const auto module = modules.find(name); module != modules.end())
                    ++module->second.uses;
        const auto moduleOf = [&](std::uint64_t name) -> const Module * {
            const auto found = modules.find(name);
            if (found == modules.end())
                return nullptr;
            auto &module = found->second;
            std::call_once(module.once, [&] {
                std::string patched;
                std::string_view source = assembledVertexSource;
                Latte::FragmentShader shader;
                if (module.recipe->lowering) {
                    shader = Latte::lowerAgain(*module.recipe->lowering);
                    if (!shader)
                        return;
                    for (const auto &texture: shader.textures)
                        module.bindings.push_back(texture.binding + (module.recipe->stage == ShaderStage::Vertex ? 17 : 0));
                    source = module.recipe->stage == ShaderStage::Fragment ? variantSource(shader, module.recipe->variant, patched)
                             : module.recipe->stage == ShaderStage::Vertex ? samplerSource(shader, patched)
                                                                           : std::string_view(shader.source);
                }
                if (source.empty())
                    return;
                module.source = hashBytes(source.data(), source.size(), std::uint64_t(module.recipe->stage));
                if (auto spirv = m_impl->compiler.compile(module.recipe->stage, source); *spirv)
                    module.spirv = std::move(spirv);
            });
            return module.spirv ? &module : nullptr;
        };
        const auto build = [&](const PipelineRecipe &recipe, bool keep) {
            const auto *vertex = moduleOf(recipe.vertex);
            if (!vertex)
                return false;
            if (vertex->recipe->stage == ShaderStage::Compute) {
                vkDestroyPipeline(context.device, m_impl->streamOutput->createPipeline(*vertex->spirv), nullptr);
                return true;
            }
            const auto *fragment = moduleOf(recipe.fragment);
            auto key = Context::PipelineKey::fromStateWords(recipe.state);
            if (!fragment || !key)
                return false;
            {
                const std::lock_guard lock(sourceMutex);
                const std::uint64_t pair[]{vertex->source, fragment->source};
                bool useful = compiledSources.insert(pair[0]).second;
                useful |= compiledSources.insert(pair[1]).second;
                if (MetalPipelines::enabled())
                    useful = compiledSources.insert(hashBytes(pair, sizeof(pair))).second;
                if (!keep && !useful)
                    return true;
            }
            key->vertex = vertex->spirv->id;
            key->fragment = fragment->spirv->id;
            // The recipe may come from a build that translated these shaders with other textures.
            auto bindings = fragment->bindings;
            bindings.insert(bindings.end(), vertex->bindings.begin(), vertex->bindings.end());
            if (!std::ranges::is_permutation(bindings, key->bindings))
                key->bindings = std::move(bindings);
            const Context::PipelineState state(*key, vertex->recipe->lowering != nullptr);
            context.destroyBundle(context.buildPipeline(*key, *vertex->spirv, *fragment->spirv, state.draw, key->bindings,
                                                        m_impl->direct->recipePass(state.draw, state.fused, key->unwritten), state.fused,
                                                        keep));
            return true;
        };
        const auto &pipelines = recipes.pipelines();
        std::atomic<std::size_t> next{}, done{}, failed{};
        std::atomic<bool> stopping{};
        std::mutex mutex;
        std::condition_variable advanced;
        unsigned running = std::clamp(threads, 1u, 64u);
        std::vector<std::thread> workers;
        for (unsigned i = running; i; --i)
            workers.emplace_back([&] {
                while (!stopping) {
                    const auto index = next.fetch_add(1);
                    if (index >= pipelines.size())
                        break;
                    bool built = false;
                    try {
                        built = build(pipelines[index], index < played);
                    } catch (const std::exception &error) {
                        Utils::Log::error("[PREPARE] pipeline {}: {}", index, error.what());
                    }
                    // A whole game holds gigabytes of shaders: keep those still to be used only.
                    for (const auto name: {pipelines[index].vertex, pipelines[index].fragment})
                        if (const auto module = modules.find(name); module != modules.end() && module->second.uses.fetch_sub(1) == 1)
                            module->second.spirv.reset();
                    failed += !built;
                    ++done;
                }
                const std::lock_guard lock(mutex);
                --running;
                advanced.notify_all();
            });
        for (std::unique_lock lock(mutex); running;) {
            advanced.wait_for(lock, std::chrono::milliseconds(100));
            lock.unlock();
            if (!progress(done, pipelines.size()))
                stopping = true;
            lock.lock();
        }
        for (auto &worker: workers)
            worker.join();
        return {pipelines.size(), done, failed, std::size_t(context.storedPipelineHits)};
    }
    const std::string &VulkanRasterBackend::lastError() const noexcept { return m_impl->error; }
    std::uint64_t VulkanRasterBackend::completedDraws() const noexcept { return m_impl->completed; }
    std::uint64_t VulkanRasterBackend::reusedDraws() const noexcept { return m_impl->resourceHits; }
    std::uint64_t VulkanRasterBackend::retainedTargetDraws() const noexcept { return m_impl->retainedTargets; }
    std::uint64_t VulkanRasterBackend::retainedTextureUploads() const noexcept { return m_impl->retainedTextures; }
    std::uint64_t VulkanRasterBackend::residentTextureCopies() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->residentTextureCopies : 0;
    }
    std::uint64_t VulkanRasterBackend::residentVertexHits() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->residentVertexHits : 0;
    }
    std::uint64_t VulkanRasterBackend::fusedColorPasses() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->fusedColorPasses : 0;
    }
    std::uint64_t VulkanRasterBackend::assembledTextureRefreshes() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->assembledTextureRefreshes : 0;
    }
    std::uint64_t VulkanRasterBackend::assembledTextureHits() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->assembledTextureHits : 0;
    }
    std::uint64_t VulkanRasterBackend::directTextureBindings() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->directTextureBindings : 0;
    }
    std::uint64_t VulkanRasterBackend::directTextureBytes() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->directTextureBytes : 0;
    }
    std::uint64_t VulkanRasterBackend::targetUploadTransfers() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->targetUploadTransfers : 0;
    }
    std::uint64_t VulkanRasterBackend::targetClears() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->targetClears : 0;
    }
    std::uint64_t VulkanRasterBackend::depthClears() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->depthClears : 0;
    }
    std::uint64_t VulkanRasterBackend::mergedRenderPasses() const noexcept
    {
        m_impl->settle();
        return m_impl->direct ? m_impl->direct->passMerges() : 0;
    }
    std::uint64_t VulkanRasterBackend::reusedTargetImages() const noexcept
    {
        m_impl->settle();
        return m_impl->direct ? m_impl->direct->imageReuses() : 0;
    }
    std::uint64_t VulkanRasterBackend::targetCopyTransfers() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->targetCopyTransfers : 0;
    }
    std::uint64_t VulkanRasterBackend::fullOverwriteDraws() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->fullOverwriteDraws : 0;
    }
    std::uint64_t VulkanRasterBackend::residentTargetCopies() const noexcept { return m_impl->residentTargetCopies; }
    std::uint64_t VulkanRasterBackend::readbackTransfers() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->readbackTransfers : 0;
    }
    std::uint64_t VulkanRasterBackend::pipelineCreations() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->pipelineCreations.load() : 0;
    }

    std::uint64_t VulkanRasterBackend::storedPipelineHits() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->storedPipelineHits.load() : 0;
    }

    std::optional<RasterResult> VulkanRasterBackend::render(const RasterDraw &draw) { return renderImpl(draw, false); }

    bool VulkanRasterBackend::supportsRenderedMipLevels() const
    {
        // Only direct draws assemble resident levels; see renderImpl.
        static const bool directDraws = [] {
            const auto *value = std::getenv("WEMU_NATIVE_DIRECT_DRAWS");
            return !value || value[0] != '0';
        }();
        static const bool gpuTiming = [] {
            const auto *value = std::getenv("WEMU_NATIVE_GPU_TIMING");
            return value && value[0] == '1';
        }();
        return directDraws && !gpuTiming && m_impl->directDraws && m_impl->lazyReadback;
    }

    std::optional<RasterResult> VulkanRasterBackend::renderDeferred(const RasterDraw &draw) { return renderImpl(draw, true); }

    std::uint64_t VulkanRasterBackend::queueSubmissions() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->queueSubmissions : 0;
    }
    std::uint64_t VulkanRasterBackend::submittedCommandBuffers() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->submittedCommands : 0;
    }
    std::uint64_t VulkanRasterBackend::submissionWaits() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->submissionWaits : 0;
    }
    std::uint64_t VulkanRasterBackend::sharedTextureUploads() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->textureUploads : 0;
    }
    std::uint64_t VulkanRasterBackend::sharedTextureHits() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->textureHits : 0;
    }
    std::uint64_t VulkanRasterBackend::sharedTextureBytes() const noexcept
    {
        m_impl->settle();
        return m_impl->context ? m_impl->context->textureMemory->bytes.load(std::memory_order_relaxed) : 0;
    }

    std::optional<StreamOutResult> VulkanRasterBackend::streamOut(const StreamOutDraw &draw)
    {
        if (auto result = streamOutDeferred(draw))
            return result->resolve();
        return std::nullopt;
    }

    std::shared_ptr<StreamOutReadback> VulkanRasterBackend::streamOutDeferred(const StreamOutDraw &draw)
    {
        Profile::Scope work(Profile::Stage::NativeDraw);
        m_impl->error.clear();
        const auto reject = [&](std::string_view reason) -> std::shared_ptr<StreamOutReadback> {
            m_impl->error = reason;
            return {};
        };
        if (!draw.shader || !draw.shader.streamBufferMask || (draw.shader.streamBufferMask & ~15u) || !draw.shader.textures.empty() || !draw.count ||
            draw.count > 65536 || draw.inputCount > 16 || draw.attributes.size() != std::size_t(draw.count) * draw.inputCount ||
            draw.registers.size() > 1024 || draw.uniforms.size() != draw.shader.uniforms.size() * 4 ||
            draw.uniforms.size() > std::size_t(Latte::kUniformVectors) * 4)
            return reject("Unsupported stream output inputs");
        std::uint64_t bytes{};
        for (unsigned i = 0; i < 4; ++i) {
            bytes += draw.buffers[i].size();
            if (draw.buffers[i].size() % 4 ||
                ((draw.shader.streamBufferMask & (1u << i)) &&
                 (!draw.shader.streamStrides[i] || std::uint64_t(draw.count) * draw.shader.streamStrides[i] != draw.buffers[i].size())))
                return reject("Incomplete stream output buffer");
        }
        if (bytes > 64ull * 1024 * 1024)
            return reject("Stream output budget exceeded");
        const auto module = m_impl->compiler.compile(ShaderStage::Compute, draw.shader.source);
        if (!*module)
            return reject(module->error);
        m_impl->readyContext();
        if (!m_impl->context->computeQueue)
            return reject("Graphics queue does not support compute");
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(m_impl->context->physical, &properties);
        if (properties.limits.maxUniformBufferRange < Latte::kStageConstantFloats * sizeof(float) ||
            properties.limits.maxStorageBufferRange < std::max<std::uint64_t>(bytes, draw.attributes.size_bytes()))
            return reject("Stream output exceeds device buffer limits");
        if (m_impl->direct)
            m_impl->direct->flushQueued();
        if (!m_impl->streamOutput) {
            auto resources = std::make_unique<StreamOutResources>(m_impl->context);
            resources->initialize();
            m_impl->streamOutput = std::move(resources);
        }
        return m_impl->streamOutput->run(draw, *module);
    }

    std::optional<RasterResult> VulkanRasterBackend::renderImpl(const RasterDraw &inputDraw, bool deferReadback)
    {
        Profile::Scope drawTime(Profile::Stage::NativeDraw);
        auto draw = inputDraw;
        m_impl->error.clear();
        const auto reject = [&](std::string_view reason) -> std::optional<RasterResult> {
            m_impl->error = reason;
            return std::nullopt;
        };
        if (!draw.shader || draw.channelMask > 15)
            return reject("Unsupported shader or blend state");
        // Without any color target, every export is ignored: only coverage and depth remain.
        if (draw.shader.requiresOnlyColorZero && draw.enabledColorTargets != 1 && (draw.enabledColorTargets || draw.channelMask))
            return reject("Specialized color exports require only writable target zero");
        if (!draw.shader.exportsColor)
            draw.channelMask = 0;
        if (draw.depth.compare > 7)
            return reject("Unsupported depth comparison");
        if (draw.depth.format != DepthFormat::Float32 && draw.depth.format != DepthFormat::UNorm16 && draw.depth.format != DepthFormat::UNorm24)
            return reject("Unsupported depth storage format");
        if (draw.depth.test &&
            (!draw.depth.width || !draw.depth.height || draw.depth.width > 4096 || draw.depth.height > 4096 || draw.depth.pitch < draw.depth.width ||
             std::uint64_t(draw.depth.pitch) * draw.depth.height != draw.depth.target.size() ||
             draw.depth.target.size_bytes() > 64ull * 1024 * 1024 ||
             (draw.depth.rendered && draw.depth.rendered->size() != draw.depth.target.size_bytes())))
            return reject("Unsupported depth dimensions or snapshot");
        // UNORM targets saturate subtract results to [0, 1], as the reference blender does.
        if (draw.blend.enabled &&
            (draw.blend.colorOperation > 4 || draw.blend.alphaOperation > 4 || !blendFactor(draw.blend.colorSource) ||
             !blendFactor(draw.blend.colorDestination) || !blendFactor(draw.blend.alphaSource) || !blendFactor(draw.blend.alphaDestination)))
            return reject("Unsupported blend factors or equation");
        if (!draw.width || !draw.height || draw.width > 4096 || draw.height > 4096 || draw.pitch < draw.width ||
            std::uint64_t(draw.pitch) * draw.height * colorElementBytes(draw.colorFormat) != draw.target.size() ||
            draw.target.size() > std::size_t{64} * 1024 * 1024)
            return reject("Unsupported target dimensions");
        const auto stride = draw.vertexStage.attributeStride;
        if (stride && (!draw.vertexStage.shader || stride > 16 || draw.vertexStage.attributes.size() % stride || !draw.vertices.empty()))
            return reject("Invalid compact vertex attributes");
        const auto vertices = vertexCount(draw);
        const auto drawnVertices = draw.indices.empty() ? vertices : draw.indices.size();
        if ((!draw.indices.empty() &&
             (draw.topology != RasterDraw::Topology::Triangles || draw.indices.size() > std::size_t{262144} * 3 ||
              (draw.indexBound ? draw.indexBound > vertices
                               : std::any_of(draw.indices.begin(), draw.indices.end(), [&](auto i) { return i >= vertices; })))) ||
            (draw.topology == RasterDraw::Topology::Triangles && drawnVertices % 3) || vertices > 262144 || draw.constants.size() > 1024 ||
            draw.uniforms.size() != draw.shader.uniforms.size() * 4 || draw.uniforms.size() > 2048 ||
            draw.textures.size() != draw.shader.textures.size() + (draw.vertexStage.shader ? draw.vertexStage.shader->textures.size() : 0) ||
            draw.textures.size() > 32)
            return reject("Unsupported draw inputs");
        if (draw.vertexStage.shader && (!*draw.vertexStage.shader || draw.vertexStage.constants.size() > 1024 ||
                                        draw.vertexStage.uniforms.size() != draw.vertexStage.shader->uniforms.size() * 4))
            return reject("Invalid translated vertex stage or uniform snapshot");
        if (draw.vertexStage.shader &&
            (draw.vertexStage.inputCount > 16 ||
             std::any_of(draw.vertexStage.inputParams.begin(), draw.vertexStage.inputParams.end(), [](int p) { return p < -1 || p > 31; })))
            return reject("Invalid vertex parameter mapping");
        for (const auto &vertex: draw.vertices)
            if (!std::isfinite(vertex.x) || !std::isfinite(vertex.y) || !std::isfinite(vertex.reciprocalW) || vertex.reciprocalW <= 0.f ||
                (draw.depth.test && (!std::isfinite(vertex.z) || (!draw.depth.clamp && (vertex.z < 0.f || vertex.z > 1.f)))))
                return reject("Nonfinite vertex position");
        if (draw.renderedTarget && draw.renderedTarget->size() != draw.target.size())
            return reject("Invalid rendered target size");
        if (!vertices || (!draw.channelMask && !(draw.depth.test && (draw.depth.write || draw.depth.stencil.test))) || draw.scissor[2] <= 0 ||
            draw.scissor[3] <= 0) {
            RasterResult result;
            for (const auto &attachment: draw.attachments)
                result.attachments.push_back(attachment.rendered);
            if (deferReadback) {
                // Nothing is drawn: keep the target's current version. Resolving it waited for the
                // GPU and copied the whole target, for MK8's many draws without color writes.
                result.readback = draw.renderedTarget;
                if (!result.readback)
                    result.unchangedTarget = draw.target.size();
            } else {
                if (draw.renderedTarget)
                    draw.target = draw.renderedTarget->resolve();
                result.rgba.assign(draw.target.begin(), draw.target.end());
            }
            if (draw.depth.test && draw.depth.write) {
                if (draw.depth.rendered)
                    result.depthReadback = draw.depth.rendered;
                else if (draw.depth.clear)
                    result.depth = clearedDepth(draw.depth, *draw.depth.clear);
                else
                    result.depth.assign(draw.depth.target.begin(), draw.depth.target.end());
            }
            return result;
        }
        std::uint64_t textureBytes = 0, privateBytes = 0;
        std::uint64_t bindings = 0; // one bit each
        std::array<bool, 34> shaderBorder{};
        for (const auto &texture: draw.textures) {
            const auto &binding = texture.binding;
            const auto before = textureBytes;
            const auto &expectedTextures = binding.binding > 17 && draw.vertexStage.shader ? draw.vertexStage.shader->textures : draw.shader.textures;
            const auto found = std::find_if(expectedTextures.begin(), expectedTextures.end(), [&](const auto &expected) {
                return expected.binding + (binding.binding > 17 ? 17u : 0u) == binding.binding && expected.resource == binding.resource &&
                       expected.sampler == binding.sampler && expected.type == binding.type;
            });
            if (!binding.binding || (binding.binding > 33 || binding.binding == 17 || (binding.binding > 16 && !draw.vertexStage.shader)) ||
                ((bindings >> binding.binding) & 1) || found == expectedTextures.end() || !texture.texel || !texture.width || !texture.height ||
                texture.width > 4096 || texture.height > 4096)
                return reject("Unsupported texture binding");
            bindings |= std::uint64_t{1} << binding.binding;
            const bool cube = binding.type == Latte::TextureType::Cube;
            const bool array = binding.type == Latte::TextureType::TwoDArray || binding.type == Latte::TextureType::ThreeD || cube;
            const auto compressedFormat = blockVkFormat(texture.blockFormat);
            const bool compressed = texture.blockFormat != TextureBlockFormat::None;
            if ((!compressed && !texture.blocks.empty()) ||
                (compressed &&
                 (compressedFormat == VK_FORMAT_UNDEFINED || (array && (binding.type != Latte::TextureType::TwoDArray ||
                  !texture.mips.empty() || !texture.renderedLayers.empty())) || texture.rendered || !texture.unorm8.empty() || !texture.rgba32.empty() ||
                  !texture.r32.empty() || !texture.r32Bytes.empty() || !texture.rgba32Bytes.empty() || !texture.rg32Bytes.empty() ||
                  !texture.halfBytes.empty() || !texture.r11g11b10Bytes.empty() ||
                  texture.blocks.size() !=
                          std::uint64_t((texture.width + 3) / 4) * ((texture.height + 3) / 4) * blockElementBytes(compressedFormat) * texture.layers)))
                return reject("Invalid compressed base texture snapshot");
            if (cube && (texture.width != texture.height || texture.layers % 6))
                return reject("Invalid cube texture dimensions or face count");
            if (!texture.layers || texture.layers > 256 || (!array && texture.layers != 1) ||
                (array && (texture.rendered || (!compressed && texture.unorm8.empty() && texture.rgba32.empty() && texture.r32.empty() && texture.r32Bytes.empty() &&
                                                texture.r11g11b10Bytes.empty() && texture.rgba32Bytes.empty() && texture.rg32Bytes.empty() &&
                                                texture.halfBytes.empty() && texture.renderedLayers.empty()))))
                return reject("Unsupported array texture snapshot");
            // Several levels (2D, array or cube) must stay resident; one level may also be packed
            // from CPU versions, which needs every layer's row pitch.
            const auto renderedLevels = texture.renderedLevels;
            if (!texture.renderedLayers.empty() &&
                (texture.rendered || !texture.mips.empty() || !renderedLevels || renderedLevels > 14 ||
                 (1u << (renderedLevels - 1)) > std::max(texture.width, texture.height) ||
                 texture.renderedLayers.size() != std::size_t(texture.layers) * renderedLevels || texture.unorm8Pitch < texture.width ||
                 (renderedLevels == 1 ? binding.type != Latte::TextureType::TwoDArray && binding.type != Latte::TextureType::Cube
                                      : binding.type == Latte::TextureType::ThreeD) ||
                 std::any_of(
                         texture.renderedLayers.begin(), texture.renderedLayers.end(),
                         [&](const auto &layer) {
                             return !layer || (renderedLevels == 1 &&
                                               std::uint64_t(texture.unorm8Pitch) * texture.height *
                                                               (texture.renderedDepth ? 4u : colorElementBytes(texture.renderedFormat)) !=
                                                       layer->size());
                         })))
                return reject("Invalid rendered array layers");
            if (texture.rendered &&
                (texture.unorm8Pitch < texture.width ||
                 std::uint64_t(texture.unorm8Pitch) * texture.height * (texture.renderedDepth ? 4u : colorElementBytes(texture.renderedFormat)) !=
                         texture.rendered->size()))
                return reject("Invalid rendered texture snapshot");
            if (!texture.unorm8.empty() &&
                ((texture.unorm8Channels != 1 && texture.unorm8Channels != 2 && texture.unorm8Channels != 4) || texture.unorm8Pitch < texture.width ||
                 std::uint64_t(texture.unorm8Pitch) * texture.height * texture.layers * texture.unorm8Channels > texture.unorm8.size()))
                return reject("Incomplete or unsupported UNORM8 texture snapshot");
            if (!texture.rgba32.empty() &&
                (!texture.unorm8.empty() || texture.rgba32.size() != std::uint64_t(texture.width) * texture.height * texture.layers * 4))
                return reject("Invalid float texture snapshot");
            if (!texture.r32.empty() && (!texture.unorm8.empty() || !texture.rgba32.empty() ||
                                         texture.r32.size() != std::uint64_t(texture.width) * texture.height * texture.layers))
                return reject("Invalid R32 texture snapshot");
            if (!texture.halfBytes.empty() &&
                (!wordChannelFormat(texture.halfFormat) || !texture.unorm8.empty() || !texture.rgba32.empty() || !texture.r32.empty() ||
                 !texture.r32Bytes.empty() || !texture.rgba32Bytes.empty() || !texture.rg32Bytes.empty() || !texture.r11g11b10Bytes.empty() ||
                 texture.halfPitch < texture.width ||
                 std::uint64_t(texture.halfPitch) * texture.height * texture.layers * colorElementBytes(texture.halfFormat) >
                         texture.halfBytes.size()))
                return reject("Invalid 16-bit texture snapshot");
            if (!texture.rg32Bytes.empty() &&
                (!texture.unorm8.empty() || !texture.rgba32.empty() || !texture.r32.empty() || !texture.r32Bytes.empty() ||
                 !texture.rgba32Bytes.empty() || !texture.r11g11b10Bytes.empty() || texture.rg32Pitch < texture.width ||
                 std::uint64_t(texture.rg32Pitch) * texture.height * texture.layers * 8 > texture.rg32Bytes.size()))
                return reject("Invalid RG32 float texture snapshot");
            if (!texture.rgba32Bytes.empty() &&
                (!texture.unorm8.empty() || !texture.rgba32.empty() || !texture.r32.empty() || !texture.r32Bytes.empty() ||
                 texture.rgba32Pitch < texture.width ||
                 std::uint64_t(texture.rgba32Pitch) * texture.height * texture.layers * 16 > texture.rgba32Bytes.size()))
                return reject("Invalid RGBA32 float texture snapshot");
            if (!texture.r11g11b10Bytes.empty() &&
                (std::endian::native != std::endian::little || !texture.unorm8.empty() || !texture.rgba32.empty() || !texture.r32.empty() ||
                 !texture.r32Bytes.empty() || !texture.rgba32Bytes.empty() || texture.r11g11b10Pitch < texture.width ||
                 std::uint64_t(texture.r11g11b10Pitch) * texture.height * texture.layers * 4 > texture.r11g11b10Bytes.size()))
                return reject("Invalid little-endian R11G11B10 texture snapshot");
            if (!texture.r32Bytes.empty() &&
                (std::endian::native != std::endian::little || !texture.unorm8.empty() || !texture.rgba32.empty() || !texture.r32.empty() ||
                 texture.r32Pitch < texture.width || std::uint64_t(texture.r32Pitch) * texture.height * texture.layers * 4 > texture.r32Bytes.size()))
                return reject("Invalid little-endian R32 texture snapshot");
            const auto r = texture.sampler.regs[0];
            if (!texture.mips.empty() &&
                ((!compressed && texture.rgba32.empty() && texture.r32.empty()) || texture.rendered || binding.type == Latte::TextureType::ThreeD ||
                 texture.mips.size() >= std::bit_width(std::max(texture.width, texture.height)) || texture.mips.size() > kMaxTextureMips))
                return reject("Unsupported mip chain snapshot");
            for (unsigned level = 0; level < texture.mips.size(); ++level) {
                const auto &mip = texture.mips[level];
                if (mip.width != std::max(1u, texture.width >> (level + 1)) || mip.height != std::max(1u, texture.height >> (level + 1)) ||
                    mip.blocks.size() != (compressed ? std::uint64_t((mip.width + 3) / 4) * ((mip.height + 3) / 4) *
                                                                 blockElementBytes(compressedFormat) : 0) ||
                    mip.r32.size() != (texture.r32.empty() ? 0 : std::uint64_t(mip.width) * mip.height * texture.layers) ||
                    mip.rgba32.size() != (texture.rgba32.empty() ? 0 : std::uint64_t(mip.width) * mip.height * texture.layers * 4))
                    return reject("Incomplete mip chain snapshot");
                textureBytes += mip.rgba32.size_bytes() + mip.r32.size_bytes() + mip.blocks.size_bytes();
            }
            const auto extraLevels = std::max<std::size_t>(texture.mips.size(), texture.renderedLevels - 1);
            if (found->derivativeLod && (((r >> 12) & 7) > 1 || ((r >> 17) & 3) > 2))
                return reject("Unsupported implicit minification or mip filter");
            if (found->explicitLod && (((r >> 12) & 7) > 1 || ((r >> 17) & 3) > 2 ||
                                       (((r >> 17) & 3) && (!texture.sourceMipCount || extraLevels + 1 < texture.sourceMipCount))))
                return reject("Explicit LOD requires the complete texture view and supported filters");
            if (binding.binding <= 16 && draw.shader.requiresDerivativeFreeSampling && found->implicitLod &&
                (texture.sourceMipCount != 1 || texture.sourceFirstMip || ((r >> 9) & 7) != ((r >> 12) & 7) || ((r >> 19) & 7)))
                return reject("Whole-quad implicit sampling requires one mip, equal filters and no anisotropy");
            // Match the reference's base-level magnification filter. Other addressing
            // modes need separate border/mirror-clamp validation before acceleration.
            // CLAMP_HALF_BORDER/CLAMP_BORDER read the sampler border like the reference,
            // which returns the unmapped border; only accept borders the view swizzle preserves.
            const bool borderSupported = [&] {
                const auto border = texture.sampler.border();
                // Custom borders matching a core Vulkan color need no extension.
                if (((r >> 22) & 3) == 3 && border != std::array<float, 4>{} && border != std::array<float, 4>{0, 0, 0, 1} &&
                    border != std::array<float, 4>{1, 1, 1, 1})
                    return false;
                const auto map = texture.renderedDepth || !texture.r32.empty() || !texture.r32Bytes.empty() ? texture.r32Map : texture.unorm8Map;
                // Constant (ZERO/ONE) selectors are applied after border substitution, so only
                // channels that read a component must agree with the unmapped border.
                for (unsigned c = 0; c < 4; ++c) {
                    auto selector = (map >> (24 - c * 8)) & 7;
                    if (selector < 4 && border[selector] != border[c])
                        return false;
                }
                return true;
            }();
            shaderBorder[binding.binding] = !borderSupported && found->borderSample && !found->comparison && !found->gather && !found->sizeQuery &&
                                            (r & 63) == (6 | (6 << 3)) && texture.sourceMipCount == 1 && !extraLevels &&
                                            !texture.sourceFirstMip && ((r >> 9) & 7) == ((r >> 12) & 7) && !((r >> 19) & 7);
            const auto addressSupported = [&](unsigned mode) {
                return mode <= 2 || ((mode == 4 || mode == 6) && (borderSupported || shaderBorder[binding.binding]));
            };
            if (!addressSupported(r & 7) || !addressSupported((r >> 3) & 7) || ((r >> 9) & 7) > 1 ||
                (binding.type == Latte::TextureType::ThreeD && !addressSupported((r >> 6) & 7)))
                return reject(std::format("Unsupported sampler mode {:08X}", r));
            textureBytes += compressed ? texture.blocks.size()
                                       : std::uint64_t(texture.width) * texture.height * texture.layers *
                                                 (texture.rendered || (!texture.renderedLayers.empty() && !texture.renderedDepth)
                                                          ? colorElementBytes(texture.renderedFormat)
                                                  : !texture.renderedLayers.empty() ? 4
                                                  : !texture.unorm8.empty()         ? texture.unorm8Channels
                                                  : !texture.r32.empty() || !texture.r32Bytes.empty() || !texture.r11g11b10Bytes.empty() ? 4
                                                                                                                                         : 16);
            // Immutable mip arrays are uploaded once and reused by many draws.
            // Keep the transient limit, allowing one larger resident chain.
            if (!m_impl->retainTextures || !texture.snapshotOwner || texture.rendered)
                privateBytes += textureBytes - before;
            if (privateBytes > (128ull << 20) || textureBytes > (256ull << 20))
                return reject("Texture upload budget exceeded");
        }
        static const bool timing = [] {
            const auto *value = std::getenv("WEMU_NATIVE_TIMING");
            return value && value[0] == '1';
        }();
        static const bool directProfile = [] {
            const auto *setting = std::getenv("WEMU_NATIVE_DIRECT_PROFILE");
            return setting && setting[0] == '1';
        }();
        const auto t0 = std::chrono::steady_clock::now();
        const bool overwriteTarget = overwritesTarget(draw);
        // Modules of lowered shaders are found by their precomputed source hash and the draw's
        // source variant, so a hit neither patches nor hashes the GLSL text.
        const auto mixKey = [](std::uint64_t seed, std::uint64_t value) {
            return seed ^ (value + 0x9E3779B97F4A7C15ull + (seed << 6) + (seed >> 2));
        };
        const auto cachedModule = [&](std::uint64_t key, auto &&build) -> std::shared_ptr<const SpirvModule> {
            if (!key)
                return build();
            if (const auto found = m_impl->modules.find(key); found != m_impl->modules.end())
                return found->second;
            auto module = build();
            if (module) {
                if (m_impl->modules.size() >= 8192)
                    m_impl->modules.clear();
                m_impl->modules.emplace(key, module);
            }
            return module;
        };
        static const bool directDraws = [] {
            const auto *value = std::getenv("WEMU_NATIVE_DIRECT_DRAWS");
            return !value || value[0] != '0';
        }();
        static const bool gpuTiming = [] {
            const auto *value = std::getenv("WEMU_NATIVE_GPU_TIMING");
            return value && value[0] == '1';
        }();
        // GPU timing uses bundle queries.
        const bool direct = directDraws && m_impl->directDraws && !gpuTiming && deferReadback && m_impl->lazyReadback;
        if (draw.depth.stencil.test && (!direct || !draw.depth.test || draw.depth.format != DepthFormat::UNorm24))
            return reject("Stencil requires the direct UNORM24 depth/stencil path");
        std::vector<std::uint8_t> initialStencil;
        if (direct && draw.depth.test && draw.depth.format == DepthFormat::UNorm24 && draw.depth.stencil.target.empty() && !draw.depth.stencil.test) {
            initialStencil.resize(std::size_t(draw.depth.pitch) * draw.depth.height);
            draw.depth.stencil.target = initialStencil;
        }
        if (direct && draw.depth.test && draw.depth.format == DepthFormat::UNorm24 &&
            draw.depth.stencil.target.size() != std::size_t(draw.depth.pitch) * draw.depth.height)
            return reject("Missing canonical stencil storage");

        const auto *vertexShader = draw.vertexStage.shader.get();
        // A vertex module missing from the cache is compiled on a helper thread while this one gets the
        // fragment module, so a draw with two new shaders waits for the longer compile, not both. The
        // outcome is the same either way: only the modules cache fills in a different order.
        const auto vertexKey = vertexShader ? vertexShader->sourceHash ? mixKey(0x5653, vertexShader->sourceHash) : 0 : 0x5650;
        const auto nameOf = [&](const std::shared_ptr<const SpirvModule> &module) { return m_impl->notes ? m_impl->notes->name(module->id) : "?"; };
        const auto buildVertex = [&]() -> std::shared_ptr<const SpirvModule> {
            LagLog::Span lag(LagLog::Work::Shader);
            std::string patched;
            const auto source = vertexShader ? samplerSource(*vertexShader, patched) : assembledVertexSource;
            if (source.empty())
                return nullptr;
            const auto module = m_impl->compiler.compileDeferred(ShaderStage::Vertex, source);
            if (m_impl->notes && *module && (!vertexShader || vertexShader->recipe))
                m_impl->notes->module(module->id, {ShaderStage::Vertex, vertexShader ? vertexShader->recipe : nullptr, {}});
            lag.describe([&] { return "vertex shader " + nameOf(module); });
            return module;
        };
        std::shared_ptr<const SpirvModule> vertex;
        if (const auto found = vertexKey ? m_impl->modules.find(vertexKey) : m_impl->modules.end(); found != m_impl->modules.end())
            vertex = found->second;
        std::future<std::shared_ptr<const SpirvModule>> vertexBuild;
        if (!vertex)
            vertexBuild = std::async(std::launch::async, buildVertex);
        // Apple GPUs add one unit too many to the bias of fixed-point depth: the shader keeps it exact.
        const bool biasedDepth = draw.depthBias.enabled && draw.depth.format != DepthFormat::Float32;
        // Both read-only and writing passes compare in the guest depth format.
        // On a float host attachment EQUAL would otherwise miss a preceding fixed-point write.
        const bool quantizedDepth =
                draw.depth.test && draw.depth.format != DepthFormat::Float32 && !(direct && draw.depth.format == DepthFormat::UNorm16);
        const bool alphaTested = draw.alphaTest.function != 7 && draw.shader.exportsColor;
        // Few draws bind a border the host sampler cannot express. The others compile without
        // that path, instead of testing for it at every texture sample.
        const bool programmableBorder = std::any_of(shaderBorder.begin(), shaderBorder.begin() + 18, [](bool used) { return used; });
        const FragmentVariant variant{.biasedDepth = biasedDepth,
                                      .fixedDepthBits = !quantizedDepth                             ? 0u
                                                        : draw.depth.format == DepthFormat::UNorm16 ? 16u
                                                                                                    : 24u,
                                      .alphaTested = alphaTested,
                                      .programmableBorder = programmableBorder};
        const auto fragmentVariant =
                unsigned(biasedDepth) | unsigned(programmableBorder) << 1 | variant.fixedDepthBits << 2 | unsigned(alphaTested) << 8;
        const auto buildFragment = [&](const Latte::FragmentShader &shader) {
            LagLog::Span lag(LagLog::Work::Shader);
            std::string patched;
            const auto module = m_impl->compiler.compileDeferred(ShaderStage::Fragment, variantSource(shader, variant, patched));
            if (m_impl->notes && *module)
                m_impl->notes->module(module->id, {ShaderStage::Fragment, shader.recipe, variant});
            lag.describe([&] {
                return std::format("pixel shader {}{}{}{}{}{}", nameOf(module), biasedDepth ? ", depth bias" : "",
                                   variant.fixedDepthBits ? std::format(", {}-bit depth", variant.fixedDepthBits) : "",
                                   alphaTested ? ", alpha test" : "", programmableBorder ? ", texture border" : "",
                                   shader.recipe && shader.recipe->colorExport ? std::format(", target {}", shader.recipe->colorExport) : "");
            });
            return module;
        };
        const auto fragmentModule = [&](const Latte::FragmentShader &shader) {
            return cachedModule(shader.sourceHash ? mixKey(mixKey(0x4653, shader.sourceHash), fragmentVariant) : 0,
                                [&] { return buildFragment(shader); });
        };
        // The split draw's shader must read exactly what this pass binds.
        std::shared_ptr<const SpirvModule> fusedFragment;
        if (const auto *split = draw.split.shader.get();
            direct && split && draw.split.count > 1 && split->textures == draw.shader.textures &&
            split->uniforms == draw.shader.uniforms && split->uniformBuffers == draw.shader.uniformBuffers &&
            split->constantRegisters == draw.shader.constantRegisters && split->writesDepth == draw.shader.writesDepth)
            if (auto module = fragmentModule(*split); module && *module)
                fusedFragment = std::move(module);
        // With several attachments, the draw is refused rather than rendered with the shader of one pass.
        const auto fragment = !draw.attachments.empty() && fusedFragment ? fusedFragment : fragmentModule(draw.shader);
        if (vertexBuild.valid()) {
            vertex = vertexBuild.get();
            if (vertex && vertexKey) {
                if (m_impl->modules.size() >= 8192)
                    m_impl->modules.clear();
                m_impl->modules.emplace(vertexKey, vertex);
            }
        }
        if (!vertex)
            return reject("Invalid vertex sampler interface");
        // A bundle draws right away, while the caller can still render on the CPU.
        if (direct ? !*vertex || !*fragment : !vertex->validated() || !fragment->validated()) {
            m_impl->error = !*vertex ? vertex->failure() : fragment->failure();
            return std::nullopt;
        }
        const auto t1 = std::chrono::steady_clock::now();
        m_impl->readyContext();
        const auto t2 = std::chrono::steady_clock::now();
        if (draw.depthBias.enabled &&
            (!std::isfinite(draw.depthBias.constant) || !std::isfinite(draw.depthBias.slope) || !std::isfinite(draw.depthBias.clamp) ||
             (draw.depth.format == DepthFormat::Float32 && draw.depthBias.clamp != 0 && !m_impl->context->biasClamp)))
            return reject("Unsupported polygon depth bias");
        if (draw.depth.clamp && !m_impl->context->depthClamp)
            return reject("Device lacks depth clamping support");
        if (!m_impl->context->cubeArrays && std::any_of(draw.textures.begin(), draw.textures.end(),
                                                        [](const auto &texture) { return texture.binding.type == Latte::TextureType::Cube; }))
            return reject("Device lacks cube array sampling support");
        {
            const auto &properties = m_impl->context->formatProperties(colorVkFormat(draw.colorFormat));
            const auto required = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | (draw.blend.enabled ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT : 0);
            if ((properties.optimalTilingFeatures & required) != required)
                return reject("Device lacks target attachment/blending support");
        }
        if (draw.depth.test) {
            const auto &properties =
                    m_impl->context->formatProperties(direct ? directDepthFormat(draw.depth.format) : depthVkFormat(draw.depth.format));
            if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
                return reject("Device lacks the requested depth attachment format");
            if (draw.depth.format != DepthFormat::Float32 && draw.depth.write && !m_impl->context->computeQueue)
                return reject("Device lacks compute support for fixed-point depth storage");
        }
        std::shared_ptr<ColorImage> depthSource;
        std::vector<float> resolvedDepth;
        if (draw.depth.test && draw.depth.rendered) {
            const auto native = std::dynamic_pointer_cast<const NativeImage>(draw.depth.rendered->image());
            if (native && native->storage->context == m_impl->context && native->storage->version == native->version &&
                native->storage->width == draw.depth.width && native->storage->height == draw.depth.height &&
                native->storage->format == (direct ? directDepthFormat(draw.depth.format) : depthVkFormat(draw.depth.format)) &&
                native->storage->depthFormat == draw.depth.format)
                depthSource = native->storage;
            else {
                const auto &bytes = draw.depth.rendered->resolve();
                resolvedDepth.resize(draw.depth.target.size());
                std::memcpy(resolvedDepth.data(), bytes.data(), bytes.size());
                draw.depth.target = resolvedDepth;
            }
        }
        if (depthSource && stencilStorage(depthSource->format) && !draw.depth.stencil.clear) {
            const auto stencil =
                    draw.depth.stencil.rendered ? std::dynamic_pointer_cast<const NativeImage>(draw.depth.stencil.rendered->image()) : nullptr;
            if (!stencil || stencil->storage != depthSource || stencil->version != depthSource->version) {
                const auto &bytes = draw.depth.rendered->resolve();
                resolvedDepth.resize(draw.depth.target.size());
                std::memcpy(resolvedDepth.data(), bytes.data(), bytes.size());
                draw.depth.target = resolvedDepth;
                depthSource.reset();
            }
        }
        std::vector<std::uint8_t> resolvedStencil;
        if (direct && draw.depth.test && draw.depth.format == DepthFormat::UNorm24 && !depthSource && draw.depth.stencil.rendered &&
            !draw.depth.stencil.clear) {
            resolvedStencil = draw.depth.stencil.rendered->resolve();
            draw.depth.stencil.target = resolvedStencil;
        }
        // Only direct draws clear their depth image on the GPU; the other paths upload values.
        if (draw.depth.test && draw.depth.clear && !direct) {
            resolvedDepth = clearedDepth(draw.depth, *draw.depth.clear);
            draw.depth.target = resolvedDepth;
            draw.depth.clear.reset();
        }
        const auto depthInputsEnd = directProfile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        std::shared_ptr<ColorImage> targetSource;
        std::shared_ptr<const NativeImage> targetSnapshot;
        std::optional<std::array<float, 4>> targetClear;
        if (draw.renderedTarget) {
            const auto native = std::dynamic_pointer_cast<const NativeImage>(draw.renderedTarget->image());
            const auto *cleared = dynamic_cast<const ClearedImage *>(draw.renderedTarget->image().get());
            if (native && native->pitch == draw.pitch && native->storage->context == m_impl->context && native->storage->version == native->version &&
                native->storage->width == draw.width && native->storage->height == draw.height &&
                native->storage->format == colorVkFormat(draw.colorFormat)) {
                targetSource = native->storage;
                targetSnapshot = native;
            } else if (cleared && direct)
                targetClear = cleared->color; // draw.target keeps the padding the clear left
            else
                draw.target = draw.renderedTarget->resolve();
        }
        std::vector<Context::FusedTarget> attachments;
        if (!draw.attachments.empty()) {
            // Everything stays in place, but for a depth buffer that starts from a clear: any other case
            // needs the copies of separate passes.
            const auto inPlace = [](const auto &image) { return image && image->direct && image->initialized; };
            const auto &context = *m_impl->context;
            const auto &limits = context.deviceProperties.limits;
            if (!direct || !fusedFragment || !draw.supersedesTarget || !draw.channelMask || !inPlace(targetSource) ||
                (draw.depth.test && (!(depthSource ? inPlace(depthSource) : bool(draw.depth.clear)) || draw.depth.preserveInput ||
                                     draw.depth.stencil.test || draw.depth.stencil.clear)) ||
                draw.attachments.size() >= std::min(limits.maxColorAttachments, limits.maxFragmentOutputAttachments))
                return reject("Color attachments need separate passes");
            unsigned bytes = colorElementBytes(draw.colorFormat);
            for (const auto &attachment: draw.attachments) {
                const auto native = attachment.rendered ? std::dynamic_pointer_cast<const NativeImage>(attachment.rendered->image()) : nullptr;
                bytes += colorElementBytes(attachment.format);
                // Tile memory bounds the attachments of one pass on Apple GPUs.
                if (!native || native->pitch != attachment.pitch || native->storage->context != m_impl->context ||
                    native->storage->version != native->version || !inPlace(native->storage) || native->storage->width != draw.width ||
                    native->storage->height != draw.height || native->storage->format != colorVkFormat(attachment.format) ||
                    native->storage == targetSource || !attachment.channelMask || attachment.channelMask > 15 || bytes > 64 ||
                    std::ranges::any_of(attachments, [&](const auto &other) { return other.color == native->storage; }) ||
                    (!context.independentBlend &&
                     (attachment.channelMask != draw.channelMask || blendKey(attachment.blend) != blendKey(draw.blend))) ||
                    (attachment.blend.enabled && (attachment.blend.colorOperation > 4 || attachment.blend.alphaOperation > 4 ||
                                                  !blendFactor(attachment.blend.colorSource) || !blendFactor(attachment.blend.colorDestination) ||
                                                  !blendFactor(attachment.blend.alphaSource) || !blendFactor(attachment.blend.alphaDestination) ||
                                                  !(m_impl->context->formatProperties(native->storage->format).optimalTilingFeatures &
                                                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))))
                    return reject("Color attachments need separate passes");
                attachments.push_back({native->storage, nullptr, attachment.format, attachment.channelMask, attachment.blend});
            }
        }
        const auto targetInputsEnd = directProfile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        std::vector<DrawResources::Texture> textures;
        textures.reserve(draw.textures.size());
        std::vector<std::vector<std::uint8_t>> packedLayers; // CPU snapshots of non-resident array layers
        for (const auto &input: draw.textures) {
            auto texture = input;
            std::shared_ptr<ColorImage> resident;
            if (texture.rendered) {
                const auto native = std::dynamic_pointer_cast<const NativeImage>(texture.rendered->image());
                if (native && native->storage->context == m_impl->context && native->storage->version == native->version &&
                    native->storage->width == texture.width && native->storage->height == texture.height &&
                    (texture.renderedDepth ? nativeDepthFormat(native->storage->format)
                                           : native->storage->format == colorVkFormat(texture.renderedFormat)))
                    resident = native->storage;
                if (texture.renderedDepth || texture.renderedFormat == ColorFormat::R32Float) {
                    texture.r32Bytes = resident ? std::span<const std::uint8_t>{} : texture.rendered->resolve();
                    texture.r32Pitch = texture.unorm8Pitch;
                    texture.r32Map = texture.unorm8Map;
                    texture.unorm8 = {};
                } else if (texture.renderedFormat == ColorFormat::RG32Float) {
                    texture.rg32Bytes = resident ? std::span<const std::uint8_t>{} : texture.rendered->resolve();
                    texture.rg32Pitch = texture.unorm8Pitch;
                    texture.unorm8 = {};
                } else if (wordChannelFormat(texture.renderedFormat)) {
                    texture.halfBytes = resident ? std::span<const std::uint8_t>{} : texture.rendered->resolve();
                    texture.halfPitch = texture.unorm8Pitch;
                    texture.halfFormat = texture.renderedFormat;
                    texture.unorm8 = {};
                } else if (texture.renderedFormat == ColorFormat::RGBA32Float) {
                    texture.rgba32Bytes = resident ? std::span<const std::uint8_t>{} : texture.rendered->resolve();
                    texture.rgba32Pitch = texture.unorm8Pitch;
                    texture.unorm8 = {};
                } else if (texture.renderedFormat == ColorFormat::R11G11B10Float) {
                    texture.r11g11b10Bytes = resident ? std::span<const std::uint8_t>{} : texture.rendered->resolve();
                    texture.r11g11b10Pitch = texture.unorm8Pitch;
                    texture.unorm8 = {};
                } else
                    texture.unorm8 = resident ? std::span<const std::uint8_t>{} : texture.rendered->resolve();
                texture.unorm8Channels = 4;
                texture.r32 = {};
                if (!texture.renderedDepth)
                    texture.r32Bytes = {};
                texture.rgba32 = {};
            }
            std::shared_ptr<const LayerSet> layerSet;
            if (!texture.renderedLayers.empty()) {
                // Direct draws assemble the layers (and levels) into one image on the GPU: resident
                // ones by copy, the others from their CPU version. Otherwise pack a single level's
                // CPU versions into one tight snapshot.
                auto layerFormat = texture.renderedDepth ? VK_FORMAT_D32_SFLOAT : colorVkFormat(texture.renderedFormat);
                if (direct) {
                    auto &prepared = texture.renderedLayers.list()->prepared;
                    layerSet = std::static_pointer_cast<const LayerSet>(prepared);
                    if (!layerSet || !layerSet->current(m_impl->context.get(), texture.width, texture.height, texture.layers, texture.unorm8Pitch,
                                                        texture.renderedDepth ? layerSet->format : layerFormat)) {
                        // 16-bit depth layers stay so when one is an image. The others are converted.
                        if (texture.renderedDepth && std::ranges::any_of(texture.renderedLayers, [](const auto &readback) {
                                const auto native = std::dynamic_pointer_cast<const NativeImage>(readback->image());
                                return native && native->storage->format == VK_FORMAT_D16_UNORM;
                            }))
                            layerFormat = VK_FORMAT_D16_UNORM;
                        auto set = std::make_shared<LayerSet>();
                        set->context = m_impl->context.get();
                        set->width = texture.width;
                        set->height = texture.height;
                        set->layers = texture.layers;
                        set->pitch = texture.unorm8Pitch;
                        set->format = layerFormat;
                        set->entries.reserve(texture.renderedLayers.size());
                        for (std::size_t entry = 0; entry < texture.renderedLayers.size(); ++entry) {
                            const auto &readback = texture.renderedLayers[entry];
                            const auto level = unsigned(entry / texture.layers);
                            const auto native = std::dynamic_pointer_cast<const NativeImage>(readback->image());
                            if (native && native->storage->context == m_impl->context && native->storage->version == native->version &&
                                native->storage->width == std::max(1u, texture.width >> level) &&
                                native->storage->height == std::max(1u, texture.height >> level) &&
                                (texture.renderedDepth ? nativeDepthFormat(native->storage->format) &&
                                                                  depthTexels(native->storage->format) == depthTexels(layerFormat)
                                                       : native->storage->format == layerFormat)) {
                                set->entries.push_back({native->storage, native->version, native->storage, {}, {}});
                                continue;
                            }
                            if (texture.renderedLevels > 1 && native)
                                return reject("Rendered mip levels are no longer resident");
                            const std::span<const std::uint8_t> bytes = readback->resolve();
                            // Smaller levels have their own row pitch.
                            const auto elementBytes = texture.renderedDepth ? 4u : colorElementBytes(texture.renderedFormat);
                            const auto width = std::max(1u, texture.width >> level), height = std::max(1u, texture.height >> level);
                            const auto pitch = level ? bytes.size() / height : std::size_t(texture.unorm8Pitch) * elementBytes;
                            if (pitch < std::size_t(width) * elementBytes || pitch % elementBytes || pitch * height != bytes.size())
                                return reject("Invalid rendered mip level");
                            if (layerFormat == VK_FORMAT_D16_UNORM) {
                                auto words = std::make_shared<std::vector<std::uint8_t>>(bytes.size() / 2);
                                packDepth16(bytes, words->data());
                                const std::span<const std::uint8_t> packed(*words);
                                set->entries.push_back({nullptr, 0, std::move(words), packed, pitch / 2});
                                continue;
                            }
                            set->entries.push_back({nullptr, 0, readback, bytes, pitch});
                        }
                        layerSet = set;
                        prepared = std::move(set);
                    }
                }
                std::span<const std::uint8_t> packed;
                if (!direct) {
                    const auto elementBytes = texture.renderedDepth ? 4u : colorElementBytes(texture.renderedFormat);
                    const auto rowBytes = std::size_t(texture.width) * elementBytes;
                    auto &bytes = packedLayers.emplace_back();
                    bytes.reserve(rowBytes * texture.height * texture.renderedLayers.size());
                    for (const auto &layer: texture.renderedLayers) {
                        const auto &source = layer->resolve();
                        for (unsigned y = 0; y < texture.height; ++y) {
                            const auto *row = source.data() + std::size_t(y) * texture.unorm8Pitch * elementBytes;
                            bytes.insert(bytes.end(), row, row + rowBytes);
                        }
                    }
                    packed = bytes;
                }
                if (texture.renderedDepth || texture.renderedFormat == ColorFormat::R32Float) {
                    texture.r32Bytes = packed;
                    texture.r32Pitch = texture.width;
                    texture.r32Map = texture.unorm8Map;
                    texture.unorm8 = {};
                } else if (texture.renderedFormat == ColorFormat::RG32Float) {
                    texture.rg32Bytes = packed;
                    texture.rg32Pitch = texture.width;
                    texture.unorm8 = {};
                } else if (wordChannelFormat(texture.renderedFormat)) {
                    texture.halfBytes = packed;
                    texture.halfPitch = texture.width;
                    texture.halfFormat = texture.renderedFormat;
                    texture.unorm8 = {};
                } else if (texture.renderedFormat == ColorFormat::RGBA32Float) {
                    texture.rgba32Bytes = packed;
                    texture.rgba32Pitch = texture.width;
                    texture.unorm8 = {};
                } else if (texture.renderedFormat == ColorFormat::R11G11B10Float) {
                    texture.r11g11b10Bytes = packed;
                    texture.r11g11b10Pitch = texture.width;
                    texture.unorm8 = {};
                } else {
                    texture.unorm8 = packed;
                    texture.unorm8Pitch = texture.width;
                }
                texture.unorm8Channels = 4;
            }
            const bool residentArray = bool(layerSet);
            const auto compressedFormat = blockVkFormat(texture.blockFormat);
            if (compressedFormat != VK_FORMAT_UNDEFINED && !m_impl->context->blockTextures)
                return reject("Device lacks BC texture compression support");
            const auto textureFormat = compressedFormat != VK_FORMAT_UNDEFINED ? compressedFormat
                                       : resident                              ? (texture.renderedDepth ? depthTexels(resident->format) : resident->format)
                                       : residentArray ? (texture.renderedDepth ? depthTexels(layerSet->format) : colorVkFormat(texture.renderedFormat))
                                       : !texture.r32.empty() || !texture.r32Bytes.empty() ? VK_FORMAT_R32_SFLOAT
                                       : !texture.r11g11b10Bytes.empty()                   ? VK_FORMAT_B10G11R11_UFLOAT_PACK32
                                       : !texture.rg32Bytes.empty()                        ? VK_FORMAT_R32G32_SFLOAT
                                       : !texture.halfBytes.empty()                        ? colorVkFormat(texture.halfFormat)
                                       : texture.unorm8.empty()                            ? VK_FORMAT_R32G32B32A32_SFLOAT
                                       : texture.unorm8Channels == 1                       ? VK_FORMAT_R8_UNORM
                                       : texture.unorm8Channels == 2                       ? VK_FORMAT_R8G8_UNORM
                                                                                           : VK_FORMAT_R8G8B8A8_UNORM;
            const auto &format = m_impl->context->formatProperties(textureFormat);
            const auto r = texture.sampler.regs[0];
            const bool linear = ((r >> 9) & 7) == 1 || ((texture.binding.explicitLod || texture.binding.derivativeLod) && ((r >> 12) & 7) == 1);
            if (!(format.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ||
                (linear && !(format.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)))
                return reject("Host cannot sample float texture with requested filter");
            constexpr VkSamplerAddressMode address[]{VK_SAMPLER_ADDRESS_MODE_REPEAT,          VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                                     VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,   VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                                     VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                                                     VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
            constexpr VkBorderColor borderColors[]{VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK, VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
                                                   VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE, VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK};
            DrawResources::Texture uploaded;
            uploaded.snapshotOwner = m_impl->retainTextures ? texture.snapshotOwner : nullptr;
            uploaded.format = textureFormat;
            uploaded.binding = texture.binding.binding;
            uploaded.width = texture.width;
            uploaded.height = texture.height;
            uploaded.layers = texture.layers;
            uploaded.planar = texture.binding.planarPath && texture.binding.type == Latte::TextureType::TwoD;
            uploaded.array = uploaded.planar || texture.binding.type == Latte::TextureType::TwoDArray;
            uploaded.volume = texture.binding.type == Latte::TextureType::ThreeD;
            uploaded.cube = texture.binding.type == Latte::TextureType::Cube;
            uploaded.addressW = address[(r >> 6) & 7];
            uploaded.addressU = address[r & 7];
            uploaded.addressV = address[(r >> 3) & 7];
            uploaded.borderColor = borderColors[(r >> 22) & 3];
            if (((r >> 22) & 3) == 3) {
                const auto border = texture.sampler.border();
                if (border == std::array<float, 4>{0, 0, 0, 1})
                    uploaded.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
                else if (border == std::array<float, 4>{1, 1, 1, 1})
                    uploaded.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
            }
            uploaded.filter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
            uploaded.minFilter = uploaded.filter;
            uploaded.mips.reserve(texture.mips.size());
            for (const auto &mip: texture.mips)
                uploaded.mips.push_back(compressedFormat != VK_FORMAT_UNDEFINED ? std::as_bytes(mip.blocks)
                                        : !mip.r32.empty() ? std::as_bytes(mip.r32) : std::as_bytes(mip.rgba32));
            if (texture.binding.explicitLod || texture.binding.derivativeLod) {
                uploaded.filter = ((r >> 9) & 7) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                uploaded.minFilter = ((r >> 12) & 7) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                if (texture.binding.derivativeLod) {
                    const int bias = int(texture.sampler.regs[1]) >> 20;
                    uploaded.lodBias = float(bias) / 64.f;
                    if (std::abs(uploaded.lodBias) > m_impl->context->maxSamplerLodBias)
                        return reject("Sampler LOD bias exceeds the host device limit");
                }
                uploaded.mipFilter = ((r >> 17) & 3) == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
                if ((r >> 17) & 3) {
                    const auto extraLevels = std::max<std::size_t>(texture.mips.size(), texture.renderedLevels - 1);
                    uploaded.minLod = std::min(float(extraLevels), float(texture.sampler.regs[1] & 1023) / 64.f);
                    uploaded.maxLod = std::clamp(float((texture.sampler.regs[1] >> 10) & 1023) / 64.f, uploaded.minLod, float(extraLevels));
                }
            }
            uploaded.rendered = resident;
            uploaded.feedbackEpoch = texture.feedbackEpoch;
            uploaded.renderedLevels = layerSet ? texture.renderedLevels : 1u;
            uploaded.layerSet = std::move(layerSet);
            if (compressedFormat != VK_FORMAT_UNDEFINED) {
                const auto channel = [&](unsigned c) {
                    constexpr VkComponentSwizzle channels[]{VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,    VK_COMPONENT_SWIZZLE_B,
                                                            VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE};
                    auto selector = (texture.unorm8Map >> (24 - c * 8)) & 7;
                    return channels[selector < 6 ? selector : 4];
                };
                uploaded.components = {channel(0), channel(1), channel(2), channel(3)};
                uploaded.snapshot = std::as_bytes(texture.blocks);
                uploaded.sourcePitch = std::size_t((texture.width + 3) / 4) * blockElementBytes(compressedFormat);
                textures.push_back(std::move(uploaded));
                continue;
            }
            if (((resident || residentArray) && !texture.renderedDepth && texture.renderedFormat != ColorFormat::RGBA8) ||
                !texture.rgba32Bytes.empty() || !texture.rg32Bytes.empty() || !texture.halfBytes.empty() || !texture.r11g11b10Bytes.empty()) {
                const auto channel = [&](unsigned c) {
                    constexpr VkComponentSwizzle channels[]{VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,    VK_COMPONENT_SWIZZLE_B,
                                                            VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE};
                    const auto selected = (texture.unorm8Map >> (24 - c * 8)) & 7;
                    return channels[selected < 6 ? selected : 4];
                };
                uploaded.components = {channel(0), channel(1), channel(2), channel(3)};
                const bool packed = textureFormat == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
                uploaded.snapshot = packed                       ? std::as_bytes(texture.r11g11b10Bytes)
                                    : !texture.rg32Bytes.empty() ? std::as_bytes(texture.rg32Bytes)
                                    : !texture.halfBytes.empty() ? std::as_bytes(texture.halfBytes)
                                                                 : std::as_bytes(texture.rgba32Bytes);
                uploaded.sourcePitch = packed                       ? std::size_t(texture.r11g11b10Pitch) * 4
                                       : !texture.rg32Bytes.empty() ? std::size_t(texture.rg32Pitch) * 8
                                       : !texture.halfBytes.empty() ? std::size_t(texture.halfPitch) * colorElementBytes(texture.halfFormat)
                                                                    : std::size_t(texture.rgba32Pitch) * 16;
                textures.push_back(std::move(uploaded));
                continue;
            }
            if (texture.renderedDepth || !texture.r32.empty() || !texture.r32Bytes.empty()) {
                const auto channel = [&](unsigned c) {
                    constexpr VkComponentSwizzle channels[]{VK_COMPONENT_SWIZZLE_R,    VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
                                                            VK_COMPONENT_SWIZZLE_ONE,  VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE,
                                                            VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO};
                    return channels[(texture.r32Map >> (24 - c * 8)) & 7];
                };
                uploaded.components = {channel(0), channel(1), channel(2), channel(3)};
                uploaded.snapshot = texture.r32Bytes.empty() ? std::as_bytes(texture.r32) : std::as_bytes(texture.r32Bytes);
                uploaded.sourcePitch = std::size_t(texture.r32Bytes.empty() ? texture.width : texture.r32Pitch) * sizeof(float);
                textures.push_back(std::move(uploaded));
                continue;
            }
            if (!texture.unorm8.empty() || resident || residentArray) {
                const auto channel = [&](unsigned c) {
                    constexpr VkComponentSwizzle channels[]{VK_COMPONENT_SWIZZLE_R,    VK_COMPONENT_SWIZZLE_G,    VK_COMPONENT_SWIZZLE_B,
                                                            VK_COMPONENT_SWIZZLE_A,    VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE,
                                                            VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO};
                    const auto selector = (texture.unorm8Map >> (24 - c * 8)) & 7;
                    if (texture.unorm8Channels == 1 && selector < 3)
                        return VK_COMPONENT_SWIZZLE_R;
                    if (texture.unorm8Channels == 2 && selector == 2)
                        return VK_COMPONENT_SWIZZLE_ZERO;
                    if (texture.unorm8Channels < 4 && selector == 3)
                        return VK_COMPONENT_SWIZZLE_ONE;
                    return channels[selector];
                };
                uploaded.components = {channel(0), channel(1), channel(2), channel(3)};
                uploaded.snapshot = std::as_bytes(texture.unorm8);
                uploaded.sourcePitch = std::size_t(texture.unorm8Pitch) * texture.unorm8Channels;
                textures.push_back(std::move(uploaded));
                continue;
            }
            if (!texture.rgba32.empty()) {
                uploaded.snapshot = std::as_bytes(texture.rgba32);
                uploaded.sourcePitch = std::size_t(texture.width) * 4 * sizeof(float);
                textures.push_back(std::move(uploaded));
                continue;
            }
            uploaded.rgba.resize(std::size_t(texture.width) * texture.height * 4);
            for (unsigned y = 0; y < texture.height; ++y)
                for (unsigned x = 0; x < texture.width; ++x) {
                    const auto color = texture.texel(x, y);
                    std::copy(color.begin(), color.end(), uploaded.rgba.data() + (std::size_t(y) * texture.width + x) * 4);
                }
            textures.push_back(std::move(uploaded));
        }
        // Layout: registers [0, 1024), sampler borders and modes [1024, 1152), static uniform-block
        // references from 1152. Values past the references are never read, so they stay unset.
        const auto textureInputsEnd = directProfile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        // A direct draw writes its constants into the queued draw that keeps them for recording.
        std::shared_ptr<QueuedDraw> queued;
        std::unique_ptr<StageConstants> bundleStage;
        if (direct) {
            if (!m_impl->direct) {
                m_impl->direct = std::make_shared<DirectRenderer>(m_impl->context);
                static const bool recordThread = [] {
                    const auto *value = std::getenv("WEMU_NATIVE_RECORD_THREAD");
                    return !value || value[0] != '0';
                }();
                if (recordThread)
                    m_impl->direct->recorder = m_impl->recorder = std::make_shared<RecordQueue>();
            }
            queued = m_impl->direct->acquire();
        } else
            bundleStage = std::make_unique_for_overwrite<StageConstants>();
        auto &stage = queued ? *queued->constants : *bundleStage;
        auto &constants = stage.fragment, &vertexConstants = stage.vertex;
        const auto constantFloats = std::min<std::size_t>(constants.size(), std::max(draw.constants.size(), 1152 + draw.uniforms.size()));
        const auto vertexConstantFloats =
                draw.vertexStage.shader ? std::min<std::size_t>(vertexConstants.size(),
                                                                std::max(draw.vertexStage.constants.size(), 1152 + draw.vertexStage.uniforms.size()))
                                        : 0;
        // Registers a program never reads stay unset too: most titles read uniform blocks.
        const auto stageConstants = [](std::array<float, Latte::kStageConstantFloats> &values, std::size_t floats, std::span<const float> registers,
                                       unsigned used, std::span<const float> uniforms) {
            const auto copied = std::min<std::size_t>(registers.size(), std::size_t(used) * 4);
            std::copy_n(registers.begin(), copied, values.begin());
            std::fill(values.begin() + std::ptrdiff_t(copied), values.begin() + std::ptrdiff_t(std::min<std::size_t>(std::size_t(used) * 4, 1024)),
                      0.f);
            std::fill(values.begin() + 1024, values.begin() + std::ptrdiff_t(std::min<std::size_t>(floats, 1152)), 0.f);
            std::copy(uniforms.begin(), uniforms.end(), values.begin() + 1152);
            if (floats > 1152 + uniforms.size())
                std::fill(values.begin() + std::ptrdiff_t(1152 + uniforms.size()), values.begin() + std::ptrdiff_t(floats), 0.f);
        };
        if (draw.vertexStage.shader)
            stageConstants(vertexConstants, vertexConstantFloats, draw.vertexStage.constants, draw.vertexStage.shader->constantRegisters,
                           draw.vertexStage.uniforms);
        stageConstants(constants, constantFloats, draw.constants, draw.shader.constantRegisters, draw.uniforms);
        for (const auto &texture: draw.textures) {
            const auto border = texture.sampler.border();
            const auto slot = texture.binding.binding - (texture.binding.binding > 17 ? 18 : 1);
            auto *stageConstants = texture.binding.binding > 17 ? vertexConstants.data() : constants.data();
            std::copy(border.begin(), border.end(), stageConstants + 1024 + std::size_t(slot) * 4);
            const auto offset = 1088 + slot * 4;
            const auto sampler = texture.sampler.regs[0];
            stageConstants[offset] = float(sampler & 7);
            stageConstants[offset + 1] = float((sampler >> 3) & 7);
            stageConstants[offset + 2] =
                    float(((sampler >> 9) & 7) | (texture.binding.srgb ? unsigned(Latte::kSrgbTexture) : 0u) |
                          (texture.binding.planarPath && texture.binding.type == Latte::TextureType::TwoD ? unsigned(Latte::kPlanarTexture) : 0u));
            // Comparison functions are nonnegative. Ordinary 2D samples use
            // the negative sentinel for single-level programmable borders.
            stageConstants[offset + 3] = shaderBorder[texture.binding.binding] ? -1.f
                                         : texture.binding.sizeQuery           ? float(texture.viewLevels)
                                                                               : float((sampler >> 26) & 7);
        }
        std::vector<RasterDraw::Vertex> expandedVertices;
        if (stride && !direct) {
            // Cached bundles keep the full vertex layout.
            expandedVertices.resize(vertices);
            for (std::size_t v = 0; v < vertices; ++v) {
                std::copy(compactAttributeDefaults.begin(), compactAttributeDefaults.end(), expandedVertices[v].inputs.begin());
                std::copy_n(draw.vertexStage.attributes.begin() + std::ptrdiff_t(v * stride), stride, expandedVertices[v].inputs.begin());
            }
            draw.vertices = expandedVertices;
            draw.vertexStage.attributes = {};
            draw.vertexStage.attributeStride = 0;
        }
        if (direct) {
            const auto started = directProfile ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            const auto boundTextures = draw.textures;
            const auto shaderHash = draw.shader.sourceHash;
            queued->vertex = vertex;
            queued->fragment = fragment;
            queued->constantFloats = constantFloats;
            queued->vertexConstantFloats = vertexConstantFloats;
            queued->constantRegisters = draw.shader.constantRegisters;
            queued->shaderHash = shaderHash;
            queued->targetSource = targetSource;
            queued->targetSnapshot = targetSnapshot;
            queued->depthSource = depthSource;
            queued->overwriteTarget = overwriteTarget;
            queued->supersedes = draw.supersedesTarget;
            queued->targetClear = targetClear;
            queued->fusedFragment = std::move(fusedFragment);
            queued->fused = std::move(attachments);
            queued->draw.emplace(std::move(draw)); // the inputs as finally resolved above
            keepInputs(*queued, boundTextures, std::move(textures));
            auto result = m_impl->direct->queue(std::move(queued));
            if (directProfile) {
                const auto end = std::chrono::steady_clock::now();
                const auto us = [](auto first, auto last) { return std::chrono::duration_cast<std::chrono::microseconds>(last - first).count(); };
                if (us(t0, end) >= 100)
                    Utils::Log::error("[NATIVE_BACKEND_PROFILE] ps={:016X} total_us={} modules_us={} context_us={} inputs_us={} direct_us={} "
                                      "depth_us={} target_us={} textures_us={} constants_us={}",
                                      shaderHash, us(t0, end), us(t0, t1), us(t1, t2), us(t2, started), us(started, end),
                                      us(t2, depthInputsEnd), us(depthInputsEnd, targetInputsEnd), us(targetInputsEnd, textureInputsEnd),
                                      us(textureInputsEnd, started));
            }
            ++m_impl->completed;
            return result;
        }
        if (m_impl->direct)
            m_impl->direct->flushQueued(); // keep queue order: bundle commands follow earlier direct draws
        Impl::ResourceKey key;
        key.pipeline = {vertex->id, fragment->id, {}, draw.channelMask};
        key.pipeline.blend = blendKey(draw.blend);
        key.pipeline.depth = depthKey(draw.depth);
        key.pipeline.depthBias = draw.depthBias.enabled;
        key.pipeline.topology = unsigned(draw.topology);
        key.pipeline.colorFormat = unsigned(draw.colorFormat);
        key.pipeline.cull = unsigned(draw.cullFront) | (unsigned(draw.cullBack) << 1) | (unsigned(draw.frontFaceClockwise) << 2);
        key.width = draw.width;
        key.height = draw.height;
        key.overwriteTarget = overwriteTarget;
        key.depthWidth = draw.depth.test ? draw.depth.width : 0;
        key.depthHeight = draw.depth.test ? draw.depth.height : 0;
        key.depthPitch = draw.depth.test ? draw.depth.pitch : 0;
        key.pitch = draw.pitch;
        key.vertexCapacity = std::bit_ceil(draw.vertices.size());
        key.indexCapacity = draw.indices.empty() ? 0 : std::bit_ceil(draw.indices.size());
        std::uint64_t depthTransferBytes{}, privateTextureBytes{}, incomingSharedBytes{};
        for (const auto &texture: textures) {
            if (texture.snapshotOwner && !texture.snapshot.empty() && !texture.rendered)
                incomingSharedBytes += texture.bytes() * 2;
            else {
                privateTextureBytes += texture.bytes();
                if (texture.format == VK_FORMAT_R32_SFLOAT)
                    depthTransferBytes += texture.bytes();
            }
        }
        const auto estimatedBytes = (depthOnly(draw) ? 0 : std::uint64_t(draw.target.size()) * 3) + privateTextureBytes * 2 + depthTransferBytes +
                                    std::uint64_t(key.vertexCapacity) * sizeof(RasterDraw::Vertex) +
                                    std::uint64_t(key.indexCapacity) * sizeof(std::uint32_t) + sizeof(constants) +
                                    (draw.vertexStage.shader ? sizeof(vertexConstants) : 0) +
                                    (draw.depth.test ? draw.depth.target.size_bytes() * 3 : 0);
        key.pipeline.bindings.reserve(textures.size());
        key.textureShape.reserve(textures.size() * 23);
        for (const auto &texture: textures) {
            key.pipeline.bindings.push_back(texture.binding);
            key.textureShape.insert(key.textureShape.end(), {texture.width,
                                                             texture.height,
                                                             texture.layers,
                                                             unsigned(texture.array),
                                                             unsigned(texture.format),
                                                             unsigned(texture.components.r),
                                                             unsigned(texture.components.g),
                                                             unsigned(texture.components.b),
                                                             unsigned(texture.components.a),
                                                             unsigned(texture.addressU),
                                                             unsigned(texture.addressV),
                                                             unsigned(texture.filter),
                                                             unsigned(texture.volume),
                                                             unsigned(texture.addressW),
                                                             unsigned(texture.borderColor),
                                                             unsigned(texture.cube),
                                                             unsigned(texture.mips.size()),
                                                             unsigned(texture.minFilter),
                                                             unsigned(texture.mipFilter),
                                                             std::bit_cast<unsigned>(texture.minLod),
                                                             std::bit_cast<unsigned>(texture.maxLod),
                                                             std::bit_cast<unsigned>(texture.lodBias),
                                                             unsigned(texture.snapshotOwner && !texture.snapshot.empty() && !texture.rendered)});
        }
        const auto t3 = std::chrono::steady_clock::now();
        RasterResult result;
        std::chrono::steady_clock::time_point t4, t5;
        bool reused = false;
        {
            auto it = m_impl->resources.lower_bound(key);
            // Reuse any free matching bundle before forcing a live surface onto
            // the CPU. Search past holes left by eviction before allocating.
            // chainSlot is last in the key so matching bundles are contiguous.
            static const bool preserve = [] {
                const auto *preserveImages = std::getenv("WEMU_NATIVE_PRESERVE_IMAGES");
                return !preserveImages || preserveImages[0] != '0';
            }();
            // Keeping every live output resident can allocate thousands of identical
            // bundles for small lighting passes. Retain a short version chain, then
            // materialize its oldest output and reuse the existing allocations.
            static const std::size_t maxLiveVersions = [] {
                const auto *value = std::getenv("WEMU_NATIVE_LIVE_VERSIONS");
                return value ? std::max<std::size_t>(1, std::strtoull(value, nullptr, 10)) : std::size_t{8};
            }();
            const auto ownsInput = [&](const auto &resources) {
                // Sampled aliases already copy before attachment writes. The
                // attachment inputs themselves need a separate destination.
                return (targetSource && resources.ownsImage(targetSource)) || (depthSource && resources.ownsImage(depthSource));
            };
            auto recyclable = m_impl->resources.end(), busy = m_impl->resources.end();
            unsigned freeSlot{}, matching{};
            for (; it != m_impl->resources.end(); ++it) {
                if (!it->first.sameDraw(key)) {
                    it = m_impl->resources.end();
                    break;
                }
                ++matching;
                if (!ownsInput(*it->second.value)) {
                    if (!preserve || !it->second.value->needsReadbackPreservation()) {
                        // Refreshing a bundle the GPU still executes would stall the CPU on its
                        // fence; keep looking for an idle one and grow the chain instead.
                        if (it->second.value->idle())
                            break;
                        if (busy == m_impl->resources.end())
                            busy = it;
                    } else if (recyclable == m_impl->resources.end() || it->second.used < recyclable->second.used)
                        recyclable = it;
                }
                if (it->first.chainSlot == freeSlot)
                    ++freeSlot;
            }
            if (it == m_impl->resources.end() && busy != m_impl->resources.end() && matching >= maxLiveVersions)
                it = busy;
            if (it == m_impl->resources.end() && matching >= maxLiveVersions && recyclable != m_impl->resources.end())
                it = recyclable; // refresh() saves outstanding versions before overwriting.
            key.chainSlot = freeSlot;
            static const std::size_t maxEntries = [] {
                const auto *value = std::getenv("WEMU_NATIVE_CACHE_ENTRIES");
                return value ? std::max<std::size_t>(16, std::strtoull(value, nullptr, 10)) : std::size_t{384};
            }();
            static const std::uint64_t budget = [] {
                const auto *value = std::getenv("WEMU_NATIVE_CACHE_MB");
                return (value ? std::max<std::uint64_t>(128, std::strtoull(value, nullptr, 10)) : 2560ull) * 1024 * 1024;
            }();
            // Count each shared image once, including images evicted from the
            // texture cache but still held by draw bundles. Reserve a worst-case
            // upload for the incoming snapshots on both allocation and refresh.
            while (!m_impl->resources.empty() && ((it == m_impl->resources.end() && m_impl->resources.size() >= maxEntries) ||
                                                  m_impl->cachedBytes + (it == m_impl->resources.end() ? estimatedBytes : 0) + incomingSharedBytes +
                                                                  m_impl->context->textureMemory->bytes.load(std::memory_order_relaxed) >
                                                          budget)) {
                auto oldest = m_impl->resources.end();
                for (auto candidate = m_impl->resources.begin(); candidate != m_impl->resources.end(); ++candidate)
                    if (candidate != it && (oldest == m_impl->resources.end() || candidate->second.used < oldest->second.used))
                        oldest = candidate;
                if (oldest == m_impl->resources.end())
                    break;
                if (timing)
                    Utils::Log::error("[NATIVE_CACHE_EVICT] entries={} bytes={} incoming={} shared_bytes={} victim_bytes={}",
                                      m_impl->resources.size(), m_impl->cachedBytes, estimatedBytes,
                                      m_impl->context->textureMemory->bytes.load(std::memory_order_relaxed), oldest->second.bytes);
                oldest->second.value->finishPending();
                m_impl->cachedBytes -= oldest->second.bytes;
                m_impl->resources.erase(oldest);
            }
            if (it == m_impl->resources.end()) {
                auto resources = std::make_shared<DrawResources>(m_impl->context);
                resources->initialize(*vertex, *fragment, constants, vertexConstants, constantFloats, vertexConstantFloats, textures, draw,
                                      targetSource, depthSource, overwriteTarget);
                it = m_impl->resources.emplace(std::move(key), Impl::ResourceEntry{std::move(resources), estimatedBytes, ++m_impl->resourceClock})
                             .first;
                m_impl->cachedBytes += estimatedBytes;
            } else {
                reused = true;
                ++m_impl->resourceHits;
                it->second.used = ++m_impl->resourceClock;
                const auto oldTextures = it->second.value->retainedTextures;
                const auto oldBytes = it->second.value->retainedTextureBytes;
                if (it->second.value->refresh(constants, vertexConstants, constantFloats, vertexConstantFloats, textures, draw,
                                              m_impl->retainTextures, targetSource, depthSource))
                    ++m_impl->retainedTargets;
                m_impl->retainedTextures += it->second.value->retainedTextures - oldTextures;
                m_impl->retainedTextureBytes += it->second.value->retainedTextureBytes - oldBytes;
            }
            // Render into the surface's current image instead of copying it into this bundle's
            // image first (a full-target copy per draw otherwise). Excluded when the draw also
            // samples that image, which would turn the attachment into a feedback loop.
            static const bool adoptTargets = [] {
                const auto *value = std::getenv("WEMU_NATIVE_ADOPT_TARGETS");
                return !value || value[0] != '0';
            }();
            auto &bundle = *it->second.value;
            if (adoptTargets && draw.supersedesTarget && targetSource && targetSnapshot && !overwriteTarget && !depthOnly(draw) && bundle.color() &&
                bundle.color() != targetSource &&
                std::none_of(textures.begin(), textures.end(), [&](const auto &texture) { return texture.rendered == targetSource; })) {
                DrawResources *owner = nullptr;
                for (auto &[ownerKey, entry]: m_impl->resources)
                    if (entry.value->color() == targetSource) {
                        owner = entry.value.get();
                        break;
                    }
                bundle.adopt(targetSource, owner);
                ++m_impl->adoptedTargets;
            }
            t4 = std::chrono::steady_clock::now();
            // Fragment/alpha counters are not measured by this backend yet.
            result = it->second.value->execute(draw, deferReadback, targetSource, m_impl->lazyReadback, targetSnapshot, depthSource);
            t5 = std::chrono::steady_clock::now();
        }
        if (targetSource)
            ++m_impl->residentTargetCopies;
        if (timing) {
            const auto micros = [](auto begin, auto end) { return std::chrono::duration_cast<std::chrono::microseconds>(end - begin).count(); };
            const auto region = targetSource ? VkRect2D{{0, 0}, {draw.width, draw.height}} : readbackRegion(draw);
            Utils::Log::error("[NATIVE_TIMING] target={}x{} textures={} vertices={} reused={} cached={} hits={} retained_targets={} "
                              "shader_us={} context_us={} texture_us={} setup_us={} execute_us={} teardown_us={} readback_bytes={} "
                              "retained_textures={} retained_texture_bytes={} deferred={} resident_texture_copies={} resident_target_copies={} "
                              "readback_transfers={} direct_texture_bindings={} direct_texture_bytes={} target_upload_transfers={} "
                              "target_copy_transfers={} full_overwrite_draws={} queue_submissions={} submitted_commands={} submission_waits={} "
                              "shared_texture_uploads={} shared_texture_hits={} shared_texture_bytes={}",
                              draw.width, draw.height, textures.size(), draw.vertices.size(), reused, m_impl->resources.size(), m_impl->resourceHits,
                              m_impl->retainedTargets, micros(t0, t1), micros(t1, t2), micros(t2, t3), micros(t3, t4), micros(t4, t5),
                              micros(t5, std::chrono::steady_clock::now()),
                              m_impl->lazyReadback && deferReadback
                                      ? 0
                                      : std::uint64_t(region.extent.width) * region.extent.height * colorElementBytes(draw.colorFormat),
                              m_impl->retainedTextures, m_impl->retainedTextureBytes, deferReadback, residentTextureCopies(),
                              m_impl->residentTargetCopies, readbackTransfers(), directTextureBindings(), directTextureBytes(),
                              m_impl->context->targetUploadTransfers, m_impl->context->targetCopyTransfers, m_impl->context->fullOverwriteDraws,
                              queueSubmissions(), submittedCommandBuffers(), submissionWaits(), sharedTextureUploads(), sharedTextureHits(),
                              sharedTextureBytes());
        }
        ++m_impl->completed;
        return result;
    }
} // namespace Core::Gfx
