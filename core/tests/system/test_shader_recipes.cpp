#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "gfx/LatteProgram.hpp"
#include "gfx/LatteShaderLowering.hpp"
#include "gfx/ShaderRecipes.hpp"
#include "gfx/VulkanRasterBackend.hpp"

using namespace Core::Gfx;
using namespace Core::Gfx::Latte;

namespace {
    // Private like the shader cache directory it stands for.
    struct Directory {
            std::string path;
            Directory()
            {
                std::string name = std::filesystem::temp_directory_path() / "wemu-recipes-XXXXXX";
                path = ::mkdtemp(name.data());
            }
            ~Directory() { std::filesystem::remove_all(path); }
            std::string file() const { return path + "/" + ShaderRecipes::filename("game.rpx"); }
    };

    // SAMPLE (or one of its forms) of texture 0 into R0, exported.
    std::vector<std::uint32_t> samplingProgram(std::uint32_t operation = 0x13u)
    {
        return {2, 1u << 23, 0, (0x28u << 23) | (1u << 21) | 0x688u, operation, 0x30000000u | (0x688u << 9), 1u << 23, 0};
    }
    // Position and parameter 0 exported from R1.
    std::vector<std::uint32_t> vertexProgram()
    {
        return {(1u << 15) | (1u << 13) | 60u, (0x28u << 23) | 0x688u, (1u << 15) | (2u << 13), (0x28u << 23) | (1u << 21) | 0x688u};
    }

    ModuleRecipe pixelModule(std::uint32_t operation = 0x13u)
    {
        const std::array types{TextureType::TwoDSrgb};
        const auto shader = lowerFragmentShader(*decodeProgram(samplingProgram(operation)), types);
        EXPECT_TRUE(shader) << shader.error;
        return {ShaderStage::Fragment, shader.recipe, {.fixedDepthBits = 24, .alphaTested = true}};
    }
    ModuleRecipe vertexModule()
    {
        const auto shader = lowerVertexShader(*decodeProgram(vertexProgram()));
        EXPECT_TRUE(shader) << shader.error;
        return {ShaderStage::Vertex, shader.recipe, {}};
    }
    void expectSame(const ModuleRecipe &a, const ModuleRecipe &b)
    {
        EXPECT_EQ(a.stage, b.stage);
        EXPECT_EQ(a.variant, b.variant);
        ASSERT_EQ(bool(a.lowering), bool(b.lowering));
        if (a.lowering)
            EXPECT_EQ(*a.lowering, *b.lowering);
    }
} // namespace

TEST(ShaderRecipesTest, LoweringARecipeAgainGivesTheSameShader)
{
    const auto program = decodeProgram(samplingProgram());
    const std::array types{TextureType::TwoDArray};
    const std::array slots{0u};
    const auto vertex = lowerVertexShader(*decodeProgram(vertexProgram()), {}, 64);
    const std::vector<FragmentShader> shaders{
            lowerFragmentShader(*program, types, true, 0, 3, 0x100u | (2u << 12), 5),
            lowerReferenceColor(*program, types, 0, 32),
            lowerColorExports(*program, types, slots),
            vertex,
            withVertexIndexAttribute(vertex, 2),
    };
    for (const auto &shader: shaders) {
        ASSERT_TRUE(shader) << shader.error;
        ASSERT_TRUE(shader.recipe);
        const auto again = lowerAgain(*shader.recipe);
        ASSERT_TRUE(again) << again.error;
        EXPECT_EQ(again.source, shader.source);
        EXPECT_EQ(*again.recipe, *shader.recipe);
    }
    EXPECT_FALSE(lowerFragmentShader(*decodeProgram({1, 2, 3})).recipe);
}

TEST(ShaderRecipesTest, KeepsRecipesAcrossSessions)
{
    const Directory directory;
    const ModuleRecipe pixel = pixelModule(), vertex = vertexModule(), assembled{ShaderStage::Vertex, nullptr, {}};
    std::uint64_t pixelName{}, vertexName{}, assembledName{};
    {
        ShaderRecipes recipes(directory.path, "game.rpx", true);
        ASSERT_TRUE(recipes.recording());
        pixelName = recipes.addModule(pixel);
        vertexName = recipes.addModule(vertex);
        assembledName = recipes.addModule(assembled);
        EXPECT_EQ(recipes.addModule(pixel), pixelName);
        recipes.addPipeline({vertexName, pixelName, {1, 2, 3}});
        recipes.addPipeline({vertexName, pixelName, {1, 2, 3}});
        recipes.addPipeline({assembledName, pixelName, {}});
        // Another session of the same game plays, but does not record.
        EXPECT_FALSE(ShaderRecipes(directory.path, "game.rpx", true).recording());
        EXPECT_EQ(ShaderRecipes(directory.path, "game.rpx", false).pipelines(), recipes.pipelines());
    }
    const auto size = std::filesystem::file_size(directory.file());
    ShaderRecipes recipes(directory.path, "game.rpx", true);
    EXPECT_EQ(recipes.damagedRecords(), 0u);
    EXPECT_EQ(recipes.bytes(), size);
    ASSERT_EQ(recipes.modules().size(), 3u);
    expectSame(recipes.modules().at(pixelName), pixel);
    expectSame(recipes.modules().at(vertexName), vertex);
    expectSame(recipes.modules().at(assembledName), assembled);
    EXPECT_EQ(recipes.pipelines(), (std::vector<PipelineRecipe>{{vertexName, pixelName, {1, 2, 3}}, {assembledName, pixelName, {}}}));
    recipes.addPipeline({vertexName, pixelName, {1, 2, 3}});
    EXPECT_EQ(std::filesystem::file_size(directory.file()), size); // nothing new to write
    EXPECT_TRUE(ShaderRecipes(directory.path, "other.rpx", false).pipelines().empty());
}

TEST(ShaderRecipesTest, LeavesOutDamagedRecordsOnly)
{
    const Directory directory;
    std::uint64_t vertex{}, first{}, second{};
    {
        ShaderRecipes recipes(directory.path, "game.rpx", true);
        vertex = recipes.addModule(vertexModule());
        first = recipes.addModule(pixelModule(0x13u));
        second = recipes.addModule(pixelModule(0x11u));
        recipes.addPipeline({vertex, first, {7}});
        recipes.addPipeline({vertex, second, {7}});
    }
    std::string intact;
    {
        std::ifstream file(directory.file(), std::ios::binary);
        intact.assign(std::istreambuf_iterator<char>(file), {});
    }
    const auto rewrite = [&](const std::string &bytes) {
        std::ofstream(directory.file(), std::ios::binary | std::ios::trunc) << bytes;
    };
    // Whatever single byte is wrong, reading ends well and keeps only what still matches its name.
    for (std::size_t at = 0; at < intact.size(); at += 3) {
        auto bytes = intact;
        bytes[at] = char(bytes[at] ^ 0x41);
        rewrite(bytes);
        const ShaderRecipes recipes(directory.path, "game.rpx", false);
        EXPECT_GT(recipes.damagedRecords(), 0u) << at;
        EXPECT_LT(recipes.pipelines().size() + recipes.modules().size(), 5u) << at;
        for (const auto &pipeline: recipes.pipelines()) {
            EXPECT_TRUE(recipes.modules().contains(pipeline.vertex)) << at;
            EXPECT_TRUE(recipes.modules().contains(pipeline.fragment)) << at;
        }
    }
    // A session that died while writing leaves half a record: the next one writes over it.
    rewrite(intact.substr(0, intact.size() - 5));
    {
        ShaderRecipes recipes(directory.path, "game.rpx", true);
        ASSERT_TRUE(recipes.recording());
        EXPECT_EQ(recipes.pipelines().size(), 1u);
        recipes.addPipeline({vertex, second, {7}});
    }
    EXPECT_EQ(ShaderRecipes(directory.path, "game.rpx", false).pipelines().size(), 2u);
    EXPECT_EQ(std::filesystem::file_size(directory.file()), intact.size());
    // Any other file is replaced rather than extended.
    rewrite("not a recipe file");
    EXPECT_TRUE(ShaderRecipes(directory.path, "game.rpx", false).modules().empty());
    {
        ShaderRecipes recipes(directory.path, "game.rpx", true);
        recipes.addModule(vertexModule());
    }
    EXPECT_EQ(ShaderRecipes(directory.path, "game.rpx", false).modules().size(), 1u);
}

TEST(ShaderRecipesTest, RefusesAForeignDirectory)
{
    const Directory directory;
    std::filesystem::permissions(directory.path, std::filesystem::perms::all);
    EXPECT_FALSE(ShaderRecipes(directory.path, "game.rpx", true).recording());
    EXPECT_FALSE(std::filesystem::exists(directory.file()));
    EXPECT_FALSE(ShaderRecipes("", "game.rpx", true).recording());
}

TEST(ShaderRecipesTest, PreparesWhatASessionDrew)
{
    if (!std::getenv("WEMU_TEST_VULKAN") || !SpirvCompiler::available())
        GTEST_SKIP() << "set WEMU_TEST_VULKAN=1";
    const Directory directory;
    const auto previous = std::getenv("WEMU_SHADER_CACHE_DIR") ? std::optional<std::string>(std::getenv("WEMU_SHADER_CACHE_DIR")) : std::nullopt;
    ::setenv("WEMU_SHADER_CACHE_DIR", directory.path.c_str(), 1);
    const auto shader = lowerFragmentShader(*decodeProgram(samplingProgram(0x11u)));
    ASSERT_TRUE(shader) << shader.error;
    const std::array<float, 4> texel{.1f, .2f, .3f, 1};
    std::array<RasterDraw::Vertex, 1> vertices{{{.5f, .5f, {}}}};
    std::vector<std::uint8_t> target(4);
    RasterDraw::Texture texture{shader.textures[0], 1, 1, {}, [](unsigned, unsigned) { return std::array<float, 4>{}; }};
    texture.rgba32 = texel;
    RasterDraw draw{shader, vertices, {}, std::span{&texture, 1}, target, 1, 1, 1, {0, 0, 1, 1}, 15, {}};
    draw.topology = RasterDraw::Topology::Points;
    {
        VulkanRasterBackend::recordRecipesOf("game.rpx");
        VulkanRasterBackend backend;
        VulkanRasterBackend::recordRecipesOf({});
        ASSERT_TRUE(backend.render(draw)) << backend.lastError();
        draw.blend.enabled = true;
        ASSERT_TRUE(backend.render(draw)) << backend.lastError();
        ASSERT_TRUE(backend.render(draw)) << backend.lastError();
    }
    const auto compiled = [&] {
        std::vector<std::string> names;
        for (const auto &entry: std::filesystem::directory_iterator(directory.path))
            if (entry.path().extension() == ".spv")
                names.push_back(entry.path().filename());
        std::ranges::sort(names);
        return names;
    };
    const auto played = compiled();
    EXPECT_EQ(played.size(), 2u);
    for (const auto &name: played)
        std::filesystem::remove(directory.path + "/" + name);

    const ShaderRecipes recipes(directory.path, "game.rpx", false);
    EXPECT_EQ(recipes.damagedRecords(), 0u);
    ASSERT_EQ(recipes.pipelines().size(), 2u); // the blended draw was drawn twice
    {
        VulkanRasterBackend backend;
        const auto stopped = backend.prepare(recipes, recipes.pipelines().size(), 1, [](std::size_t, std::size_t) { return false; });
        EXPECT_EQ(stopped.total, 2u);
        std::size_t shown = 0;
        const auto prepared = backend.prepare(recipes, recipes.pipelines().size(), 4, [&](std::size_t done, std::size_t total) {
            EXPECT_GE(done, shown);
            EXPECT_EQ(total, 2u);
            shown = done;
            return true;
        });
        EXPECT_EQ(prepared.done, 2u);
        EXPECT_EQ(prepared.failed, 0u);
        EXPECT_EQ(shown, 2u);
    }
    EXPECT_EQ(compiled(), played); // the very files a session looks for
    if (previous)
        ::setenv("WEMU_SHADER_CACHE_DIR", previous->c_str(), 1);
    else
        ::unsetenv("WEMU_SHADER_CACHE_DIR");
}
