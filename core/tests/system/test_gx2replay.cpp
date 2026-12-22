#include <atomic>
#include <bit>
#include <cmath>
#include <gtest/gtest.h>
#include <stdexcept>
#include <utility>

#include "gfx/Gx2CommandStream.hpp"
#include "gfx/Gx2Replayer.hpp"
#include "gfx/LatteVsInterp.hpp"
#include "gfx/RasterWorkers.hpp"
#include "gfx/TextureFormat.hpp"
#include "gfx/TriangleCoverage.hpp"

// GX2 -> framebuffer replay: clears + present produce an RGBX frame of the clear colour.
using namespace Core::Gfx;

TEST(TriangleCoverageTest, SharedEdgesHaveOneOwnerForBothWindings)
{
    using Point = TriangleCoverage::Point;
    for (const unsigned size: {8u, 480u})
        for (const bool reverse: {false, true}) {
            Point a{0, 0}, b{double(size), 0}, c{double(size), double(size)}, d{0, double(size)};
            TriangleCoverage first(a, reverse ? c : b, reverse ? b : c);
            TriangleCoverage second(a, reverse ? d : c, reverse ? c : d);
            for (unsigned y = 0; y < size; ++y)
                for (unsigned x = 0; x < size; ++x)
                    ASSERT_EQ(unsigned(first.contains(x + 0.5, y + 0.5)) + second.contains(x + 0.5, y + 0.5), 1u);
        }
    TriangleCoverage first({854, 0}, {0.00003, 0}, {0.00003, 480});
    TriangleCoverage second({854, 0}, {0.00003, 480}, {854, 480});
    for (unsigned y = 0; y < 480; ++y)
        for (unsigned x = 0; x < 854; ++x)
            ASSERT_EQ(unsigned(first.contains(x + 0.5, y + 0.5)) + second.contains(x + 0.5, y + 0.5), 1u);
    EXPECT_FALSE(first.contains(-0.5, 100.5));
    EXPECT_FALSE(second.contains(854.5, 100.5));
    EXPECT_FALSE(TriangleCoverage({0, 0}, {1, 1}, {2, 2}).contains(0.5, 0.5));
}

TEST(Gx2PayloadTest, CopiesShareWordsUntilOneIsWritten)
{
    Gx2Command recorded{Gx2Cmd::SetVertexUniformBlock};
    recorded.payload = {1, 2, 3};
    // Splicing a display list copies the command, not its words.
    auto spliced = recorded;
    EXPECT_EQ(std::as_const(spliced).payload.data(), std::as_const(recorded).payload.data());
    // A refresh of the spliced copy detaches it and leaves the recording intact.
    auto &words = spliced.payload.overwrite(2);
    words = {7, 8};
    EXPECT_EQ(recorded.payload, Gx2Payload({1, 2, 3}));
    EXPECT_EQ(spliced.payload, Gx2Payload({7, 8}));
    // An unshared payload is rewritten in place.
    const auto *buffer = std::as_const(spliced).payload.data();
    spliced.payload.overwrite(2)[0] = 9;
    EXPECT_EQ(std::as_const(spliced).payload.data(), buffer);
    spliced.payload[1] = 4;
    EXPECT_EQ(spliced.payload, Gx2Payload({9, 4}));
    EXPECT_EQ(recorded.payload.size(), 3u);
    spliced.payload.clear();
    EXPECT_TRUE(spliced.payload.empty());
    EXPECT_EQ(spliced.payload.begin(), spliced.payload.end());
}

TEST(Gx2CommandStreamTest, SplicedListsAreReferencedInOrderAndFlattenedOnDemand)
{
    std::vector<Gx2Command> recorded{Gx2Command{Gx2Cmd::SetVertexUniformBlock, {0, 12, 0x1000}, {.5f}}, Gx2Command{Gx2Cmd::DrawEx, {4}}};
    recorded[0].payload = {1, 2, 3};
    const auto list = std::make_shared<const Gx2CommandList>(std::move(recorded));
    EXPECT_EQ(list->uniformBlocks, std::vector<std::uint32_t>{0});
    EXPECT_EQ(list->draws, 1u);
    const auto build = [&](Gx2CommandStream &stream) {
        stream.push(Gx2Command{Gx2Cmd::ClearColor});
        stream.append(list);
        stream.push(Gx2Command{Gx2Cmd::SetPixelUniformBlock, {1, 4, 0x2000}});
        stream.append(list);
    };
    Gx2CommandStream stream, again;
    build(stream);
    build(again);
    ASSERT_EQ(stream.size(), 6u);
    std::vector<Gx2Cmd> types;
    for (const auto &command: stream.sequence())
        types.push_back(command.type);
    EXPECT_EQ(types, (std::vector{Gx2Cmd::ClearColor, Gx2Cmd::SetVertexUniformBlock, Gx2Cmd::DrawEx, Gx2Cmd::SetPixelUniformBlock,
                                  Gx2Cmd::SetVertexUniformBlock, Gx2Cmd::DrawEx}));
    // The list's commands are walked in place, not copied.
    auto at = stream.sequence().begin();
    ++at;
    EXPECT_EQ(&*at, &list->commands[0]);
    unsigned bindings = 0;
    stream.forEachUniformBlock([&](const Gx2Command &) { ++bindings; });
    EXPECT_EQ(bindings, 3u);
    EXPECT_TRUE(stream.sameContent(again));
    // Frame-end snapshots stand in for a binding's call-time words.
    EXPECT_EQ(stream.uniformBlock(list->commands[0]), Gx2Payload({1, 2, 3}));
    stream.uniformSnapshots()[uniformBlockKey(list->commands[0])] = Gx2Payload({7, 8, 9});
    EXPECT_EQ(stream.uniformBlock(list->commands[0]), Gx2Payload({7, 8, 9}));
    EXPECT_FALSE(stream.sameContent(again));
    EXPECT_NE(stream.contentHash(), again.contentHash());
    again.uniformSnapshots()[uniformBlockKey(list->commands[0])] = Gx2Payload({7, 8, 9});
    EXPECT_TRUE(stream.sameContent(again));
    EXPECT_EQ(stream.contentHash(), again.contentHash());
    // A flat view copies the spliced commands (sharing their words) and stays in order.
    const auto &flat = again.commands();
    ASSERT_EQ(flat.size(), 6u);
    EXPECT_EQ(flat[4].type, Gx2Cmd::SetVertexUniformBlock);
    EXPECT_EQ(std::as_const(flat[4]).payload.data(), std::as_const(list->commands[0]).payload.data());
    EXPECT_TRUE(stream.sameContent(again));
    // Writing a copy detaches it and leaves the recording intact.
    again.mutableCommands()[1].payload.overwrite(1)[0] = 9;
    EXPECT_EQ(list->commands[0].payload, Gx2Payload({1, 2, 3}));
    EXPECT_FALSE(stream.sameContent(again));
    again.push(Gx2Command{Gx2Cmd::DrawEx});
    EXPECT_EQ(again.size(), 7u);
    stream.clear();
    EXPECT_TRUE(stream.empty());
    EXPECT_EQ(stream.sequence().begin(), stream.sequence().end());
}

TEST(Gx2CommandStreamTest, BufferCommandsKeepSubmissionOrderAcrossSplicedLists)
{
    const auto list = std::make_shared<const Gx2CommandList>(
            std::vector{Gx2Command{Gx2Cmd::SetAttribBuffer}, Gx2Command{Gx2Cmd::DrawEx}, Gx2Command{Gx2Cmd::DrawIndexedEx}});
    EXPECT_EQ(list->bufferCommands, (std::vector<std::uint32_t>{0, 2}));
    Gx2CommandStream stream;
    stream.push(Gx2Command{Gx2Cmd::SetContextState});
    stream.push(Gx2Command{Gx2Cmd::ClearColor});
    stream.append(list);
    stream.push(Gx2Command{Gx2Cmd::SetStreamOutBuffer});
    const auto visited = [&] {
        std::vector<Gx2Cmd> types;
        stream.forEachBufferCommand([&](const Gx2Command &command) { types.push_back(command.type); });
        return types;
    };
    const std::vector expected{Gx2Cmd::SetContextState, Gx2Cmd::SetAttribBuffer, Gx2Cmd::DrawIndexedEx, Gx2Cmd::SetStreamOutBuffer};
    EXPECT_EQ(visited(), expected);
    EXPECT_EQ(stream.commands().size(), 6u); // flattened
    EXPECT_EQ(visited(), expected);
}

TEST(Gx2CommandStreamTest, ListsCalledWhileRecordingAreReferencedInOrder)
{
    std::vector<Gx2Command> innerCommands{Gx2Command{Gx2Cmd::SetVertexUniformBlock, {0, 16, 0x3000}}, Gx2Command{Gx2Cmd::DrawIndexedEx, {7}}};
    const auto inner = std::make_shared<const Gx2CommandList>(std::move(innerCommands));
    // outer: own command 0, the call, own command 1 (as GX2EndDisplayList builds it).
    std::vector<Gx2Command> own{Gx2Command{Gx2Cmd::SetAttribBuffer, {1}}, Gx2Command{Gx2Cmd::DrawEx, {2}}};
    std::vector<Gx2CommandRun> runs{{nullptr, 0, 1}};
    runs.insert(runs.end(), inner->runs.begin(), inner->runs.end());
    runs.push_back({nullptr, 1, 2});
    const auto outer = std::make_shared<const Gx2CommandList>(std::move(own), std::move(runs), std::vector{inner});
    EXPECT_EQ(outer->size, 4u);
    EXPECT_EQ(outer->draws, 2u);
    Gx2CommandStream stream;
    stream.append(outer);
    stream.append(inner);
    std::vector<std::uint32_t> order;
    for (const auto &command: stream.sequence())
        order.push_back(command.gpr[0]);
    EXPECT_EQ(order, (std::vector<std::uint32_t>{1, 0, 7, 2, 0, 7}));
    std::vector<Gx2Cmd> buffers;
    stream.forEachBufferCommand([&](const Gx2Command &command) { buffers.push_back(command.type); });
    EXPECT_EQ(buffers, (std::vector{Gx2Cmd::SetAttribBuffer, Gx2Cmd::DrawIndexedEx, Gx2Cmd::DrawIndexedEx}));
    unsigned blocks = 0;
    stream.forEachUniformBlock([&](const Gx2Command &) { ++blocks; });
    EXPECT_EQ(blocks, 2u); // once through outer's call, once spliced directly
    EXPECT_EQ(stream.commands().size(), 6u);
}

TEST(Gx2CommandStreamTest, SameContentMatchesTheFrameHash)
{
    const auto frame = [](float red, std::uint32_t version) {
        Gx2CommandStream stream;
        Gx2Command clear{Gx2Cmd::ClearColor, {}, {red, 0, 0, 1}};
        clear.payload = {5, 6};
        stream.push(clear);
        stream.push(Gx2Command{Gx2Cmd::DrawEx, {3}});
        stream.bufferSnapshots().push_back({0x1000, 16, Gx2Payload({0, 0, 0, 0}), version});
        return stream;
    };
    EXPECT_TRUE(frame(.5f, 1).sameContent(frame(.5f, 1)));
    EXPECT_EQ(frame(.5f, 1).contentHash(), frame(.5f, 1).contentHash());
    EXPECT_FALSE(frame(.25f, 1).sameContent(frame(.5f, 1)));
    EXPECT_FALSE(frame(.5f, 2).sameContent(frame(.5f, 1)));
    auto longer = frame(.5f, 1);
    longer.push(Gx2Command{Gx2Cmd::DrawEx, {3}});
    EXPECT_FALSE(longer.sameContent(frame(.5f, 1)));
    // The caller's LR is diagnostic metadata, outside both the hash and the comparison.
    auto traced = frame(.5f, 1);
    traced.mutableCommands()[1].callerLr = 0x02000000;
    EXPECT_TRUE(traced.sameContent(frame(.5f, 1)));
    EXPECT_EQ(traced.contentHash(), frame(.5f, 1).contentHash());
}

TEST(TextureFormatTest, R32FloatPreservesRangePrecisionAndSelectors)
{
    for (const float value: {-2.0f, 0.0f, 0.123456f, 1.0f, 123.5f}) {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        std::array<std::uint8_t, 4> bytes{};
        for (unsigned i = 0; i < 4; ++i)
            bytes[i] = bits >> (i * 8);
        EXPECT_EQ(decodeR32Float(bytes.data(), 0x00010203), (std::array<float, 4>{value, 0, 0, 1}));
        EXPECT_EQ(decodeR32Float(bytes.data(), 0x00000504), (std::array<float, 4>{value, value, 1, 0}));
    }
}

TEST(TextureFormatTest, Rg16UnormUsesBothLittleEndianWordsWithoutByteQuantization)
{
    const std::array<std::uint8_t, 4> bytes{0x01, 0x00, 0xFE, 0xFF};
    EXPECT_EQ(decodeRg16Unorm(bytes.data()), (std::array<float, 4>{1.f / 65535.f, 65534.f / 65535.f, 0.f, 1.f}));
    const std::array<std::uint8_t, 4> endpoints{0, 0, 255, 255};
    EXPECT_EQ(decodeRg16Unorm(endpoints.data()), (std::array<float, 4>{0, 1, 0, 1}));
}

TEST(LatteProgramTest, SampledTextureResourcesComeFromTexClausesWithoutLowering)
{
    using namespace Core::Gfx::Latte;
    // CF0 CALL_FS, CF1 TEX clause at word 8 with three slots, CF2 end of program.
    std::vector<std::uint32_t> words(20);
    words[1] = 0x13u << 23;
    words[2] = 4; // clause address in 8-byte units
    words[3] = (CF_TEX << 23) | (2u << 10);
    words[5] = (CF_NOP << 23) | (1u << 21);
    words[8] = 0x13u | (4u << 8); // SAMPLE_LZ, resource 4
    words[12] = 0x00u | (130u << 8); // uniform block 2 fetch: not a texture
    words[16] = 0x10u | (4u << 8); // resource 4 again
    EXPECT_EQ(sampledTextureResources(words), (std::vector<unsigned>{4}));
    words[16] = 4u | (1u << 8); // dimensions only
    EXPECT_EQ(sampledTextureResources(words), (std::vector<unsigned>{4}));
    words[16] = 0x10u | (1u << 8);
    EXPECT_EQ(sampledTextureResources(words), (std::vector<unsigned>{4, 1}));
    // A subroutine may hold clauses past the end marker, and a missing end marker is malformed.
    auto call = words;
    call[5] = (0x12u << 23) | (1u << 21);
    EXPECT_FALSE(sampledTextureResources(call));
    auto open = words;
    open[5] = CF_NOP << 23;
    EXPECT_FALSE(sampledTextureResources(std::span(open).first(6)));
}

TEST(LatteProgramTest, SharedDecoderPreservesGroupsLiteralsAndSourceModifiers)
{
    const std::vector<std::uint32_t> words{2,
                                           (8u << 26) | (2u << 18),
                                           8u << 15,
                                           (0x28u << 23) | (1u << 21) | 0x688u,
                                           253u | (1u << 12),
                                           (0x19u << 7) | 17u | (7u << 21),
                                           0x800000FDu | (1u << 10),
                                           (0x19u << 7) | 16u | (8u << 21),
                                           std::bit_cast<std::uint32_t>(0.25f),
                                           std::bit_cast<std::uint32_t>(0.75f)};
    const auto decoded = Latte::decodeProgram(words);
    ASSERT_TRUE(decoded->valid);
    EXPECT_EQ(decoded->words, words);
    EXPECT_EQ(decoded->registerCount, 9u);
    const auto &groups = decoded->clauses.at((std::uint64_t(2) << 32) | 3);
    ASSERT_EQ(groups.size(), 1u);
    ASSERT_EQ(groups[0].size(), 2u);
    EXPECT_TRUE(groups[0][0].src[0].neg);
    EXPECT_TRUE(groups[0][0].src[0].abs);
    EXPECT_FALSE(groups[0][0].scalarSlot);
    EXPECT_TRUE(groups[0][1].scalarSlot);
    EXPECT_EQ(groups[0][1].literal[1], 0.75f);
    EXPECT_NE(Latte::decodeProgram(words).get(), decoded.get());
    const auto output = LatteVsInterp::runPixel(*decoded, {}, nullptr, 0, {});
    ASSERT_TRUE(output.colorValid);
    EXPECT_EQ(output.color, (std::array<float, 4>{0.75f, 0, 0, 0}));
    auto truncated = words;
    truncated.pop_back();
    EXPECT_FALSE(Latte::decodeProgram(truncated)->valid);
    auto unterminated = words;
    unterminated[6] &= 0x7FFFFFFFu;
    EXPECT_FALSE(Latte::decodeProgram(unterminated)->valid);
}

TEST(RasterWorkersTest, CoversEveryRowOnceAcrossRepeatedBatches)
{
    for (unsigned workers: {1u, 2u, 4u, 16u}) {
        RasterWorkers pool(workers);
        for (unsigned rows: {0u, 1u, 3u, 31u, 720u}) {
            std::vector<std::atomic<unsigned>> hits(rows);
            for (unsigned repeat = 0; repeat < 20; ++repeat)
                pool.run(rows, [&](unsigned first, unsigned end) {
                    for (auto row = first; row < end; ++row)
                        ++hits.at(row);
                });
            for (const auto &hit: hits)
                EXPECT_EQ(hit.load(), 20u);
        }
    }
}

TEST(RasterWorkersTest, WaitsForAllWorkersAndCanRecoverFromException)
{
    RasterWorkers pool(4);
    std::atomic<unsigned> finished{};
    EXPECT_THROW(pool.run(4,
                          [&](unsigned first, unsigned) {
                              if (first == 2)
                                  throw std::runtime_error("test failure");
                              ++finished;
                          }),
                 std::runtime_error);
    EXPECT_EQ(finished.load(), 3u);
    pool.run(4, [&](unsigned, unsigned) { ++finished; });
    EXPECT_EQ(finished.load(), 7u);
}

TEST(TextureSamplerTest, PointAddressingModesAndSeparateAxes)
{
    TextureSampler sampler;
    const auto fetch = [](unsigned x, unsigned y) { return std::array<float, 4>{float(x), float(y), 0, 1}; };
    const std::array<float, 8> expected{3, 0, 0, 0, 0, 0, -1, 0};
    sampler.customBorder = {-1, -1, -1, -1};
    for (unsigned mode = 0; mode < 8; mode++) {
        sampler.regs[0] = mode | (2u << 3) | (3u << 22);
        EXPECT_EQ(sampler.sample(4, 4, -0.125f, 2.0f, fetch)[0], expected[mode]) << mode;
        EXPECT_EQ(sampler.sample(4, 4, 0.625f, 2.0f, fetch)[1], 3) << mode;
    }
    sampler.regs[0] = 1 | (2u << 3);
    EXPECT_EQ(sampler.sample(4, 1, 1.125f, 0.5f, fetch)[0], 3);
    EXPECT_EQ(sampler.sample(4, 1, 2.125f, 0.5f, fetch)[0], 0);
}

TEST(TextureSamplerTest, BilinearTexelCentersWrapAndClamp)
{
    TextureSampler sampler;
    const auto fetch = [](unsigned x, unsigned y) { return std::array<float, 4>{float(x), float(y), 0, 1}; };
    sampler.regs[0] = (1u << 9);
    EXPECT_EQ(sampler.sample(2, 2, 0.25f, 0.75f, fetch), (std::array<float, 4>{0, 1, 0, 1}));
    EXPECT_EQ(sampler.sample(2, 2, 0.5f, 0.5f, fetch), (std::array<float, 4>{0.5f, 0.5f, 0, 1}));
    EXPECT_FLOAT_EQ(sampler.sample(2, 2, 0, 0.25f, fetch)[0], 0.5f);
    sampler.regs[0] |= 2 | (2u << 3);
    EXPECT_FLOAT_EQ(sampler.sample(2, 2, -2, 0.25f, fetch)[0], 0);
    EXPECT_FLOAT_EQ(sampler.sample(2, 2, 2, 0.25f, fetch)[0], 1);
}

TEST(TextureSamplerTest, BorderColorsAndHalfBorderFiltering)
{
    TextureSampler sampler;
    const auto white = [](unsigned, unsigned) { return std::array<float, 4>{1, 1, 1, 1}; };
    sampler.regs[0] = 4 | (2u << 3) | (1u << 9);
    EXPECT_EQ(sampler.sample(2, 1, -5, 0.5f, white), (std::array<float, 4>{0.5f, 0.5f, 0.5f, 0.5f}));
    sampler.regs[0] = 6 | (2u << 3) | (1u << 9);
    EXPECT_EQ(sampler.sample(2, 1, -5, 0.5f, white), (std::array<float, 4>{}));
    sampler.regs[0] |= 1u << 22;
    EXPECT_EQ(sampler.sample(2, 1, -5, 0.5f, white), (std::array<float, 4>{0, 0, 0, 1}));
    sampler.regs[0] = 6 | (2u << 22);
    EXPECT_EQ(sampler.sample(2, 1, -5, 0.5f, white), (std::array<float, 4>{1, 1, 1, 1}));
    sampler.regs[0] = 6 | (3u << 22);
    sampler.customBorder = {0.1f, 0.2f, 0.3f, 0.4f};
    EXPECT_EQ(sampler.sample(2, 1, -5, 0.5f, white), sampler.customBorder);
    EXPECT_EQ(sampler.sample(2, 1, std::numeric_limits<float>::max(), 0.5f, white), sampler.customBorder);
    EXPECT_EQ(sampler.sample(2, 1, std::numeric_limits<float>::quiet_NaN(), 0.5f, white), sampler.customBorder);
    EXPECT_EQ(sampler.sample(0, 1, 0.5f, 0.5f, white), sampler.customBorder);
}

TEST(TextureSamplerTest, GatherRedFootprintOrderAndFilterIndependence)
{
    TextureSampler sampler;
    const auto fetch = [](unsigned x, unsigned y) { return std::array<float, 4>{float(1 + x + 2 * y), 20, 30, 40}; };
    for (unsigned filter = 0; filter < 8; ++filter) {
        sampler.regs[0] = filter << 9;
        EXPECT_EQ(sampler.gather(2, 2, 0.5f, 0.5f, fetch), (std::array<float, 4>{3, 4, 2, 1}));
        EXPECT_EQ(sampler.gather(2, 2, 0.3f, 0.7f, fetch), (std::array<float, 4>{3, 4, 2, 1}));
        EXPECT_EQ(sampler.gather(2, 2, 0, 0, fetch), (std::array<float, 4>{2, 1, 3, 4}));
    }
    sampler.regs[0] = 2 | (2u << 3);
    EXPECT_EQ(sampler.gather(2, 2, 0, 0, fetch), (std::array<float, 4>{1, 1, 1, 1}));
    sampler.regs[0] = 1 | (1u << 3);
    EXPECT_EQ(sampler.gather(2, 2, 1.5f, -0.5f, fetch), (std::array<float, 4>{2, 1, 3, 4}));
    EXPECT_EQ(sampler.gather(1, 1, 0.5f, 0.5f, fetch), (std::array<float, 4>{1, 1, 1, 1}));
}

TEST(TextureSamplerTest, GatherUsesRedBorderPerTapAndRejectsInvalidCoordinates)
{
    TextureSampler sampler;
    sampler.regs[0] = 6 | (6u << 3) | (3u << 22);
    sampler.customBorder = {-1, -2, -3, -4};
    unsigned calls = 0;
    const auto fetch = [&](unsigned x, unsigned y) {
        ++calls;
        EXPECT_LT(x, 2u);
        EXPECT_LT(y, 2u);
        return std::array<float, 4>{float(1 + x + 2 * y), 20, 30, 40};
    };
    EXPECT_EQ(sampler.gather(2, 2, 0, 0, fetch), (std::array<float, 4>{-1, 1, -1, -1}));
    EXPECT_EQ(calls, 1u);
    for (float invalid: {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(),
                         std::numeric_limits<float>::max()}) {
        EXPECT_EQ(sampler.gather(2, 2, invalid, 0.5f, fetch), (std::array<float, 4>{-1, -1, -1, -1}));
        EXPECT_EQ(sampler.gather(2, 2, 0.5f, invalid, fetch), (std::array<float, 4>{-1, -1, -1, -1}));
    }
    EXPECT_EQ(sampler.gather(0, 2, 0.5f, 0.5f, fetch), (std::array<float, 4>{-1, -1, -1, -1}));
    EXPECT_EQ(sampler.gather(2, 0, 0.5f, 0.5f, fetch), (std::array<float, 4>{-1, -1, -1, -1}));
    EXPECT_EQ(calls, 1u);
}

static Gx2Command clearColor(double r, double g, double b, double a)
{
    Gx2Command c;
    c.type = Gx2Cmd::ClearColor;
    c.fpr[0] = r;
    c.fpr[1] = g;
    c.fpr[2] = b;
    c.fpr[3] = a;
    return c;
}

TEST(Gx2ReplayTest, ClearThenPresentFillsFramebuffer)
{
    Gx2CommandStream stream;
    stream.push(clearColor(0.25, 0.5, 0.75, 1.0));
    stream.push(Gx2Command{Gx2Cmd::SwapScanBuffers, {}, {}});

    Gx2Replayer replayer;
    replayer.replay(stream);

    EXPECT_EQ(replayer.presentCount(), 1u);
    const auto &fb = replayer.framebuffer();
    ASSERT_EQ(fb.size(), static_cast<std::size_t>(Gx2Replayer::kWidth) * Gx2Replayer::kHeight * 4);

    // 0.25/0.5/0.75 -> 64/128/191, X=255; checked at first and last pixel.
    EXPECT_EQ(fb[0], 64);
    EXPECT_EQ(fb[1], 128);
    EXPECT_EQ(fb[2], 191);
    EXPECT_EQ(fb[3], 255);
    const std::size_t last = fb.size() - 4;
    EXPECT_EQ(fb[last + 0], 64);
    EXPECT_EQ(fb[last + 1], 128);
    EXPECT_EQ(fb[last + 2], 191);
}

TEST(Gx2ReplayTest, LatestClearColorWins)
{
    Gx2CommandStream stream;
    stream.push(clearColor(1.0, 0.0, 0.0, 1.0)); // red
    stream.push(clearColor(0.0, 1.0, 0.0, 1.0)); // then green
    stream.push(Gx2Command{Gx2Cmd::SwapScanBuffers, {}, {}});

    Gx2Replayer replayer;
    replayer.replay(stream);

    const auto &fb = replayer.framebuffer();
    EXPECT_EQ(fb[0], 0); // R
    EXPECT_EQ(fb[1], 255); // G
    EXPECT_EQ(fb[2], 0); // B
}

TEST(Gx2ReplayTest, NoPresentNoFrame)
{
    Gx2CommandStream stream;
    stream.push(clearColor(0.5, 0.5, 0.5, 1.0));

    Gx2Replayer replayer;
    replayer.replay(stream);

    EXPECT_EQ(replayer.presentCount(), 0u);
    EXPECT_TRUE(replayer.framebuffer().empty());
}

TEST(LatteVsTest, ScalarSlotDoesNotOverwriteVectorForwarding)
{
    // Four MOVs fill XYZW, a fifth MOV targets Y through the scalar slot.
    // The next group must see PV.y=2 and PS=9, while the GPR write still lands.
    std::vector<std::uint32_t> program(4);
    auto mov = [&](unsigned src, unsigned srcChan, unsigned dst, unsigned dstChan, bool last) {
        program.push_back(src | (srcChan << 10) | (248u << 13) | (unsigned(last) << 31));
        program.push_back((0x19u << 7) | 16u | (dst << 21) | (dstChan << 29));
    };
    for (unsigned c = 0; c < 4; c++)
        mov(1, c, 3, c, false);
    mov(2, 0, 4, 1, true);
    mov(254, 1, 5, 0, false);
    mov(255, 0, 5, 1, false);
    mov(4, 1, 5, 2, true);
    program[0] = 2;
    program[1] = (8u << 26) | (7u << 18);
    program[2] = 60u | (1u << 13) | (5u << 15);
    program[3] = (0x28u << 23) | (1u << 21) | (1u << 3) | (2u << 6) | (5u << 9);
    std::array<std::array<float, 4>, 4> attributes{};
    attributes[0] = {1, 2, 3, 4};
    attributes[1] = {9, 0, 0, 1};
    const auto out = LatteVsInterp::run(program, attributes, nullptr, 0);
    ASSERT_TRUE(out.valid);
    EXPECT_EQ(out.pos, (std::array<float, 4>{2, 9, 9, 1}));
}

TEST(LatteVsTest, PreparedProgramSnapshotsBytecodeAndReadsFreshRuntimeInputs)
{
    using namespace Latte;
    std::vector<unsigned> words{3,
                                (8u << 26) | (3u << 18),
                                60u | (1u << 13) | (2u << 15),
                                (CF_EXP << 23) | 0x688u,
                                (2u << 13) | (1u << 15),
                                (CF_EXP_DONE << 23) | (1u << 21) | 0x688u};
    for (unsigned channel = 0; channel < 4; ++channel) {
        words.push_back(1u | (channel << 10) | (256u << 13) | (channel << 23) | (channel == 3 ? 0x80000000u : 0u));
        words.push_back((OP2_ADD << 7) | 16u | (2u << 21) | (channel << 29));
    }
    const auto program = LatteVsInterp::compile(words);
    ASSERT_TRUE(program->valid);
    std::array<std::array<float, 4>, 1> attributes{{{-1, .25f, .5f, 1}}};
    std::array<float, 4> constants{.125f, .25f, .5f, 0};
    const auto first = LatteVsInterp::runVertex(*program, attributes, constants.data(), 1);
    ASSERT_TRUE(first.valid);
    EXPECT_EQ(first.pos, (std::array{-.875f, .5f, 1.f, 1.f}));
    ASSERT_TRUE(first.paramValid[0]);
    EXPECT_EQ(first.params[0], attributes[0]);
    // A prepared shader owns immutable bytecode; uniforms and attributes must
    // still refresh on each execution, even after the source vector is reused.
    words[7] = (words[7] & ~(0x7FFu << 7)) | (OP2_MUL << 7);
    attributes[0] = {.25f, -.5f, 1, 1};
    constants = {.5f, .125f, -.5f, 1};
    const auto second = LatteVsInterp::runVertex(*program, attributes, constants.data(), 1);
    ASSERT_TRUE(second.valid);
    EXPECT_EQ(second.pos, (std::array{.75f, -.375f, .5f, 2.f}));
    EXPECT_EQ(second.params[0], attributes[0]);
    EXPECT_EQ(LatteVsInterp::run(words, attributes, constants.data(), 1).pos[0], .125f);
}

TEST(LattePsTest, SelectsTextureThroughAluAndModulatesInterpolatedColor)
{
    std::vector<std::uint32_t> words(8);
    words[0] = 4;
    words[1] = (1u << 23) | (1u << 10); // two TEX instructions
    for (unsigned i = 0; i < 2; i++) {
        words.push_back(0x10u | ((i ? 7u : 3u) << 8)); // SAMPLE R0.xy
        words.push_back((4u + i) | (1u << 12) | (2u << 15) | (3u << 18) | 0x30000000u);
        words.push_back((1u << 23) | (4u << 26) | (5u << 29));
        words.push_back(0);
    }
    words[2] = words.size() / 2;
    words[3] = (8u << 26) | (7u << 18);
    for (unsigned c = 0; c < 4; c++) {
        // R6 = c0.x == 0 ? R4 : R5, component-wise.
        words.push_back(256u | (4u << 13) | (c << 23) | (unsigned(c == 3) << 31));
        words.push_back(5u | (c << 10) | (0x18u << 13) | (6u << 21) | (c << 29));
    }
    for (unsigned c = 0; c < 4; c++) {
        words.push_back(6u | (c << 10) | (1u << 13) | (c << 23) | (unsigned(c == 3) << 31));
        words.push_back((2u << 7) | 16u | (6u << 21) | (c << 29)); // MUL_IEEE
    }
    words[4] = 6u << 15;
    words[5] = (0x28u << 23) | (1u << 21) | 0x688u;
    const auto program = LatteVsInterp::compile(words);
    std::array<std::array<float, 4>, 4> inputs{};
    inputs[0] = {0.25f, 0.75f, 0, 1};
    inputs[1] = {0.5f, 0.25f, 1, 0.8f};
    const std::array<float, 4> a{1, 0.2f, 0.3f, 1}, b{0.1f, 0.7f, 0.4f, 0.6f};
    unsigned samples = 0;
    const auto sampler = [&](unsigned unit, unsigned, const std::array<float, 4> &coords, std::array<float, 4> &rgba) {
        EXPECT_EQ(coords, inputs[0]);
        EXPECT_TRUE(unit == 3 || unit == 7);
        rgba = unit == 3 ? a : b;
        ++samples;
        return true;
    };
    for (float selection: {0.0f, 1.0f}) {
        const float constants[4]{selection, 0, 0, 0};
        const auto out = LatteVsInterp::runPixel(*program, inputs, constants, 1, sampler);
        ASSERT_TRUE(out.colorValid);
        for (unsigned c = 0; c < 4; c++)
            EXPECT_NEAR(out.color[c], (selection == 0 ? a[c] : b[c]) * inputs[1][c], 1e-6);
    }
    EXPECT_EQ(samples, 4u);
}

TEST(LattePsTest, RejectsUnsupportedAluInsteadOfExportingZero)
{
    const std::vector<std::uint32_t> words{2, 8u << 26, 0, (0x28u << 23) | (1u << 21) | 0x688u, 0x80000000u, (0x7Eu << 7) | 16u};
    const auto program = LatteVsInterp::compile(words);
    const auto out = LatteVsInterp::runPixel(*program, {}, nullptr, 0, {});
    EXPECT_FALSE(out.colorValid);
}

TEST(LattePsTest, Fetch4UsesGatherCallbackAndPreservesMaskedDestination)
{
    // Read R0.yx, gather resource 3/sampler 2 into R0, preserving W.
    const std::vector<std::uint32_t> words{2,
                                           1u << 23,
                                           0,
                                           (0x28u << 23) | (1u << 21) | 0x688u,
                                           0x0Fu | (3u << 8),
                                           0xF0000000u | (2u << 9) | (1u << 12) | (7u << 18),
                                           (2u << 15) | (1u << 20) | (4u << 26) | (5u << 29),
                                           0};
    std::array<std::array<float, 4>, 4> inputs{};
    inputs[0] = {0.25f, 0.75f, 0, 0.9f};
    unsigned samples = 0, gathers = 0;
    const LatteVsInterp::TextureSample sample = [&](unsigned, unsigned, const auto &, auto &) {
        ++samples;
        return false;
    };
    const LatteVsInterp::TextureGather gather = [&](unsigned resource, unsigned sampler, const auto &coords, auto &rgba) {
        ++gathers;
        EXPECT_EQ(resource, 3u);
        EXPECT_EQ(sampler, 2u);
        EXPECT_EQ(coords, (std::array<float, 4>{0.75f, 0.25f, 0, 1}));
        TextureSampler state;
        rgba = state.gather(2, 2, coords[0], coords[1], [](unsigned x, unsigned y) { return std::array<float, 4>{float(1 + x + y * 2), 0, 0, 0}; });
        return true;
    };
    const auto out = LatteVsInterp::runPixel(*LatteVsInterp::compile(words), inputs, nullptr, 0, sample, {}, gather);
    ASSERT_TRUE(out.colorValid);
    EXPECT_EQ(out.color, (std::array<float, 4>{1, 3, 4, 0.9f}));
    EXPECT_EQ(samples, 0u);
    EXPECT_EQ(gathers, 1u);
    EXPECT_FALSE(LatteVsInterp::runPixel(*LatteVsInterp::compile(words), inputs, nullptr, 0, sample).colorValid);
    EXPECT_EQ(samples, 0u);
    const LatteVsInterp::TextureGather unavailable = [](unsigned, unsigned, const auto &, auto &) { return false; };
    EXPECT_FALSE(LatteVsInterp::runPixel(*LatteVsInterp::compile(words), inputs, nullptr, 0, {}, {}, unavailable).colorValid);
    for (const auto mutation: {std::pair{4u, 1u << 23}, std::pair{5u, 1u << 7}, std::pair{6u, 1u}}) {
        auto invalid = words;
        invalid[mutation.first] |= mutation.second;
        EXPECT_FALSE(LatteVsInterp::runPixel(*LatteVsInterp::compile(invalid), inputs, nullptr, 0, {}, {}, gather).colorValid);
    }
    EXPECT_EQ(gathers, 1u);
}

TEST(LattePsTest, ScalarLogExponentAndPreviousScalarForwarding)
{
    const auto shader = [](unsigned op) {
        return LatteVsInterp::compile({
                2, (8u << 26) | (1u << 18), 0, (0x28u << 23) | (1u << 21) | 0x688u, 0x80000000u, op << 7, // scalar operation, no GPR write
                0x800000FFu, (0x19u << 7) | 16u // MOV R0.x, PS
        });
    };
    const float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    struct Case {
            unsigned op;
            float input, expected;
    };
    const Case cases[] = {{0x61, 0, 1},
                          {0x61, -0.0f, 1},
                          {0x61, 3, 8},
                          {0x61, -2, 0.25f},
                          {0x61, inf, inf},
                          {0x61, -inf, 0},
                          {0x61, nan, nan},
                          {0x62, 1, 0},
                          {0x62, 8, 3},
                          {0x62, 0.25f, -2},
                          {0x62, 0, -std::numeric_limits<float>::max()},
                          {0x62, -0.0f, -std::numeric_limits<float>::max()},
                          {0x62, inf, inf},
                          {0x62, -1, nan},
                          {0x62, nan, nan},
                          {0x63, 1, 0},
                          {0x63, 8, 3},
                          {0x63, 0, -inf},
                          {0x63, -0.0f, -inf},
                          {0x63, -1, nan},
                          {0x63, inf, inf},
                          {0x63, nan, nan}};
    for (const auto &c: cases) {
        std::array<std::array<float, 4>, 4> inputs{};
        inputs[0] = {c.input, 7, 8, 9};
        const auto out = LatteVsInterp::runPixel(*shader(c.op), inputs, nullptr, 0, {});
        ASSERT_TRUE(out.colorValid);
        if (std::isnan(c.expected))
            EXPECT_TRUE(std::isnan(out.color[0]));
        else
            EXPECT_EQ(out.color[0], c.expected);
        EXPECT_EQ(out.color[1], 7);
    }
    // exp2(log2(x) * 0.5), through PS then a GPR, without a title shader fixture.
    const auto chain = LatteVsInterp::compile({2, (8u << 26) | (2u << 18), 0, (0x28u << 23) | (1u << 21) | 0x688u, 0x80000000u, 0x62u << 7,
                                               0x800000FFu | (0xFCu << 13), (2u << 7) | 16u, 0x80000000u, (0x61u << 7) | 16u});
    std::array<std::array<float, 4>, 4> inputs{};
    inputs[0][0] = 0.0625f;
    const auto out = LatteVsInterp::runPixel(*chain, inputs, nullptr, 0, {});
    ASSERT_TRUE(out.colorValid);
    EXPECT_NEAR(out.color[0], 0.25f, 1e-6f);
}

TEST(LattePsTest, SparseHighRegistersResetBetweenInvocations)
{
    auto shader = [](unsigned channels) {
        std::vector<std::uint32_t> words{2, (8u << 26) | ((channels - 1) << 18), 127u << 15, (0x28u << 23) | (1u << 21) | 0x688u};
        for (unsigned c = 0; c < channels; ++c) {
            words.push_back((c << 10) | (unsigned(c + 1 == channels) << 31));
            words.push_back((0x19u << 7) | 16u | (127u << 21) | (c << 29)); // MOV R127.c, R0.c
        }
        return LatteVsInterp::compile(words);
    };
    const auto full = shader(4), partial = shader(1);
    const auto uninitialized = LatteVsInterp::compile({63u << 15, (0x28u << 23) | (1u << 21) | 0x688u});
    for (unsigned repeat = 0; repeat < 128; ++repeat) {
        std::array<std::array<float, 4>, 4> inputs{};
        inputs[0] = {float(repeat), 2, 3, 4};
        auto output = LatteVsInterp::runPixel(*full, inputs, nullptr, 0, {});
        ASSERT_TRUE(output.colorValid);
        EXPECT_EQ(output.color, inputs[0]);
        output = LatteVsInterp::runPixel(*partial, inputs, nullptr, 0, {});
        ASSERT_TRUE(output.colorValid);
        EXPECT_EQ(output.color, (std::array<float, 4>{float(repeat), 0, 0, 0}));
        output = LatteVsInterp::runPixel(*uninitialized, inputs, nullptr, 0, {});
        ASSERT_TRUE(output.colorValid);
        EXPECT_EQ(output.color, (std::array<float, 4>{}));
    }
}

TEST(LatteVsTest, VertexTextureSampleUsesSelectorsAndPreservesMaskedChannels)
{
    std::vector<std::uint32_t> program{2,
                                       1u << 23,
                                       60u | (1u << 13) | (1u << 15),
                                       (0x28u << 23) | (1u << 21) | 0x688u,
                                       0x13u | (3u << 8) | (2u << 16),
                                       1u | (2u << 9) | (1u << 12) | (0u << 15) | (7u << 18) | 0x30000000u,
                                       (5u << 15) | (1u << 20) | (0u << 23) | (4u << 26) | (5u << 29),
                                       0};
    std::array<std::array<float, 4>, 4> attributes{};
    attributes[0] = {0, 0, 0, 7};
    attributes[1] = {0.25f, 0.75f, 0, 1};
    unsigned calls = 0;
    const auto sampler = [&](std::uint32_t resource, std::uint32_t samplerIndex, const std::array<float, 4> &coords, std::array<float, 4> &rgba) {
        calls++;
        EXPECT_EQ(resource, 3u);
        EXPECT_EQ(samplerIndex, 5u);
        EXPECT_EQ(coords, (std::array<float, 4>{0.75f, 0.25f, 0, 1}));
        rgba = {0.1f, 0.2f, 0.3f, 1};
        return true;
    };
    auto out = LatteVsInterp::run(program, attributes, nullptr, 0, {}, sampler);
    EXPECT_TRUE(out.valid);
    EXPECT_EQ(calls, 1u);
    EXPECT_EQ(out.pos, (std::array<float, 4>{0.3f, 0.2f, 0.1f, 7}));
    EXPECT_FALSE(LatteVsInterp::run(program, attributes, nullptr, 0).valid);
    program[4] = (program[4] & ~31u) | 0x10u; // No derivatives in the vertex stage.
    EXPECT_EQ(LatteVsInterp::run(program, attributes, nullptr, 0, {}, sampler).pos, out.pos);
    program[4] = (program[4] & ~31u) | 0x11u;
    EXPECT_FALSE(LatteVsInterp::run(program, attributes, nullptr, 0, {}, sampler).valid);
    const auto fetch = [&](const LatteVsInterp::TextureRequest &request, std::array<float, 4> &rgba) {
        EXPECT_TRUE(request.explicitLod);
        return sampler(request.resource, request.sampler, request.coords, rgba);
    };
    EXPECT_EQ(LatteVsInterp::runVertex(*LatteVsInterp::compile(program), attributes, nullptr, 0, {}, sampler, 0, fetch).pos, out.pos);
    program[4] = (program[4] & ~31u) | 4u;
    attributes[1][1] = std::bit_cast<float>(2u);
    const auto info = [&](const LatteVsInterp::TextureRequest &request, std::array<float, 4> &rgba) {
        EXPECT_TRUE(request.resourceInfo);
        EXPECT_EQ(request.resource, 3u);
        EXPECT_EQ(std::bit_cast<unsigned>(request.coords[0]), 2u);
        rgba = {std::bit_cast<float>(320u), std::bit_cast<float>(180u), std::bit_cast<float>(1u), std::bit_cast<float>(5u)};
        return true;
    };
    const auto query = LatteVsInterp::runVertex(*LatteVsInterp::compile(program), attributes, nullptr, 0, {}, {}, 0, info);
    ASSERT_TRUE(query.valid);
    EXPECT_EQ(std::bit_cast<unsigned>(query.pos[2]), 320u);
    EXPECT_EQ(std::bit_cast<unsigned>(query.pos[1]), 180u);
    EXPECT_EQ(query.pos[3], 7.f);
}

TEST(TextureFormatTest, Rg4UnormExpandsIndependentNibblesAndSuppliesMissingChannels)
{
    for (unsigned r = 0; r < 16; ++r)
        for (unsigned g = 0; g < 16; ++g)
            EXPECT_EQ(Core::Gfx::decodeRg4Unorm(std::uint8_t(r | (g << 4))),
                      (std::array<std::uint8_t, 4>{std::uint8_t(r * 17), std::uint8_t(g * 17), 0, 255}));
}

TEST(TextureFormatTest, Rgb565UsesGpuByteOrderAndIndependentNormalizedChannels)
{
    for (const unsigned word: {0u, 0x1Fu, 0x7E0u, 0xF800u, 0xFFFFu, 0xAE91u}) {
        const std::array<std::uint8_t, 2> bytes{std::uint8_t(word), std::uint8_t(word >> 8)};
        const auto rgba = decodeRgb565(bytes.data());
        EXPECT_EQ(rgba[0], std::lround(float(word & 31) * 255.f / 31.f));
        EXPECT_EQ(rgba[1], std::lround(float((word >> 5) & 63) * 255.f / 63.f));
        EXPECT_EQ(rgba[2], std::lround(float((word >> 11) & 31) * 255.f / 31.f));
        EXPECT_EQ(rgba[3], 255);
    }
}
