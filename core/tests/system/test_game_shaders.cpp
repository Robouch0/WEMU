#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "gfx/GameShaders.hpp"
#include "gfx/LatteShaderLowering.hpp"

using namespace Core::Gfx;
using namespace Core::Gfx::Latte;

namespace {
    using Bytes = std::vector<std::uint8_t>;
    using Words = std::vector<std::uint32_t>;

    void put(Bytes &data, std::size_t at, std::uint32_t value, bool little = false)
    {
        if (data.size() < at + 4)
            data.resize(at + 4);
        for (unsigned i = 0; i < 4; ++i)
            data[at + i] = std::uint8_t(value >> (little ? i * 8 : 24 - i * 8));
    }
    // Position and parameter 0 exported from R1; `variation` only makes programs differ.
    Words vertexProgram(std::uint32_t variation = 0x688u)
    {
        return {(1u << 15) | (1u << 13) | 60u, (0x28u << 23) | 0x688u, (1u << 15) | (2u << 13), (0x28u << 23) | (1u << 21) | variation};
    }
    // SAMPLE of texture 0 with these coordinates, exported.
    Words pixelProgram(std::uint32_t coordinates = 4u << 26, std::uint32_t normalized = 0x70000000u)
    {
        return {2, 1u << 23, 0, (0x28u << 23) | (1u << 21) | 0x688u, 0x13u, normalized | (0x688u << 9), (1u << 23) | coordinates, 0};
    }
    // GX2VertexShader with three attributes, GX2PixelShader with two interpolants.
    Bytes vertexStructure(std::uint32_t size, std::uint32_t program, bool little = false)
    {
        Bytes data(0x134);
        put(data, 0x40, 3, little);
        put(data, 0xD0, size, little);
        put(data, 0xD4, program, little);
        put(data, 0xD8, 1, little);
        return data;
    }
    Bytes pixelStructure(std::uint32_t size, std::uint32_t program, bool little = false)
    {
        Bytes data(0xE8);
        put(data, 8, 0x100 | 5u << 10, little); // position in R5
        put(data, 12, 0x100 | 0x800 | 7u << 12, little); // facing in R7, all bits
        put(data, 0x10, 2, little);
        put(data, 0x18, 0x1000, little); // the second interpolant is linear
        put(data, 0x94, 0xF0FF, little); // three targets
        put(data, 0xA4, size, little);
        put(data, 0xA8, program, little);
        put(data, 0xAC, 1, little);
        return data;
    }
    void append(Bytes &data, const Bytes &more) { data.insert(data.end(), more.begin(), more.end()); }
    void append(Bytes &data, const Words &program)
    {
        for (const auto word: program)
            put(data, data.size(), word, true);
    }

    // Every vertex shader, then every pixel shader.
    Bytes gfdOf(const std::vector<Words> &vertices, const std::vector<Words> &pixels)
    {
        Bytes data(32);
        std::copy_n("Gfx2", 4, data.begin());
        put(data, 4, 32);
        const auto block = [&](std::uint32_t type, const Bytes &content) {
            const auto at = data.size();
            data.resize(at + 32);
            std::copy_n("BLK{", 4, data.begin() + std::ptrdiff_t(at));
            put(data, at + 4, 32);
            put(data, at + 16, type);
            put(data, at + 20, std::uint32_t(content.size()));
            append(data, content);
        };
        const auto microcode = [](const Words &program) {
            Bytes content;
            append(content, program);
            return content;
        };
        for (const auto &vertex: vertices) {
            block(3, vertexStructure(std::uint32_t(vertex.size() * 4), 0));
            block(2, Bytes(12)); // padding
            block(5, microcode(vertex));
        }
        for (const auto &pixel: pixels) {
            block(6, pixelStructure(std::uint32_t(pixel.size() * 4), 0));
            block(7, microcode(pixel));
        }
        block(1, {});
        return data;
    }
    Bytes gfd(const Words &vertex, const Words &pixel) { return gfdOf({vertex}, {pixel}); }
    Bytes fsha(const Words &vertex, const Words &pixel)
    {
        Bytes data(64);
        std::copy_n("FSHA", 4, data.begin());
        const auto first = data.size();
        append(data, vertexStructure(std::uint32_t(vertex.size() * 4), 0));
        const auto second = data.size();
        append(data, pixelStructure(std::uint32_t(pixel.size() * 4), 0));
        const auto entry = data.size(); // vertex, geometry and pixel structures of a program
        put(data, entry, std::uint32_t(first - entry));
        put(data, entry + 4, 0);
        put(data, entry + 8, std::uint32_t(second - entry - 8));
        data.resize((data.size() + 0xFF) & ~std::size_t{0xFF});
        put(data, first + 0xD4, std::uint32_t(data.size() - first - 0xD4));
        append(data, vertex);
        put(data, second + 0xA8, std::uint32_t(data.size() - second - 0xA8));
        append(data, pixel);
        put(data, 12, std::uint32_t(data.size()));
        return data;
    }
    // `others`: pixel programs of more variations, whose vertex program is the first one again.
    Bytes archive(const Words &vertex, const Words &pixel, const std::vector<Words> &others = {})
    {
        Bytes data(24 + 8);
        std::copy_n("BAHS", 4, data.begin());
        put(data, 20, 8, true); // a name of eight bytes
        put(data, 36, std::uint32_t(2 + 2 * others.size()), true); // binaries
        const auto first = data.size() + 16 + 0x134; // the vertex program
        for (std::size_t i = 0; i < 2 + 2 * others.size(); ++i) {
            const unsigned type = i % 2;
            const auto at = data.size();
            const auto &program = !type ? vertex : i == 1 ? pixel : others[i / 2 - 1];
            const auto size = std::uint32_t(program.size() * 4);
            const auto place = type || !i ? (type ? 0xE8 : 0x134) : std::uint32_t(first - (at + 16));
            auto binary = type ? pixelStructure(size, place, true) : vertexStructure(size, place, true);
            if (type || !i)
                append(binary, program);
            put(data, at, std::uint32_t(binary.size()) + 16, true);
            put(data, at + 4, type, true);
            data.resize(at + 16);
            append(data, binary);
        }
        put(data, 8, std::uint32_t(data.size()), true);
        return data;
    }
    // Particle effects: a set of emitters, each with the ranks of its three pairs, then the shaders.
    Bytes effects(const std::vector<std::array<std::uint32_t, 6>> &emitters, const Bytes &shaders)
    {
        Bytes data(48);
        std::copy_n("EFTB", 4, data.begin());
        put(data, 4, 20);
        const auto section = [&](const char *magic, std::size_t size, std::uint32_t child, std::uint32_t next) {
            const auto at = data.size();
            data.resize(at + 32);
            std::copy_n(magic, 4, data.begin() + std::ptrdiff_t(at));
            put(data, at + 4, std::uint32_t(size));
            put(data, at + 8, child);
            put(data, at + 12, next);
            put(data, at + 20, 32);
        };
        constexpr std::uint32_t kNone = 0xFFFFFFFF, kEmitter = 2400;
        const auto all = std::uint32_t(emitters.size()) * (kEmitter + 32);
        section("ESTA", all + 32, 32, all + 64);
        section("ESET", all, 32, kNone);
        for (std::size_t i = 0; i < emitters.size(); ++i) {
            section("EMTR", kEmitter, kNone, i + 1 < emitters.size() ? kEmitter + 32 : kNone);
            const auto content = data.size();
            data.resize(content + kEmitter);
            for (std::size_t k = 0; k < 6; ++k)
                put(data, content + 2324 + k * 4, emitters[i][k]);
        }
        section("SHDA", 0, 32, kNone);
        section("SHDB", shaders.size(), kNone, kNone);
        append(data, shaders);
        return data;
    }
    // Yaz0 made of copied bytes only, but for a final repetition of the last one.
    Bytes yaz0(const Bytes &data)
    {
        Bytes packed(16);
        std::copy_n("Yaz0", 4, packed.begin());
        put(packed, 4, std::uint32_t(data.size() + 20));
        for (std::size_t at = 0; at < data.size(); at += 8) {
            const auto count = std::min<std::size_t>(8, data.size() - at);
            packed.push_back(std::uint8_t(0xFF00 >> count));
            packed.insert(packed.end(), data.begin() + std::ptrdiff_t(at), data.begin() + std::ptrdiff_t(at + count));
        }
        if (data.size() % 8 == 0)
            packed.push_back(0);
        packed.insert(packed.end(), {0x00, 0x00, 2});
        return packed;
    }

    void expectPair(const GameShaders &found, const Words &vertex, const Words &pixel)
    {
        ASSERT_EQ(found.vertex.size(), 1u);
        ASSERT_EQ(found.pixel.size(), 1u);
        EXPECT_EQ(*found.vertex[0].words, vertex);
        EXPECT_EQ(found.vertex[0].inputs, 3u);
        EXPECT_EQ(*found.pixel[0].words, pixel);
        EXPECT_EQ(found.pixel[0].positionRegister, 5u);
        EXPECT_EQ(found.pixel[0].frontFace, 0x100u | 0x800u | 7u << 12);
        EXPECT_EQ(found.pixel[0].linearInputs, 2u);
        EXPECT_EQ(found.pixel[0].colorMask, 0xF0FFu);
        EXPECT_EQ(found.pairs, (std::vector<std::pair<std::uint32_t, std::uint32_t>>{{0, 0}}));
    }
} // namespace

TEST(GameShadersTest, ReadsTheThreeFormats)
{
    expectPair(findGameShaders(gfd(vertexProgram(), pixelProgram())), vertexProgram(), pixelProgram());
    expectPair(findGameShaders(fsha(vertexProgram(), pixelProgram())), vertexProgram(), pixelProgram());
    expectPair(findGameShaders(archive(vertexProgram(), pixelProgram())), vertexProgram(), pixelProgram());
}

TEST(GameShadersTest, PairsTheShadersOfEachVariation)
{
    using Pairs = std::set<std::pair<Words, Words>>;
    const auto pairsOf = [](const GameShaders &found) {
        Pairs pairs;
        for (const auto &[vertex, pixel]: found.pairs)
            pairs.emplace(*found.vertex[vertex].words, *found.pixel[pixel].words);
        return pairs;
    };
    const Words vertices[]{vertexProgram(), vertexProgram(0x689u), vertexProgram(0x68Au)};
    std::vector<Words> pixels;
    for (const auto unused: {1u, 2u, 3u}) { // a word after the end of the program
        pixels.push_back(pixelProgram());
        pixels.back().insert(pixels.back().end(), {unused, 0u});
    }
    EXPECT_EQ(pairsOf(findGameShaders(gfdOf({vertices[0], vertices[1], vertices[2]}, pixels))),
              (Pairs{{vertices[0], pixels[0]}, {vertices[1], pixels[1]}, {vertices[2], pixels[2]}}));
    // Nothing tells which goes with which: each pixel shader is still paired once.
    EXPECT_EQ(findGameShaders(gfdOf({vertices[0], vertices[1]}, pixels)).pairs.size(), 3u);
    EXPECT_EQ(pairsOf(findGameShaders(archive(vertices[0], pixels[0], {pixels[1], pixels[2]}))),
              (Pairs{{vertices[0], pixels[0]}, {vertices[0], pixels[1]}, {vertices[0], pixels[2]}}));
    // Emitters name theirs. A rank the file does not have is left out.
    const auto shaders = gfdOf({vertices[0], vertices[1], vertices[2]}, {pixels[0], pixels[1]});
    EXPECT_EQ(pairsOf(findGameShaders(effects({{0, 1, 0, 0, 0, 0}, {2, 1, 2, 0, 3, 1}}, shaders))),
              (Pairs{{vertices[0], pixels[1]}, {vertices[0], pixels[0]}, {vertices[2], pixels[1]}, {vertices[2], pixels[0]}}));
}

TEST(GameShadersTest, LooksInsideContainersAndKeepsEachProgramOnce)
{
    Bytes container(48, 0x11); // of a format nobody describes
    append(container, fsha(vertexProgram(), pixelProgram()));
    container.resize((container.size() + 3) & ~std::size_t{3});
    append(container, yaz0(gfd(vertexProgram(), pixelProgram())));
    expectPair(findGameShaders(yaz0(container)), vertexProgram(), pixelProgram());

    std::string folder = std::filesystem::temp_directory_path() / "wemu-shaders-XXXXXX";
    ASSERT_TRUE(::mkdtemp(folder.data()));
    std::filesystem::create_directory(folder + "/deeper");
    const auto write = [&](const std::string &name, const Bytes &data) {
        std::ofstream(folder + name, std::ios::binary).write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
    };
    write("/a.bin", container);
    write("/deeper/b.pack", archive(vertexProgram(0x689u), pixelProgram()));
    const auto found = findGameShaders({folder, folder + "/missing"}, 3);
    // An update that replaces one of the two files.
    std::filesystem::create_directory(folder + "/update");
    write("/update/a.bin", gfd(vertexProgram(0x68Au), pixelProgram()));
    std::filesystem::create_directory(folder + "/base");
    write("/base/a.bin", container);
    write("/base/c.bin", archive(vertexProgram(0x689u), pixelProgram()));
    const auto updated = findGameShaders({folder + "/update", folder + "/base"}, 3);
    std::filesystem::remove_all(folder);
    EXPECT_EQ(updated.files, 2u);
    ASSERT_EQ(updated.vertex.size(), 2u);
    for (const auto &shader: updated.vertex)
        EXPECT_NE(*shader.words, vertexProgram());
    EXPECT_EQ(found.files, 2u);
    EXPECT_EQ(found.vertex.size(), 2u);
    EXPECT_EQ(found.pixel.size(), 1u);
    EXPECT_EQ(found.pairs.size(), 2u);
}

TEST(GameShadersTest, SurvivesDamagedFiles)
{
    for (const auto &file: {gfd(vertexProgram(), pixelProgram()), fsha(vertexProgram(), pixelProgram()), archive(vertexProgram(), pixelProgram()),
                            yaz0(fsha(vertexProgram(), pixelProgram()))}) {
        for (std::size_t size = 0; size < file.size(); size += 7)
            findGameShaders(std::span(file).first(size));
        std::uint32_t random = 1;
        for (unsigned round = 0; round < 2000; ++round) {
            auto damaged = file;
            for (unsigned i = 0; i < 4; ++i) {
                random = random * 1664525u + 1013904223u;
                damaged[(random >> 8) % damaged.size()] = std::uint8_t(random >> 3);
            }
            findGameShaders(damaged);
        }
    }
}

TEST(GameShadersTest, ExpectsTheShadersDrawsMake)
{
    // Three targets: every color at once, with and without an alpha test.
    const Words program{0, (0x27u << 23) | 0x688u, 1, (0x27u << 23) | 0x688u, 2, (0x28u << 23) | (1u << 21) | 0x688u};
    const auto found = findGameShaders(gfd(vertexProgram(), program));
    const auto pixels = expectedPixelShaders(found.pixel.at(0));
    ASSERT_EQ(pixels.size(), 2u);
    const std::array slots{0u, 1u, 2u};
    const auto drawn = lowerColorExports(*decodeProgram(program), {}, slots, 5, false, 0x100u | 0x800u | 7u << 12, 2);
    ASSERT_TRUE(drawn) << drawn.error;
    EXPECT_EQ(*pixels[0].lowering, *drawn.recipe);
    EXPECT_FALSE(pixels[0].variant.alphaTested);
    EXPECT_TRUE(pixels[1].variant.alphaTested);
    const auto vertices = expectedVertexShaders(found.vertex.at(0));
    ASSERT_EQ(vertices.size(), 1u);
    EXPECT_EQ(*vertices[0].lowering, *lowerVertexShader(*decodeProgram(vertexProgram())).recipe);
    EXPECT_TRUE(expectedPixelShaders({std::make_shared<const Words>(Words{1, 2, 3, 4})}).empty());
}

TEST(GameShadersTest, MicrocodeTellsTheTypeOfTextures)
{
    EXPECT_TRUE(expectedTypes(pixelProgram()).empty()); // no third coordinate
    EXPECT_EQ(expectedTypes(pixelProgram(2u << 26, 0x30000000u)), std::vector{TextureType::TwoDArray}); // unnormalized: a layer
    EXPECT_EQ(expectedTypes(pixelProgram(2u << 26)), std::vector{TextureType::Cube});
    auto volume = pixelProgram(2u << 26);
    volume[4] = 0x10u;
    EXPECT_EQ(expectedTypes(volume), std::vector{TextureType::ThreeD});
}
