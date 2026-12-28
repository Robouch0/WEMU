#include <bit>
#include <cstring>
#include <format>

#include "TestFixture.hpp"
#include "cpu/interpreter/SyscallHandler.hpp"
#include "gfx/Gx2BufferSnapshots.hpp"
#include "gfx/Gx2CommandStream.hpp"
#include "gfx/Gx2Replayer.hpp"
#include "gfx/LatteSurfaceLayout.hpp"
#include "gfx/PrimitiveAssembly.hpp"
#include "gfx/SpirvCompiler.hpp"
#include "gfx/SurfaceLayout.hpp"
#include "gfx/TextureFormat.hpp"
#include "gfx/VulkanRasterBackend.hpp"
#include "hle/CoreinitExtra.hpp"
#include "hle/Gx2.hpp"
#include "hle/Libc.hpp"
#include "hle/MemHeap.hpp"
#include "utils/DisplayTiming.hpp"

// GX2 command capture: render calls are recorded into the command stream for later Vulkan replay.
class Gx2CaptureTest : public InstructionTest {
    protected:
        void SetUp() override
        {
            InstructionTest::SetUp();
            RegisterGx2Functions();
            Core::Gfx::gx2Stream().clear();
        }

        static void call(const char *name) { Core::syscallHandler.get(name)(*cpu); }

        // Sample inside the TV interval covered by a source pixel. Rounding a
        // scaled center directly can select its neighbor at fractional ratios.
        static std::size_t scanOffset(unsigned x, unsigned y, unsigned width, unsigned height)
        {
            const auto firstX = (std::uint64_t(x) * Core::Gfx::Gx2Replayer::kWidth + width - 1) / width;
            const auto endX = ((std::uint64_t(x) + 1) * Core::Gfx::Gx2Replayer::kWidth + width - 1) / width;
            const auto firstY = (std::uint64_t(y) * Core::Gfx::Gx2Replayer::kHeight + height - 1) / height;
            const auto endY = ((std::uint64_t(y) + 1) * Core::Gfx::Gx2Replayer::kHeight + height - 1) / height;
            const auto tx = (firstX + endX - 1) / 2;
            const auto ty = (firstY + endY - 1) / 2;
            return (ty * Core::Gfx::Gx2Replayer::kWidth + tx) * 4;
        }


        void surface(std::uint32_t header, std::uint32_t image, std::uint32_t size, std::uint32_t width, std::uint32_t height, std::uint32_t pitch,
                     std::uint32_t tile)
        {
            for (std::uint32_t off = 0; off < 0x74; off += 4)
                cpu->m_memory.write<std::uint32_t>(header + off, 0);
            cpu->m_memory.write<std::uint32_t>(header, 1);
            cpu->m_memory.write<std::uint32_t>(header + 4, width);
            cpu->m_memory.write<std::uint32_t>(header + 8, height);
            cpu->m_memory.write<std::uint32_t>(header + 0xC, 1);
            cpu->m_memory.write<std::uint32_t>(header + 0x14, 0x1A);
            cpu->m_memory.write<std::uint32_t>(header + 0x20, size);
            cpu->m_memory.write<std::uint32_t>(header + 0x24, image);
            cpu->m_memory.write<std::uint32_t>(header + 0x30, tile);
            cpu->m_memory.write<std::uint32_t>(header + 0x3C, pitch);
        }

        void copySurface(std::uint32_t source, std::uint32_t dest)
        {
            cpu->m_gpr[3] = source;
            cpu->m_gpr[4] = cpu->m_gpr[5] = cpu->m_gpr[7] = cpu->m_gpr[8] = 0;
            cpu->m_gpr[6] = dest;
            call("GX2CopySurface");
        }
};

TEST_F(Gx2CaptureTest, RenderedImageSurvivesCompatibleFormatViews)
{
    using namespace Core::Gfx;
    constexpr unsigned color = 0x28001000, scan = 0x28002000, image = 0x28010000;
    surface(color, image, 256, 8, 8, 8, 1);
    surface(scan, image, 256, 8, 8, 8, 1);
    cpu->m_memory.write<unsigned>(color + 0x14, 0x219);
    cpu->m_memory.write<unsigned>(scan + 0x14, 0x19);
    cpu->m_gpr[3] = color;
    cpu->m_fpr[1] = .25;
    cpu->m_fpr[2] = .5;
    cpu->m_fpr[3] = .75;
    cpu->m_fpr[4] = 1;
    call("GX2ClearColor");
    cpu->m_gpr[3] = scan;
    cpu->m_gpr[4] = 1;
    call("GX2CopyColorBufferToScanBuffer");
    gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
    Gx2Replayer reference;
    reference.replay(gx2Stream(), &cpu->m_memory);
    const auto &pixels = reference.framebuffer();
    ASSERT_GE(pixels.size(), 4u);
    EXPECT_EQ((std::array{pixels[0], pixels[1], pixels[2]}), (std::array<std::uint8_t, 3>{64, 128, 191}));
    if (std::getenv("WEMU_TEST_VULKAN") && SpirvCompiler::available()) {
        Gx2Replayer native;
        native.setRasterBackend(std::make_shared<VulkanRasterBackend>(true, true));
        native.replay(gx2Stream(), &cpu->m_memory);
        EXPECT_EQ(native.framebuffer(), pixels);
    }
}

TEST_F(Gx2CaptureTest, SrgbScanBuffersEncodeTheCopiedColorBuffer)
{
    // GX2SetTVBuffer with an SRGB format makes CopyColorBufferToScanBuffer encode the linear colour
    // buffer (MK8 does this): the display receives sRGB bytes.
    using namespace Core::Gfx;
    constexpr unsigned color = 0x28001000, image = 0x28010000;
    for (const unsigned scanFormat: {0x1Au, 0x41Au}) {
        SCOPED_TRACE(scanFormat);
        gx2Stream().clear();
        cpu->m_gpr[3] = 0x30000000;
        cpu->m_gpr[4] = 0x708000;
        cpu->m_gpr[5] = 3;
        cpu->m_gpr[6] = scanFormat;
        cpu->m_gpr[7] = 2;
        call("GX2SetTVBuffer");
        ASSERT_EQ(gx2Stream().commands().back().type, Gx2Cmd::SetScanBuffer);
        EXPECT_EQ(gx2Stream().commands().back().gpr[0], 1u);
        EXPECT_EQ(gx2Stream().commands().back().gpr[1], scanFormat);
        surface(color, image, 256, 8, 8, 8, 1);
        cpu->m_gpr[3] = color;
        cpu->m_fpr[1] = .5;
        cpu->m_fpr[2] = 0;
        cpu->m_fpr[3] = 1;
        cpu->m_fpr[4] = 1;
        call("GX2ClearColor");
        cpu->m_gpr[3] = color;
        cpu->m_gpr[4] = 1;
        call("GX2CopyColorBufferToScanBuffer");
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        Gx2Replayer reference;
        reference.replay(gx2Stream(), &cpu->m_memory);
        const auto &pixels = reference.framebuffer();
        ASSERT_GE(pixels.size(), 4u);
        // Linear .5 (byte 128) encodes to 188; black and white are fixed points.
        EXPECT_EQ((std::array{pixels[0], pixels[1], pixels[2]}),
                  (scanFormat == 0x41A ? std::array<std::uint8_t, 3>{188, 0, 255} : std::array<std::uint8_t, 3>{128, 0, 255}));
        if (std::getenv("WEMU_TEST_VULKAN") && SpirvCompiler::available()) {
            Gx2Replayer native;
            native.setRasterBackend(std::make_shared<VulkanRasterBackend>(true, true));
            native.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ(native.framebuffer(), pixels);
        }
    }
    // The GamePad buffer is recorded for its own scan target.
    gx2Stream().clear();
    cpu->m_gpr[6] = 0x41A;
    call("GX2SetDRCBuffer");
    ASSERT_EQ(gx2Stream().commands().back().type, Gx2Cmd::SetScanBuffer);
    EXPECT_EQ(gx2Stream().commands().back().gpr[0], 4u);
}

TEST_F(Gx2CaptureTest, SrgbScanBuffersEncodeEveryByteValue)
{
    using namespace Core::Gfx;
    constexpr unsigned color = 0x28001000, image = 0x28100000;
    constexpr unsigned kWidth = Gx2Replayer::kWidth, kHeight = Gx2Replayer::kHeight;
    // At the TV's size, then scaled up from half of it.
    for (const unsigned scale: {1u, 2u}) {
        SCOPED_TRACE(scale);
        const unsigned width = kWidth / scale, height = kHeight / scale;
        surface(color, image, width * height * 4, width, height, width, 1);
        auto *source = cpu->m_memory.hostPtr(image, std::size_t(width) * height * 4);
        ASSERT_NE(source, nullptr);
        for (std::size_t i = 0; i < std::size_t(width) * height * 4; ++i)
            source[i] = static_cast<std::uint8_t>(i / 4 + i % 4 * 85);
        gx2Stream().clear();
        cpu->m_gpr[3] = 0x30000000;
        cpu->m_gpr[4] = 0x708000;
        cpu->m_gpr[5] = 3;
        cpu->m_gpr[6] = 0x41A;
        cpu->m_gpr[7] = 2;
        call("GX2SetTVBuffer");
        cpu->m_gpr[3] = color;
        cpu->m_gpr[4] = 1;
        call("GX2CopyColorBufferToScanBuffer");
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        Gx2Replayer replay;
        replay.replay(gx2Stream(), &cpu->m_memory);
        const auto &pixels = replay.framebuffer();
        ASSERT_EQ(pixels.size(), std::size_t(kWidth) * kHeight * 4);
        for (unsigned y = 0; y < kHeight; y += 90)
            for (unsigned x = 0; x < kWidth; ++x)
                for (unsigned c = 0; c < 4; ++c) {
                    const auto stored = source[(std::size_t(y / scale) * width + x / scale) * 4 + c];
                    const double linear = stored / 255., encoded = linear <= .0031308 ? linear * 12.92 : 1.055 * std::pow(linear, 1 / 2.4) - .055;
                    const auto expected = c == 3 ? stored : static_cast<std::uint8_t>(std::lround(encoded * 255));
                    ASSERT_EQ(pixels[(std::size_t(y) * kWidth + x) * 4 + c], expected) << x << ',' << y << ',' << c << " stored " << unsigned(stored);
                }
    }
}

TEST_F(Gx2CaptureTest, HiZSizeCoversDepthTilesAndScalesWithSurfaceSize)
{
    constexpr unsigned header = 0x28001000, sizeOut = 0x28002000, alignOut = 0x28002004;
    unsigned small{};
    for (const auto shape: {std::array{8u, 8u, 1u}, std::array{1440u, 810u, 1u}, std::array{1440u, 810u, 2u}}) {
        surface(header, 0x28010000, 256, shape[0], shape[1], shape[0], 4);
        cpu->m_memory.write<unsigned>(header + 0xC, shape[2]);
        cpu->m_memory.write<unsigned>(header + 0x14, 0x80E);
        cpu->m_gpr[3] = header;
        cpu->m_gpr[4] = sizeOut;
        cpu->m_gpr[5] = alignOut;
        call("GX2CalcDepthBufferHiZInfo");
        const auto bytes = cpu->m_memory.read<unsigned>(sizeOut);
        const auto alignment = cpu->m_memory.read<unsigned>(alignOut);
        ASSERT_GE(alignment, 256u);
        EXPECT_TRUE(std::has_single_bit(alignment));
        EXPECT_EQ(bytes % alignment, 0u);
        EXPECT_GE(bytes, ((shape[0] + 7) / 8) * ((shape[1] + 7) / 8) * shape[2] * 4);
        if (shape[0] == 8)
            small = bytes;
        else
            EXPECT_GT(bytes, small);
    }
    cpu->m_memory.write<unsigned>(header + 8, 0);
    cpu->m_gpr[3] = header;
    cpu->m_gpr[4] = sizeOut;
    cpu->m_gpr[5] = alignOut;
    call("GX2CalcDepthBufferHiZInfo");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(sizeOut), 0u);
}

TEST_F(Gx2CaptureTest, StreamOutWritesMaskedComponentsWithoutRasterizingAndRestoresOffsets)
{
    using namespace Core::Gfx;
    constexpr unsigned shader = 0x2B001000, program = 0x2B002000, vertices = 0x2B003000;
    constexpr unsigned buffer0 = 0x2B004000, buffer1 = 0x2B004100, context0 = 0x2B005000, context1 = 0x2B005100;
    constexpr unsigned data0 = 0x2B010000, data1 = 0x2B020000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    for (unsigned off = 0; off < 0x140; off += 4)
        cpu->m_memory.write<unsigned>(shader + off, 0);
    const unsigned words[]{1u << 15, (0x20u << 23) | (5u << 12) | 3u, 0, (0x21u << 23) | (1u << 21) | (3u << 12) | 1u};
    for (unsigned i = 0; i < 4; ++i)
        cpu->m_memory.write<unsigned>(program + i * 4, std::byteswap(words[i]));
    cpu->m_memory.write<unsigned>(shader + 0xD0, sizeof(words));
    cpu->m_memory.write<unsigned>(shader + 0xD4, program);
    cpu->m_memory.write<unsigned>(shader + 0x40, 1);
    cpu->m_memory.write<unsigned>(shader + 0x110, 1);
    cpu->m_memory.write<unsigned>(shader + 0x114, 16);
    cpu->m_memory.write<unsigned>(shader + 0x118, 8);
    for (unsigned i = 0; i < 12; ++i)
        cpu->m_memory.write<unsigned>(vertices + i * 4, std::bit_cast<unsigned>(float(i + 1)));
    for (unsigned offset = 0; offset < 64; offset += 4)
        cpu->m_memory.write<unsigned>(data0 + offset, 0xCDCDCDCD);
    for (const auto config: {std::array{buffer0, data0, context0, 64u}, std::array{buffer1, data1, context1, 32u}}) {
        for (unsigned off = 0; off < 32; off += 4)
            cpu->m_memory.write<unsigned>(config[0] + off, 0);
        cpu->m_memory.write<unsigned>(config[0], config[3]);
        cpu->m_memory.write<unsigned>(config[0] + 4, config[1]);
        cpu->m_memory.write<unsigned>(config[0] + 28, config[2]);
    }
    Gx2Command fetch{Gx2Cmd::SetFetchShader};
    fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    gx2Stream().push(fetch);
    record("GX2SetVertexShader", {shader});
    record("GX2SetAttribBuffer", {0, 48, 16, vertices});
    record("GX2SetStreamOutBuffer", {0, buffer0});
    record("GX2SetStreamOutBuffer", {1, buffer1});
    record("GX2SetStreamOutContext", {0, buffer0, 1});
    record("GX2SetStreamOutContext", {1, buffer1, 1});
    record("GX2SetStreamOutEnable", {1});
    Gx2Command discard{Gx2Cmd::SetRasterizerClipControl};
    discard.gpr = {0, 1, 1};
    gx2Stream().push(discard);
    record("GX2DrawEx", {1, 3, 0, 1});
    record("GX2SaveStreamOutContext", {0, buffer0});
    record("GX2SaveStreamOutContext", {1, buffer1});
    Gx2BufferSnapshots submitted;
    submitted.capture(gx2Stream(), cpu->m_memory);
    cpu->m_memory.write<unsigned>(vertices, std::bit_cast<unsigned>(999.f));
    Gx2Replayer replay;
    replay.replay(gx2Stream(), &cpu->m_memory);
    const auto word = [&](unsigned address) { return std::byteswap(cpu->m_memory.read<unsigned>(address)); };
    for (unsigned vertex = 0; vertex < 3; ++vertex) {
        EXPECT_EQ(word(data0 + vertex * 16), std::bit_cast<unsigned>(float(vertex * 4 + 1)));
        EXPECT_EQ(word(data0 + vertex * 16 + 4), 0xCDCDCDCDu);
        EXPECT_EQ(word(data0 + vertex * 16 + 8), std::bit_cast<unsigned>(float(vertex * 4 + 3)));
        EXPECT_EQ(word(data0 + vertex * 16 + 12), 0xCDCDCDCDu);
        EXPECT_EQ(word(data1 + vertex * 8), vertex);
    }
    EXPECT_EQ(word(context0), 12u);
    EXPECT_EQ(word(context1), 6u);
    cpu->m_memory.write<unsigned>(vertices, std::bit_cast<unsigned>(1.f));
    gx2Stream().clear();
    record("GX2SetStreamOutContext", {0, buffer0, 0});
    record("GX2SetStreamOutContext", {1, buffer1, 0});
    record("GX2DrawEx", {1, 1, 2, 1});
    record("GX2SaveStreamOutContext", {0, buffer0});
    replay.replay(gx2Stream(), &cpu->m_memory);
    EXPECT_EQ(word(data0 + 48), std::bit_cast<unsigned>(9.f));
    EXPECT_EQ(word(data1 + 24), 2u);
    EXPECT_EQ(word(context0), 16u);

    // Exercise the worker path with disjoint output records, then reject an overflowing append atomically.
    if (std::getenv("WEMU_TEST_VULKAN")) {
        replay.setRasterBackend(std::make_shared<VulkanRasterBackend>());
        replay.setStreamOutVerificationInterval(1);
    }
    gx2Stream().clear();
    for (unsigned i = 0; i < 64 * 4; ++i)
        cpu->m_memory.write<unsigned>(vertices + i * 4, std::bit_cast<unsigned>(float(i + 1)));
    cpu->m_memory.write<unsigned>(buffer0, 64 * 16);
    cpu->m_memory.write<unsigned>(buffer1, 64 * 8);
    record("GX2SetAttribBuffer", {0, 64 * 16, 16, vertices});
    record("GX2SetStreamOutBuffer", {0, buffer0});
    record("GX2SetStreamOutBuffer", {1, buffer1});
    record("GX2SetStreamOutContext", {0, buffer0, 1});
    record("GX2SetStreamOutContext", {1, buffer1, 1});
    record("GX2DrawEx", {1, 64, 0, 1});
    record("GX2SaveStreamOutContext", {0, buffer0});
    replay.replay(gx2Stream(), &cpu->m_memory);
    for (unsigned vertex = 0; vertex < 64; ++vertex) {
        EXPECT_EQ(word(data0 + vertex * 16), std::bit_cast<unsigned>(float(vertex * 4 + 1)));
        EXPECT_EQ(word(data0 + vertex * 16 + 8), std::bit_cast<unsigned>(float(vertex * 4 + 3)));
        EXPECT_EQ(word(data1 + vertex * 8), vertex);
    }
    EXPECT_EQ(word(context0), 256u);
    if (std::getenv("WEMU_TEST_VULKAN")) {
        EXPECT_EQ(replay.nativeStreamOutPasses(), 1u);
        EXPECT_EQ(replay.comparedStreamOutPasses(), 1u);
        const auto repeat = [&] {
            gx2Stream().clear();
            record("GX2SetStreamOutContext", {0, buffer0, 1});
            record("GX2SetStreamOutContext", {1, buffer1, 1});
            record("GX2DrawEx", {1, 64, 0, 1});
            record("GX2SaveStreamOutContext", {0, buffer0});
            replay.replay(gx2Stream(), &cpu->m_memory);
        };
        repeat();
        EXPECT_EQ(replay.streamOutInputReuses(), 1u);
        EXPECT_EQ(word(data0), std::bit_cast<unsigned>(1.f));
        // Identical bindings do not establish identical inputs: check actual submitted bytes.
        cpu->m_memory.write<unsigned>(vertices, std::bit_cast<unsigned>(42.f));
        repeat();
        EXPECT_EQ(replay.streamOutInputReuses(), 1u);
        EXPECT_EQ(word(data0), std::bit_cast<unsigned>(42.f));
        repeat();
        EXPECT_EQ(replay.streamOutInputReuses(), 2u);
        // The same bytes with a different component selection require another conversion.
        gx2Stream().clear();
        fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x02010003, 3};
        gx2Stream().push(fetch);
        record("GX2SetStreamOutContext", {0, buffer0, 1});
        record("GX2SetStreamOutContext", {1, buffer1, 1});
        record("GX2DrawEx", {1, 64, 0, 1});
        replay.replay(gx2Stream(), &cpu->m_memory);
        EXPECT_EQ(replay.streamOutInputReuses(), 2u);
        EXPECT_EQ(word(data0), std::bit_cast<unsigned>(3.f));
        EXPECT_EQ(word(data0 + 8), std::bit_cast<unsigned>(42.f));
    }
    gx2Stream().clear();
    cpu->m_memory.write<unsigned>(data0 + 64 * 16, 0xABABABAB);
    record("GX2DrawEx", {1, 1, 0, 1});
    record("GX2SaveStreamOutContext", {0, buffer0});
    replay.replay(gx2Stream(), &cpu->m_memory);
    EXPECT_EQ(word(data0 + 64 * 16), 0xABABABABu);
    EXPECT_EQ(word(context0), 256u);
    if (!std::getenv("WEMU_TEST_VULKAN"))
        return;
    replay.setStreamOutVerificationInterval(0);
    constexpr unsigned deferredPassCount = 36; // Cross both the replay and queue-submission batch limits.
    cpu->m_memory.write<unsigned>(buffer0, deferredPassCount * 64 * 16);
    cpu->m_memory.write<unsigned>(buffer1, deferredPassCount * 64 * 8);
    for (unsigned off = 0; off < deferredPassCount * 64 * 16; off += 4)
        cpu->m_memory.write<unsigned>(data0 + off, 0xCDCDCDCD);
    gx2Stream().clear();
    record("GX2SetStreamOutBuffer", {0, buffer0});
    record("GX2SetStreamOutBuffer", {1, buffer1});
    record("GX2SetStreamOutContext", {0, buffer0, 1});
    record("GX2SetStreamOutContext", {1, buffer1, 1});
    for (unsigned pass = 0; pass < deferredPassCount; ++pass)
        record("GX2DrawEx", {1, 64, 0, 1});
    record("GX2SaveStreamOutContext", {0, buffer0});
    const auto deferredBefore = replay.deferredStreamOutPasses();
    replay.replay(gx2Stream(), &cpu->m_memory);
    const auto *deferSetting = std::getenv("WEMU_NATIVE_STREAMOUT_DEFER");
    const bool deferred = !deferSetting || deferSetting[0] != '0';
    EXPECT_EQ(replay.deferredStreamOutPasses() - deferredBefore, deferred ? deferredPassCount : 0u);
    EXPECT_EQ(word(context0), deferredPassCount * 256);
    for (unsigned pass = 0; pass < deferredPassCount; ++pass)
        for (unsigned vertex = 0; vertex < 64; ++vertex) {
            const auto address = data0 + (pass * 64 + vertex) * 16;
            EXPECT_EQ(word(address), std::bit_cast<unsigned>(float(vertex * 4 + 3)));
            EXPECT_EQ(word(address + 8), std::bit_cast<unsigned>(vertex ? float(vertex * 4 + 1) : 42.f));
            EXPECT_EQ(word(address + 4), 0xCDCDCDCDu);
            EXPECT_EQ(word(address + 12), 0xCDCDCDCDu);
            EXPECT_EQ(word(data1 + (pass * 64 + vertex) * 8), vertex);
        }
    // The next pass fetches the first pass's pending output, so it must see the new
    // GPU words before its inputs are copied, even with no graphics draw in between.
    gx2Stream().clear();
    fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    gx2Stream().push(fetch);
    record("GX2SetAttribBuffer", {0, 64 * 16, 16, vertices});
    record("GX2SetStreamOutContext", {0, buffer0, 1});
    record("GX2SetStreamOutContext", {1, buffer1, 1});
    record("GX2DrawEx", {1, 64, 0, 1});
    fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 0};
    gx2Stream().push(fetch);
    record("GX2SetAttribBuffer", {0, 64 * 16, 16, data0});
    record("GX2DrawEx", {1, 64, 0, 1});
    record("GX2SaveStreamOutContext", {0, buffer0});
    replay.replay(gx2Stream(), &cpu->m_memory);
    for (unsigned pass = 0; pass < 2; ++pass)
        for (unsigned vertex = 0; vertex < 64; ++vertex) {
            const auto address = data0 + (pass * 64 + vertex) * 16;
            EXPECT_EQ(word(address), std::bit_cast<unsigned>(vertex ? float(vertex * 4 + 1) : 42.f));
            EXPECT_EQ(word(address + 8), std::bit_cast<unsigned>(float(vertex * 4 + 3)));
        }
    EXPECT_EQ(word(context0), 512u);
}

TEST_F(Gx2CaptureTest, StreamOutAppendsThePointsOfEveryInstance)
{
    using namespace Core::Gfx;
    constexpr unsigned shader = 0x2B001000, program = 0x2B002000, perInstance = 0x2B003000, perVertex = 0x2B008000;
    constexpr unsigned buffer = 0x2B004000, context = 0x2B005000, data = 0x2B010000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    for (unsigned off = 0; off < 0x140; off += 4)
        cpu->m_memory.write<unsigned>(shader + off, 0);
    // MEM_STREAM0: R1 (per instance) at 0, R2 (per vertex) at 4, R0 (vertex and instance index) at 8.
    constexpr unsigned write = (0x20u << 23) | (15u << 12) | 3u;
    const unsigned words[]{1u << 15, write, 4u | (2u << 15), write, 8u, write | (1u << 21)};
    for (unsigned i = 0; i < 6; ++i)
        cpu->m_memory.write<unsigned>(program + i * 4, std::byteswap(words[i]));
    cpu->m_memory.write<unsigned>(shader + 0xD0, sizeof(words));
    cpu->m_memory.write<unsigned>(shader + 0xD4, program);
    cpu->m_memory.write<unsigned>(shader + 0x40, 2);
    cpu->m_memory.write<unsigned>(shader + 0x44, 0);
    cpu->m_memory.write<unsigned>(shader + 0x48, 1);
    cpu->m_memory.write<unsigned>(shader + 0x110, 1);
    cpu->m_memory.write<unsigned>(shader + 0x114, 48);
    constexpr unsigned points = 3, instances = 40, firstPoint = 2;
    for (unsigned i = 0; i < instances * 4; ++i)
        cpu->m_memory.write<unsigned>(perInstance + i * 4, std::bit_cast<unsigned>(float(i + 1)));
    for (unsigned i = 0; i < (points + firstPoint) * 4; ++i)
        cpu->m_memory.write<unsigned>(perVertex + i * 4, std::bit_cast<unsigned>(float(1000 + i)));
    for (unsigned off = 0; off < 32; off += 4)
        cpu->m_memory.write<unsigned>(buffer + off, 0);
    cpu->m_memory.write<unsigned>(buffer, points * instances * 48);
    cpu->m_memory.write<unsigned>(buffer + 4, data);
    cpu->m_memory.write<unsigned>(buffer + 28, context);
    // The per-instance stream sits in one of the upper eight attribute buffers.
    Gx2Command fetch{Gx2Cmd::SetFetchShader};
    fetch.payload = {0, 10, 0, 0x813, 1, 1, 0x00010203, 3, 1, 1, 0, 0x813, 0, 0, 0x00010203, 3};
    Gx2Command discard{Gx2Cmd::SetRasterizerClipControl};
    discard.gpr = {0, 1, 1};
    Gx2Replayer replay;
    const auto check = [&] {
        gx2Stream().clear();
        for (unsigned off = 0; off < points * instances * 48; off += 4)
            cpu->m_memory.write<unsigned>(data + off, 0xCDCDCDCD);
        gx2Stream().push(fetch);
        record("GX2SetVertexShader", {shader});
        record("GX2SetAttribBuffer", {10, instances * 16, 16, perInstance});
        record("GX2SetAttribBuffer", {1, (points + firstPoint) * 16, 16, perVertex});
        record("GX2SetStreamOutBuffer", {0, buffer});
        record("GX2SetStreamOutContext", {0, buffer, 1});
        record("GX2SetStreamOutEnable", {1});
        gx2Stream().push(discard);
        record("GX2DrawEx", {1, points, firstPoint, instances});
        record("GX2SaveStreamOutContext", {0, buffer});
        Gx2BufferSnapshots submitted;
        submitted.capture(gx2Stream(), cpu->m_memory);
        // Replay reads the submitted bytes, not what the CPU writes next.
        const auto first = cpu->m_memory.read<unsigned>(perInstance);
        cpu->m_memory.write<unsigned>(perInstance, std::bit_cast<unsigned>(999.f));
        replay.replay(gx2Stream(), &cpu->m_memory);
        cpu->m_memory.write<unsigned>(perInstance, first);
        const auto word = [&](unsigned address) { return std::byteswap(cpu->m_memory.read<unsigned>(address)); };
        for (unsigned instance = 0; instance < instances; ++instance)
            for (unsigned point = 0; point < points; ++point) {
                const auto address = data + (instance * points + point) * 48;
                for (unsigned c = 0; c < 4; ++c) {
                    ASSERT_EQ(word(address + c * 4), std::bit_cast<unsigned>(float(instance * 4 + c + 1))) << instance << ' ' << point;
                    ASSERT_EQ(word(address + 16 + c * 4), std::bit_cast<unsigned>(float(1000 + (firstPoint + point) * 4 + c)))
                            << instance << ' ' << point;
                }
                ASSERT_EQ(word(address + 32), firstPoint + point) << instance;
                ASSERT_EQ(word(address + 44), instance) << point;
            }
        EXPECT_EQ(word(context), points * instances * 12);
    };
    check();
    if (!std::getenv("WEMU_TEST_VULKAN"))
        return;
    replay.setRasterBackend(std::make_shared<VulkanRasterBackend>());
    replay.setStreamOutVerificationInterval(1);
    check();
    EXPECT_EQ(replay.nativeStreamOutPasses(), 1u);
    EXPECT_EQ(replay.comparedStreamOutPasses(), 1u);
}

TEST_F(Gx2CaptureTest, StreamOutPointsSampleAndCompareTextures)
{
    using namespace Core::Gfx;
    constexpr unsigned shader = 0x2B001000, program = 0x2B002000, vertices = 0x2B003000, buffer = 0x2B004000, context = 0x2B005000;
    constexpr unsigned shadow = 0x2B006000, other = 0x2B006100, samplerWords = 0x2B006200, data = 0x2B010000;
    constexpr unsigned images[]{0x2B020000, 0x2B021000}, size = 4, pitch = 64, stride = 64;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    for (unsigned off = 0; off < 0x140; off += 4)
        cpu->m_memory.write<unsigned>(shader + off, 0);
    // R3 = SAMPLE_LZ, R4 = SAMPLE_C_LZ against R1.w, R6 = FETCH4; points with R1.w > 0.5 read a second texture into R5.
    constexpr unsigned write = (0x20u << 23) | (15u << 12) | 3u, coords = (1u << 23) | (2u << 26) | (3u << 29);
    constexpr unsigned result = 0x30000000u | (0x688u << 9);
    const std::vector<unsigned> words{8,
                                      (Latte::CF_TEX << 23) | (2u << 10),
                                      16,
                                      9u << 26,
                                      14,
                                      Latte::CF_TEX << 23,
                                      4,
                                      (0x0Eu << 23) | 1,
                                      3u << 15,
                                      write,
                                      4u | (4u << 15),
                                      write,
                                      8u | (5u << 15),
                                      write,
                                      12u | (6u << 15),
                                      write | (1u << 21),
                                      0x13u | (1u << 16),
                                      result | 3u,
                                      coords,
                                      0,
                                      0x1Bu | (1u << 16),
                                      result | 4u,
                                      coords,
                                      0,
                                      0x0Fu | (1u << 16),
                                      result | 6u,
                                      coords,
                                      0,
                                      0x13u | (1u << 8) | (1u << 16),
                                      result | 5u,
                                      coords,
                                      0,
                                      0x80000000u | 1u | (3u << 10) | (252u << 13),
                                      (Latte::OP2_PRED_SETGT << 7) | 12u};
    for (unsigned i = 0; i < words.size(); ++i)
        cpu->m_memory.write<unsigned>(program + i * 4, std::byteswap(words[i]));
    cpu->m_memory.write<unsigned>(shader + 0xD0, words.size() * 4);
    cpu->m_memory.write<unsigned>(shader + 0xD4, program);
    cpu->m_memory.write<unsigned>(shader + 0x40, 1);
    cpu->m_memory.write<unsigned>(shader + 0x44, 0);
    cpu->m_memory.write<unsigned>(shader + 0x110, 1);
    cpu->m_memory.write<unsigned>(shader + 0x114, stride);
    const auto texel = [](unsigned image, unsigned x, unsigned y) { return float((x * 5 + y * 3 + image * 7) % 16) / 16.f; };
    for (unsigned image = 0; image < 2; ++image) {
        surface(image ? other : shadow, images[image], pitch * size * 4, size, size, pitch, 1);
        for (const auto &[offset, value]: {std::pair{0u, 1u}, {0x14u, 0x80Eu}, {0x78u, 1u}, {0x80u, 1u}, {0x84u, 0x00010203u}})
            cpu->m_memory.write<unsigned>((image ? other : shadow) + offset, value);
        for (unsigned y = 0; y < size; ++y)
            for (unsigned x = 0; x < size; ++x)
                cpu->m_memory.write<unsigned>(images[image] + (y * pitch + x) * 4, std::byteswap(std::bit_cast<unsigned>(texel(image, x, y))));
    }
    constexpr unsigned most = 100;
    const auto input = [](unsigned point) { return std::array{float(point % 11) / 10.f, float(point % 7) / 6.f, 0.f, float(point % 13) / 16.f}; };
    for (unsigned i = 0; i < most; ++i)
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(vertices + (i * 4 + c) * 4, std::bit_cast<unsigned>(input(i)[c]));
    Gx2Command fetch{Gx2Cmd::SetFetchShader};
    fetch.payload = {0, 1, 0, 0x813, 0, 0, 0x00010203, 3};
    Gx2Command discard{Gx2Cmd::SetRasterizerClipControl};
    discard.gpr = {0, 1, 1};
    // One serial pass, and one shared between threads.
    for (const unsigned points: {20u, most})
        for (const unsigned filter: {0u, 1u})
            for (const unsigned function: {1u, 3u, 4u}) {
                SCOPED_TRACE(std::format("points={} filter={} function={}", points, filter, function));
                TextureSampler sampler;
                sampler.regs[0] = 2u | (2u << 3) | (filter << 9) | (filter << 12) | (function << 26);
                for (unsigned i = 0; i < 3; ++i)
                    cpu->m_memory.write<unsigned>(samplerWords + i * 4, sampler.regs[i]);
                for (unsigned off = 0; off < 32; off += 4)
                    cpu->m_memory.write<unsigned>(buffer + off, 0);
                cpu->m_memory.write<unsigned>(buffer, points * stride);
                cpu->m_memory.write<unsigned>(buffer + 4, data);
                cpu->m_memory.write<unsigned>(buffer + 28, context);
                gx2Stream().clear();
                gx2Stream().push(fetch);
                record("GX2SetVertexShader", {shader});
                record("GX2SetAttribBuffer", {1, most * 16, 16, vertices});
                record("GX2SetVertexTexture", {shadow, 0});
                record("GX2SetVertexTexture", {other, 1});
                record("GX2SetVertexSampler", {samplerWords, 0});
                record("GX2SetStreamOutBuffer", {0, buffer});
                record("GX2SetStreamOutContext", {0, buffer, 1});
                record("GX2SetStreamOutEnable", {1});
                gx2Stream().push(discard);
                record("GX2DrawEx", {1, points, 0, 1});
                record("GX2SaveStreamOutContext", {0, buffer});
                Gx2Replayer replay;
                replay.replay(gx2Stream(), &cpu->m_memory);
                const auto word = [&](unsigned address) { return std::byteswap(cpu->m_memory.read<unsigned>(address)); };
                ASSERT_EQ(word(context), points * stride / 4);
                for (unsigned point = 0; point < points; ++point) {
                    const auto in = input(point);
                    const auto sample = [&](auto &&value) {
                        return sampler.sample(size, size, in[0], in[1],
                                              [&](unsigned x, unsigned y) { return std::array{value(x, y), 0.f, 0.f, 1.f}; })[0];
                    };
                    const auto compared = sample([&](unsigned x, unsigned y) { return depthCompare(in[3], texel(0, x, y), function) ? 1.f : 0.f; });
                    const auto second = in[3] > .5f ? sample([&](unsigned x, unsigned y) { return texel(1, x, y); }) : 0.f;
                    const auto at = [&](unsigned value) { return std::bit_cast<float>(word(data + point * stride + value * 4)); };
                    ASSERT_NEAR(at(0), sample([&](unsigned x, unsigned y) { return texel(0, x, y); }), 1e-5f) << point;
                    for (unsigned c = 0; c < 4; ++c)
                        ASSERT_NEAR(at(4 + c), compared, 1e-5f) << point;
                    ASSERT_NEAR(at(8), second, 1e-5f) << point;
                    const auto taps = sampler.gather(size, size, in[0], in[1],
                                                     [&](unsigned x, unsigned y) { return std::array{texel(0, x, y), 0.f, 0.f, 1.f}; });
                    for (unsigned c = 0; c < 4; ++c)
                        ASSERT_EQ(at(12 + c), taps[c]) << point;
                }
            }

    // Passes shaded on other threads give the same bytes as on the replay thread, whatever the next
    // ones do to what they read: an output read as attributes, attributes then texels overwritten.
    constexpr unsigned points = 60, second = 0x2B014000, records = 0x2B018000;
    const std::array<std::array<unsigned, 3>, 5> passes{{{data, vertices, points}, // samples both images
                                                         {second, data, points}, // reads the first pass's records
                                                         {vertices, second, points / 4}, // overwrites the first pass's attributes
                                                         {images[1], data, pitch * size * 4 / stride}, // overwrites a bound texture
                                                         {records, data, points}}}; // samples the new texels
    const auto run = [&](bool parallel, bool verified = false) {
        for (unsigned i = 0; i < most; ++i)
            for (unsigned c = 0; c < 4; ++c)
                cpu->m_memory.write<unsigned>(vertices + (i * 4 + c) * 4, std::bit_cast<unsigned>(input(i)[c]));
        for (unsigned y = 0; y < size; ++y)
            for (unsigned x = 0; x < pitch; ++x)
                cpu->m_memory.write<unsigned>(images[1] + (y * pitch + x) * 4, std::byteswap(std::bit_cast<unsigned>(texel(1, x, y))));
        for (const auto address: {data, second, records})
            for (unsigned off = 0; off < points * stride; off += 4)
                cpu->m_memory.write<unsigned>(address + off, 0xCDCDCDCD);
        gx2Stream().clear();
        record("GX2SetVertexShader", {shader});
        record("GX2SetVertexTexture", {shadow, 0});
        record("GX2SetVertexTexture", {other, 1});
        record("GX2SetVertexSampler", {samplerWords, 0});
        record("GX2SetStreamOutEnable", {1});
        gx2Stream().push(discard);
        for (const auto &[output, attributes, count]: passes) {
            // Records are little-endian, the initial attributes big-endian.
            auto layout = fetch;
            if (attributes != vertices)
                layout.payload[7] = 0;
            gx2Stream().push(layout);
            cpu->m_memory.write<unsigned>(buffer, count * stride);
            cpu->m_memory.write<unsigned>(buffer + 4, output);
            record("GX2SetAttribBuffer", {1, count * stride, attributes == vertices ? 16 : stride, attributes});
            record("GX2SetStreamOutBuffer", {0, buffer});
            record("GX2SetStreamOutContext", {0, buffer, 1});
            record("GX2DrawEx", {1, count, 0, 1});
        }
        Gx2Replayer replay;
        replay.setParallelStreamOut(parallel);
        replay.setStreamOutVerificationInterval(verified);
        replay.replay(gx2Stream(), &cpu->m_memory);
        // The pass that writes to a bound texture stays on the replay thread.
        EXPECT_EQ(replay.backgroundStreamOutPasses(), parallel ? passes.size() - 1 : 0u);
        EXPECT_EQ(replay.comparedStreamOutPasses(), verified ? passes.size() - 1 : 0u);
        std::vector<unsigned> words;
        for (const auto &[output, attributes, count]: passes)
            for (unsigned off = 0; off < count * stride; off += 4)
                words.push_back(cpu->m_memory.read<unsigned>(output + off));
        return words;
    };
    const auto serial = run(false);
    EXPECT_EQ(std::ranges::count(serial, 0xCDCDCDCDu), 0);
    for (unsigned attempt = 0; attempt < 8; ++attempt)
        ASSERT_EQ(run(true, attempt % 2), serial) << attempt;
}

TEST_F(Gx2CaptureTest, DepthStencilControlCapturesStackArgumentsInDirectAndRegisterForms)
{
    constexpr unsigned reg = 0x28001000;
    cpu->m_gpr[1] = 0x2800F000;
    const auto invoke = [&](const char *name, const auto &args) {
        for (unsigned i = 0; i < args.size(); ++i)
            if (i < 8)
                cpu->m_gpr[3 + i] = args[i];
            else
                cpu->m_memory.write<unsigned>(cpu->m_gpr[1] + 8 + (i - 8) * 4, args[i]);
        call(name);
    };
    const std::array<unsigned, 13> args{1, 0, 3, 1, 1, 7, 0, 0, 4, 2, 6, 3, 5};
    const unsigned expected = 1u | (1u << 1) | (3u << 4) | (1u << 7) | (7u << 8) | (4u << 11) | (2u << 20) | (5u << 23) | (6u << 26) | (3u << 29);
    invoke("GX2SetDepthStencilControl", args);
    ASSERT_EQ(Core::Gfx::gx2Stream().size(), 1u);
    EXPECT_EQ(Core::Gfx::gx2Stream().commands().back().payload, (std::vector<unsigned>{expected}));
    std::array<unsigned, 14> initArgs{reg};
    std::copy(args.begin(), args.end(), initArgs.begin() + 1);
    invoke("GX2InitDepthStencilControlReg", initArgs);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(reg), expected);
    cpu->m_gpr[3] = reg;
    call("GX2SetDepthStencilControlReg");
    cpu->m_memory.write<unsigned>(reg, 0);
    EXPECT_EQ(Core::Gfx::gx2Stream().commands().back().payload, (std::vector<unsigned>{expected}));
}

TEST_F(Gx2CaptureTest, ResourceBufferSizeRoundsUpAndRejectsOverflow)
{
    constexpr unsigned buffer = 0x28001000;
    cpu->m_gpr[3] = 0x3110;
    call("GX2RGetBufferAlignment");
    EXPECT_EQ(cpu->m_gpr[3], 256u);
    cpu->m_memory.write<unsigned>(buffer + 4, 13);
    cpu->m_memory.write<unsigned>(buffer + 8, 5);
    cpu->m_gpr[3] = buffer;
    call("GX2RGetBufferAllocationSize");
    EXPECT_EQ(cpu->m_gpr[3], 128u);
    cpu->m_memory.write<unsigned>(buffer + 4, 0x80000001);
    cpu->m_memory.write<unsigned>(buffer + 8, 2);
    cpu->m_gpr[3] = buffer;
    call("GX2RGetBufferAllocationSize");
    EXPECT_EQ(cpu->m_gpr[3], 0u);
}

TEST_F(Gx2CaptureTest, UserBufferCreationAndLockExposeCallerStorage)
{
    constexpr unsigned buffer = 0x28001000, storage = 0x28002000;
    cpu->m_memory.write<unsigned>(buffer, 0x3110);
    cpu->m_memory.write<unsigned>(buffer + 4, 4);
    cpu->m_memory.write<unsigned>(buffer + 8, 32);
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[4] = storage;
    cpu->m_gpr[5] = 64;
    call("GX2RCreateBufferUserMemory");
    EXPECT_EQ(cpu->m_gpr[3], 0u);
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[4] = storage;
    cpu->m_gpr[5] = 128;
    call("GX2RCreateBufferUserMemory");
    ASSERT_EQ(cpu->m_gpr[3], 1u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(buffer + 12), storage);
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[4] = 1u << 22;
    call("GX2RLockBufferEx");
    ASSERT_EQ(cpu->m_gpr[3], storage);
    cpu->m_memory.write<unsigned>(cpu->m_gpr[3], 0x12345678);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(storage), 0x12345678u);
    cpu->m_gpr[3] = buffer;
    call("GX2RUnlockBufferEx");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(buffer), 0x3110u);
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[4] = 2;
    cpu->m_gpr[5] = 16;
    cpu->m_gpr[6] = 32;
    call("GX2RSetAttributeBuffer");
    const auto &binding = Core::Gfx::gx2Stream().commands().back();
    EXPECT_EQ(binding.type, Core::Gfx::Gx2Cmd::SetAttribBuffer);
    EXPECT_EQ(binding.gpr[0], 2u);
    EXPECT_EQ(binding.gpr[1], 128u);
    EXPECT_EQ(binding.gpr[2], 16u);
    EXPECT_EQ(binding.gpr[3], storage + 32);
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[4] = 0;
    call("GX2RDestroyBufferEx");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(buffer + 12), storage); // caller still owns the memory
}

TEST_F(Gx2CaptureTest, OwnedResourceBuffersAllocateAlignedStorageAndReleaseIt)
{
    RegisterMemHeapFunctions();
    constexpr unsigned buffer = 0x28001000;
    cpu->m_memory.write<unsigned>(buffer, 0x3110 | (1u << 30));
    cpu->m_memory.write<unsigned>(buffer + 4, 13);
    cpu->m_memory.write<unsigned>(buffer + 8, 5);
    cpu->m_memory.write<unsigned>(buffer + 12, 0);
    cpu->m_gpr[3] = buffer;
    call("GX2RCreateBuffer");
    ASSERT_EQ(cpu->m_gpr[3], 1u);
    const auto storage = cpu->m_memory.read<unsigned>(buffer + 12);
    ASSERT_NE(storage, 0u);
    EXPECT_EQ(storage % 256, 0u);
    ASSERT_NE(cpu->m_memory.hostPtr(storage, 128), nullptr);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(buffer), 0x3110u | (1u << 29));
    cpu->m_gpr[3] = buffer;
    call("GX2RBufferExists");
    EXPECT_EQ(cpu->m_gpr[3], 1u);
    cpu->m_gpr[3] = buffer;
    call("GX2RCreateBuffer");
    EXPECT_EQ(cpu->m_gpr[3], 0u); // an existing buffer is not leaked/replaced
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[4] = 1u << 19;
    call("GX2RDestroyBufferEx");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(buffer + 12), storage);
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[4] = 0;
    call("GX2RDestroyBufferEx");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(buffer + 12), 0u);
    cpu->m_gpr[3] = buffer;
    call("GX2RBufferExists");
    EXPECT_EQ(cpu->m_gpr[3], 0u);
    cpu->m_gpr[3] = buffer;
    call("GX2RCreateBuffer");
    ASSERT_EQ(cpu->m_gpr[3], 1u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(buffer + 12), storage); // freed range is reusable
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[4] = 0;
    call("GX2RDestroyBufferEx");
    cpu->m_memory.write<unsigned>(buffer + 4, 0x80000001);
    cpu->m_memory.write<unsigned>(buffer + 8, 2);
    cpu->m_gpr[3] = buffer;
    call("GX2RCreateBuffer");
    EXPECT_EQ(cpu->m_gpr[3], 0u);
}

TEST_F(Gx2CaptureTest, ResourceSurfacesPreserveCallerOwnershipAndAllocateMipStorage)
{
    RegisterMemHeapFunctions();
    constexpr unsigned header = 0x28019000, image = 0x28020000;
    surface(header, 0, 0, 32, 16, 0, 1);
    cpu->m_memory.write<unsigned>(header + 0x10, 3);
    cpu->m_gpr[3] = header;
    cpu->m_gpr[4] = 0x7803;
    call("GX2RCreateSurface");
    ASSERT_EQ(cpu->m_gpr[3], 1u);
    const auto storage = cpu->m_memory.read<unsigned>(header + 0x24);
    const auto mipmap = cpu->m_memory.read<unsigned>(header + 0x2C);
    const auto alignment = cpu->m_memory.read<unsigned>(header + 0x38);
    ASSERT_NE(storage, 0u);
    EXPECT_EQ(storage % alignment, 0u);
    EXPECT_GT(mipmap, storage);
    cpu->m_gpr[3] = header;
    cpu->m_gpr[4] = 0;
    call("GX2RDestroySurfaceEx");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(header + 0x24), 0u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(header + 0x2C), 0u);

    cpu->m_gpr[3] = header;
    cpu->m_gpr[4] = image;
    cpu->m_gpr[5] = image + 0x10000;
    cpu->m_gpr[6] = 0x20007803;
    call("GX2RCreateSurfaceUserMemory");
    ASSERT_EQ(cpu->m_gpr[3], 1u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(header + 0x1C) & (1u << 29), 0u);
    cpu->m_gpr[3] = header;
    cpu->m_gpr[4] = 1;
    cpu->m_gpr[5] = 0;
    call("GX2RLockSurfaceEx");
    EXPECT_EQ(cpu->m_gpr[3], image + 0x10000);
    cpu->m_gpr[3] = header;
    cpu->m_gpr[4] = 0;
    call("GX2RDestroySurfaceEx");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(header + 0x24), image);
}

TEST_F(Gx2CaptureTest, ResourceAllocatorCallbacksReceiveFlagsSizeAndAlignment)
{
    constexpr unsigned app = Core::Memory::ApplicationCode, header = 0x28019000, storage = 0x28020000, output = 0x28018000;
    const auto write = [&](unsigned address, std::initializer_list<unsigned> words) {
        for (auto word: words) {
            cpu->m_memory.write<unsigned>(address, word);
            address += 4;
        }
    };
    // Return the resource allocation result through the original caller.
    write(app, {0x7FC802A6, 0x4800007D, 0x90690000, 0x7FC803A6, 0x4E800020});
    const auto sentinel = Core::Hle::exportFunction(*cpu, "GX2RCreateSurface");
    write(app + 0x80, {0x3D800000u | (sentinel >> 16), 0x618C0000u | (sentinel & 0xFFFF), 0x7D8903A6, 0x4E800420});
    write(app + 0x100, {0x90690004, 0x90890008, 0x90A9000C, 0x3C600000u | (storage >> 16), 0x60630000u | (storage & 0xFFFF), 0x4E800020});
    cpu->m_gpr[3] = app + 0x100;
    cpu->m_gpr[4] = 0;
    call("GX2RSetAllocator");
    surface(header, 0, 0, 32, 16, 0, 1);
    cpu->m_memory.write<unsigned>(header + 0x10, 1);
    cpu->m_gpr[1] = 0xC0FFFFF0;
    cpu->m_gpr[3] = header;
    cpu->m_gpr[4] = 0x7803;
    cpu->m_gpr[9] = output;
    cpu->m_lr = Core::RETURN_SENTINEL - app;
    cpu->m_binary.header.e_entry = app;
    cpu->run();
    EXPECT_FALSE(cpu->failed());
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output), 1u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output + 4), 0x7803u);
    EXPECT_GE(cpu->m_memory.read<unsigned>(output + 8), 32u * 16 * 4);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output + 12), cpu->m_memory.read<unsigned>(header + 0x38));
    EXPECT_EQ(cpu->m_memory.read<unsigned>(header + 0x24), storage);
    cpu->m_gpr[3] = cpu->m_gpr[4] = 0;
    call("GX2RSetAllocator");
}

TEST_F(Gx2CaptureTest, ResourceBuffersCallReplacementGuestAllocatorsAndResumeTheirCaller)
{
    constexpr unsigned app = Core::Memory::ApplicationCode, buffer = 0x28001000, storage = 0x28002000;
    constexpr unsigned slots = 0x28005000, output = 0x28006000, stack = 0xC0FFFFF0;
    const auto savedSymbols = cpu->m_binary.symbols;
    for (const auto &[name, slot, function]:
         {std::tuple{"MEMAllocFromDefaultHeapEx", slots, app + 0x100}, std::tuple{"MEMFreeToDefaultHeap", slots + 4, app + 0x120}}) {
        Core::Symbol symbol{};
        symbol.name = name;
        symbol.meta.type = STT_OBJECT;
        symbol.meta.virtAddress = slot;
        cpu->m_binary.symbols.push_back(symbol);
        cpu->m_memory.write<unsigned>(slot, function);
    }
    const auto write = [&](unsigned address, std::initializer_list<unsigned> words) {
        for (const auto word: words) {
            cpu->m_memory.write<unsigned>(address, word);
            address += 4;
        }
    };
    // Preserve the original LR/buffer in nonvolatile registers, create, then destroy.
    write(app, {0x7FC802A6, 0x7C7F1B78, 0x48000079, 0x90690000, 0x7FE3FB78, 0x38800000, 0x48000089, 0x7FC803A6, 0x4E800020});
    for (const auto &[name, address]: {std::pair{"GX2RCreateBuffer", app + 0x80}, std::pair{"GX2RDestroyBufferEx", app + 0xA0}}) {
        const auto sentinel = Core::Hle::exportFunction(*cpu, name);
        write(address, {0x3D800000u | (sentinel >> 16), 0x618C0000u | (sentinel & 0xFFFF), 0x7D8903A6, 0x4E800420});
    }
    // Allocator captures its size/alignment and returns caller-owned test storage.
    write(app + 0x100, {0x90690004, 0x90890008, 0x3C600000u | (storage >> 16), 0x60630000u | (storage & 0xFFFF), 0x4E800020});
    write(app + 0x120, {0x9069000C, 0x4E800020}); // free captures the exact allocated pointer
    cpu->m_memory.write<unsigned>(buffer, 0x3110);
    cpu->m_memory.write<unsigned>(buffer + 4, 13);
    cpu->m_memory.write<unsigned>(buffer + 8, 5);
    cpu->m_memory.write<unsigned>(buffer + 12, 0);
    cpu->m_gpr[1] = stack;
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[9] = output;
    cpu->m_lr = Core::RETURN_SENTINEL - app;
    cpu->m_binary.header.e_entry = app;
    cpu->run();
    EXPECT_FALSE(cpu->failed());
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output), 1u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output + 4), 128u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output + 8), 256u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output + 12), storage);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(buffer + 12), 0u);
    EXPECT_EQ(cpu->m_gpr[1], stack);
    EXPECT_EQ(cpu->m_lr, Core::RETURN_SENTINEL - app);
    cpu->m_binary.symbols = savedSymbols;
}

TEST_F(Gx2CaptureTest, GeometryRingSizingDoesNotRequireStorageForNonGeometryShaders)
{
    for (const auto *name: {"GX2CalcGeometryShaderInputRingBufferSize", "GX2CalcGeometryShaderOutputRingBufferSize"}) {
        cpu->m_gpr[3] = 0;
        call(name);
        EXPECT_EQ(cpu->m_gpr[3], 0u);
        cpu->m_gpr[3] = 12;
        call(name);
        EXPECT_EQ(cpu->m_gpr[3], 12u * 0x4000);
    }
}

TEST_F(Gx2CaptureTest, BlendAndDepthRegistersCaptureStackArguments)
{
    constexpr unsigned reg = 0x28001000, stack = 0x28002000;
    cpu->m_gpr[1] = stack;
    const auto arguments = [&](const auto &args) {
        for (unsigned i = 0; i < args.size(); ++i)
            if (i < 8)
                cpu->m_gpr[3 + i] = args[i];
            else
                cpu->m_memory.write<unsigned>(stack + 8 + (i - 8) * 4, args[i]);
    };
    arguments(std::array<unsigned, 9>{reg, 2, 4, 5, 1, 1, 6, 7, 2});
    call("GX2InitBlendControlReg");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(reg + 4), 4u | (1u << 5) | (5u << 8) | (6u << 16) | (2u << 21) | (7u << 24) | (1u << 29));
    cpu->m_gpr[3] = reg;
    call("GX2SetBlendControlReg");
    EXPECT_EQ(Core::Gfx::gx2Stream().commands().back().gpr, (std::array<std::uint32_t, 8>{2, 4, 5, 1, 1, 6, 7, 2}));
    arguments(std::array<unsigned, 14>{reg, 1, 1, 3, 1, 1, 2, 3, 4, 5, 6, 7, 1, 2});
    call("GX2InitDepthStencilControlReg");
    const auto depth = 1u | 2u | 4u | (3u << 4) | (1u << 7) | (2u << 8) | (5u << 11) | (3u << 14) | (4u << 17) | (6u << 20) | (2u << 23) |
                       (7u << 26) | (1u << 29);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(reg), depth);
    cpu->m_gpr[3] = reg;
    call("GX2SetDepthStencilControlReg");
    EXPECT_EQ(Core::Gfx::gx2Stream().commands().back().payload, (std::vector<std::uint32_t>{depth}));
    arguments(std::array<unsigned, 5>{reg, 0xCC, 5, 1, 1});
    call("GX2InitColorControlReg");
    cpu->m_gpr[3] = reg;
    call("GX2SetColorControlReg");
    const auto &color = Core::Gfx::gx2Stream().commands().back();
    EXPECT_EQ(color.gpr[0], 0xCCu);
    EXPECT_EQ(color.gpr[1], 5u);
    EXPECT_EQ(color.gpr[2], 1u);
    EXPECT_EQ(color.gpr[3], 1u);
}

TEST_F(Gx2CaptureTest, SamplerInitializationAndCapturePreserveIndependentFields)
{
    constexpr std::uint32_t address = 0x28001000;
    cpu->m_gpr[3] = address;
    cpu->m_gpr[4] = 2;
    cpu->m_gpr[5] = 1;
    call("GX2InitSampler");
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(address), 2u | (2u << 3) | (2u << 6) | (1u << 9) | (1u << 12));
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(address + 4), 1023u << 10);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(address + 8), 1u << 31);
    cpu->m_gpr[4] = 3;
    call("GX2InitSamplerBorderType");
    cpu->m_gpr[4] = 6;
    cpu->m_gpr[5] = 1;
    cpu->m_gpr[6] = 2;
    call("GX2InitSamplerClamping");
    const auto expected = 6u | (1u << 3) | (2u << 6) | (1u << 9) | (1u << 12) | (3u << 22);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(address), expected);
    cpu->m_fpr[1] = 1.5;
    cpu->m_fpr[2] = 16;
    cpu->m_fpr[3] = -0.5;
    call("GX2InitSamplerLOD");
    const auto lod = 96u | (1023u << 10) | (0xFE0u << 20);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(address + 4), lod);
    cpu->m_gpr[4] = 5;
    call("GX2SetPixelSampler");
    cpu->m_gpr[3] = address;
    call("GX2SetVertexSampler");
    cpu->m_memory.write<std::uint32_t>(address, 0);
    const auto &commands = Core::Gfx::gx2Stream().commands();
    ASSERT_EQ(commands.size(), 2u);
    for (const auto &cmd: commands) {
        EXPECT_EQ(cmd.gpr[1], 5u);
        EXPECT_EQ(cmd.payload, (std::vector<std::uint32_t>{expected, lod, 1u << 31}));
    }
    EXPECT_EQ(commands[0].type, Core::Gfx::Gx2Cmd::SetPixelSampler);
    EXPECT_EQ(commands[1].type, Core::Gfx::Gx2Cmd::SetVertexSampler);
}

TEST_F(Gx2CaptureTest, RecordsRenderSequenceInOrder)
{
    using C = Core::Gfx::Gx2Cmd;

    // GX2ClearColor(colorBuffer, r, g, b, a) — buffer in r3, color in f1..f4.
    cpu->m_gpr[3] = 0x28001000;
    cpu->m_fpr[1] = 0.25;
    cpu->m_fpr[2] = 0.5;
    cpu->m_fpr[3] = 0.75;
    cpu->m_fpr[4] = 1.0;
    call("GX2ClearColor");

    call("GX2SetContextState");
    call("GX2SetPixelShader");

    // GX2DrawEx(mode, count, offset, numInstances)
    cpu->m_gpr[3] = 4; // triangles
    cpu->m_gpr[4] = 36; // count
    cpu->m_gpr[5] = 0;
    cpu->m_gpr[6] = 1;
    call("GX2DrawEx");

    call("GX2CopyColorBufferToScanBuffer");
    // (SwapScanBuffers presents + clears the stream — covered separately below.)

    const auto &s = Core::Gfx::gx2Stream();
    ASSERT_EQ(s.size(), 5u);
    EXPECT_EQ(s.drawCount(), 1u);

    const auto &cmds = s.commands();
    EXPECT_EQ(cmds[0].type, C::ClearColor);
    EXPECT_EQ(cmds[0].gpr[0], 0x28001000u); // color buffer pointer
    EXPECT_DOUBLE_EQ(cmds[0].fpr[0], 0.25); // r
    EXPECT_DOUBLE_EQ(cmds[0].fpr[3], 1.0); // a
    EXPECT_EQ(cmds[1].type, C::SetContextState);
    EXPECT_EQ(cmds[2].type, C::SetPixelShader);

    EXPECT_EQ(cmds[3].type, C::DrawEx);
    EXPECT_EQ(cmds[3].gpr[0], 4u); // mode
    EXPECT_EQ(cmds[3].gpr[1], 36u); // count

    EXPECT_EQ(cmds[4].type, C::CopyColorBufferToScanBuffer);
}

TEST_F(Gx2CaptureTest, SwapPresentsAndStartsNewFrame)
{
    call("GX2ClearColor");
    call("GX2DrawEx");
    EXPECT_EQ(Core::Gfx::gx2Stream().size(), 2u);

    // SwapScanBuffers replays + presents the frame, then clears the stream for the next frame.
    // (No renderer is attached in the unit test, so present is a guarded no-op.)
    call("GX2SwapScanBuffers");
    EXPECT_TRUE(Core::Gfx::gx2Stream().empty());
}

TEST_F(Gx2CaptureTest, NoopsAreNotCaptured)
{
    // A non-render GX2 call (state-register init) must not land in the stream.
    call("GX2SetDefaultState");
    cpu->m_gpr[3] = 0x28001000;
    call("GX2InitSampler");
    EXPECT_TRUE(Core::Gfx::gx2Stream().empty());
}

TEST_F(Gx2CaptureTest, SubmittedBuffersKeepTheirBytesWhenTheCpuBuildsTheNextFrame)
{
    constexpr std::uint32_t address = 0x28010000;
    cpu->m_memory.write<std::uint32_t>(address, 0x12345678u);
    Core::Gfx::Gx2Command bind{Core::Gfx::Gx2Cmd::SetAttribBuffer};
    bind.gpr = {0, 16, 4, address};
    Core::Gfx::Gx2CommandStream stream;
    stream.push(bind);
    Core::Gfx::Gx2BufferSnapshots cache;
    cache.capture(stream, cpu->m_memory);
    ASSERT_EQ(stream.bufferSnapshots().size(), 1u);
    const auto submitted = stream.bufferSnapshots();
    const auto hash = stream.contentHash();
    const auto *old = reinterpret_cast<const std::uint8_t *>(submitted[0].data.data());
    EXPECT_EQ(old[0], 0x12);
    cache.capture(stream, cpu->m_memory);
    EXPECT_EQ(submitted[0].data.data(), std::as_const(stream).bufferSnapshots()[0].data.data());
    EXPECT_EQ(stream.contentHash(), hash);
    cpu->m_memory.write<std::uint32_t>(address, 0x98765432u);
    cache.capture(stream, cpu->m_memory);
    EXPECT_NE(stream.contentHash(), hash);
    const auto *next = reinterpret_cast<const std::uint8_t *>(stream.bufferSnapshots()[0].data.data());
    EXPECT_EQ(next[0], 0x98);
    EXPECT_EQ(old[0], 0x12);
}

TEST_F(Gx2CaptureTest, SubmittedBufferVersionsDetectChangesInEveryByteAndPartialTail)
{
    constexpr std::uint32_t address = 0x28010000;
    for (unsigned byte = 0; byte < 89; ++byte)
        cpu->m_memory.write<std::uint8_t>(address + byte, 0);
    Core::Gfx::Gx2Command bind{Core::Gfx::Gx2Cmd::SetAttribBuffer};
    bind.gpr = {0, 73, 4, address};
    Core::Gfx::Gx2CommandStream stream;
    stream.push(bind);
    Core::Gfx::Gx2BufferSnapshots cache;
    cache.capture(stream, cpu->m_memory);
    ASSERT_EQ(stream.bufferSnapshots().size(), 1u);
    // Capture includes 16 bytes of allowed fetch overrun and rounds storage to words.
    ASSERT_EQ(stream.bufferSnapshots()[0].bytes, 89u);
    auto previous = stream.contentHash();
    for (unsigned byte = 0; byte < 89; ++byte) {
        SCOPED_TRACE(byte);
        cpu->m_memory.write<std::uint8_t>(address + byte, 0x80);
        cache.capture(stream, cpu->m_memory);
        EXPECT_NE(stream.contentHash(), previous);
        previous = stream.contentHash();
        cache.capture(stream, cpu->m_memory);
        EXPECT_EQ(stream.contentHash(), previous); // unchanged bytes keep their version
        cpu->m_memory.write<std::uint8_t>(address + byte, 0);
        cache.capture(stream, cpu->m_memory);
        EXPECT_NE(stream.contentHash(), previous);
        previous = stream.contentHash();
    }
}

TEST_F(Gx2CaptureTest, SubmittedMultiPageBuffersFollowEveryWrittenPage)
{
    // A capture copies only the pages written since the version it refreshes, which is several
    // captures old once replay has released it: every capture must match memory, and versions
    // replay still holds keep their bytes.
    constexpr std::uint32_t address = 0x28010800, bytes = 4 * 4096; // partial first and last pages
    const auto fill = [&](std::uint32_t from, std::uint32_t to, std::uint32_t seed) {
        for (auto at = from; at < to; at += 4)
            cpu->m_memory.write<std::uint32_t>(address + at, seed + at);
    };
    fill(0, bytes + 16, 0);
    Core::Gfx::Gx2Command bind{Core::Gfx::Gx2Cmd::SetAttribBuffer};
    bind.gpr = {0, bytes, 4, address};
    Core::Gfx::Gx2CommandStream stream;
    stream.push(bind);
    Core::Gfx::Gx2BufferSnapshots cache;
    struct Held {
            Core::Gfx::Gx2BufferSnapshot snapshot;
            std::vector<std::uint8_t> expected;
    };
    std::vector<Held> held;
    const auto capture = [&] {
        cache.capture(stream, cpu->m_memory);
        ASSERT_EQ(stream.bufferSnapshots().size(), 1u);
        const auto &snapshot = std::as_const(stream).bufferSnapshots()[0];
        ASSERT_EQ(snapshot.bytes, bytes + 16);
        const auto *memory = cpu->m_memory.hostPtr(address, snapshot.bytes);
        held.push_back({snapshot, {memory, memory + snapshot.bytes}});
        for (const auto &[version, expected]: held)
            EXPECT_EQ(std::memcmp(std::as_const(version.data).data(), expected.data(), expected.size()), 0);
    };
    ASSERT_NO_FATAL_FAILURE(capture());
    fill(2 * 4096, 3 * 4096, 1000);
    ASSERT_NO_FATAL_FAILURE(capture());
    fill(0, 16, 2000);
    fill(bytes - 8, bytes + 16, 3000);
    ASSERT_NO_FATAL_FAILURE(capture());
    held.erase(held.begin(), held.begin() + 2); // replay releases the two oldest versions
    fill(3 * 4096 + 100, 3 * 4096 + 200, 4000);
    ASSERT_NO_FATAL_FAILURE(capture());
    held.clear();
    fill(4096, 4096 + 4, 5000);
    ASSERT_NO_FATAL_FAILURE(capture());
    const auto version = held.back().snapshot.hash;
    ASSERT_NO_FATAL_FAILURE(capture());
    EXPECT_EQ(held.back().snapshot.hash, version); // unchanged memory keeps its version
}

TEST_F(Gx2CaptureTest, SubmittedBuffersLeaveThePreviousFramesStreamOutputToReplay)
{
    // The capture runs while replay may still write the previous frame's stream output.
    constexpr std::uint32_t first = 0x28010000, second = 0x28020000, bytes = 64;
    const auto output = [](std::uint32_t address) {
        Core::Gfx::Gx2Command command{Core::Gfx::Gx2Cmd::SetStreamOutBuffer};
        command.gpr[0] = 0;
        const std::array<std::uint32_t, 8> buffer{bytes, address, 0, 0, 0, 0, 0, 0};
        command.payload.assign(buffer.begin(), buffer.end());
        return command;
    };
    Core::Gfx::Gx2BufferSnapshots cache;
    Core::Gfx::Gx2CommandStream drawn, read, later;
    drawn.push(output(first));
    drawn.push(output(second)); // the state left behind no longer names the first buffer
    cache.capture(drawn, cpu->m_memory);
    Core::Gfx::Gx2Command bind{Core::Gfx::Gx2Cmd::SetAttribBuffer};
    bind.gpr = {0, bytes, 16, first};
    read.push(bind);
    cache.capture(read, cpu->m_memory);
    EXPECT_TRUE(read.bufferSnapshots().empty());
    later.push(bind);
    cache.capture(later, cpu->m_memory);
    EXPECT_EQ(later.bufferSnapshots().size(), 1u); // replay is done with it: the CPU's bytes count again
}

TEST_F(Gx2CaptureTest, SubmittedBuffersDetectStoresWithoutWriteTracking)
{
    constexpr std::uint32_t address = 0x28010000;
    cpu->m_memory.setUntrackedStores(true);
    Core::Gfx::Gx2Command bind{Core::Gfx::Gx2Cmd::SetAttribBuffer};
    bind.gpr = {0, 16, 4, address};
    Core::Gfx::Gx2CommandStream stream;
    stream.push(bind);
    Core::Gfx::Gx2BufferSnapshots cache;
    cache.capture(stream, cpu->m_memory);
    auto *bytes = cpu->m_memory.hostPtr(address, 16);
    bytes[0] = 91;
    cache.capture(stream, cpu->m_memory);
    const auto *snapshot = reinterpret_cast<const std::uint8_t *>(stream.bufferSnapshots()[0].data.data());
    EXPECT_EQ(snapshot[0], 91);
}

TEST_F(Gx2CaptureTest, SubmittedBuffersRefreshInheritedAndRestoredContextBindings)
{
    constexpr std::uint32_t first = 0x28010000, second = 0x28020000;
    Core::Gfx::Gx2CommandStream stream;
    Core::Gfx::Gx2Command context{Core::Gfx::Gx2Cmd::SetContextState};
    context.gpr[0] = 0x1000;
    stream.push(context);
    Core::Gfx::Gx2Command bind{Core::Gfx::Gx2Cmd::SetAttribBuffer};
    bind.gpr = {0, 16, 4, first};
    stream.push(bind);
    context.gpr[0] = 0x2000;
    stream.push(context);
    bind.gpr[3] = second;
    stream.push(bind);
    Core::Gfx::Gx2BufferSnapshots cache;
    cache.capture(stream, cpu->m_memory);
    stream.clear();
    context.gpr[0] = 0x1000;
    stream.push(context);
    cpu->m_memory.write<std::uint32_t>(first, 0x55000000u);
    cache.capture(stream, cpu->m_memory);
    const auto &snapshots = std::as_const(stream).bufferSnapshots();
    const auto restored = std::find_if(snapshots.begin(), snapshots.end(), [&](const auto &snapshot) { return snapshot.address == first; });
    ASSERT_NE(restored, snapshots.end());
    EXPECT_EQ(reinterpret_cast<const std::uint8_t *>(restored->data.data())[0], 0x55);
    stream.clear(); // the next frame need not bind the same buffer again
    cpu->m_memory.write<std::uint32_t>(first, 0x66000000u);
    cache.capture(stream, cpu->m_memory);
    ASSERT_EQ(stream.bufferSnapshots().size(), 1u);
    EXPECT_EQ(reinterpret_cast<const std::uint8_t *>(std::as_const(stream).bufferSnapshots()[0].data.data())[0], 0x66);
}

TEST_F(Gx2CaptureTest, SubmittedBuffersLeaveStreamOutputForReplayToProduce)
{
    constexpr std::uint32_t address = 0x28010000;
    Core::Gfx::Gx2CommandStream stream;
    Core::Gfx::Gx2Command bind{Core::Gfx::Gx2Cmd::SetAttribBuffer};
    bind.gpr = {0, 16, 4, address};
    stream.push(bind);
    Core::Gfx::Gx2Command output{Core::Gfx::Gx2Cmd::SetStreamOutBuffer};
    output.payload = {64, address, 0, 0, 0, 0, 0, 0};
    stream.push(output);
    Core::Gfx::Gx2BufferSnapshots cache;
    cache.capture(stream, cpu->m_memory);
    EXPECT_TRUE(stream.bufferSnapshots().empty());
}

class Gx2TimingTest : public Gx2CaptureTest {
    protected:
        static constexpr std::uint64_t PERIOD = 62156250ull / 60;
        void SetUp() override
        {
            Gx2CaptureTest::SetUp();
            cpu->m_scheduler = Core::Scheduler{};
            cpu->m_hle_redirected = false;
            cpu->m_interruptsDisabled = false;
            cpu->m_scheduler.bootstrap(*cpu);
        }

        Core::ThreadContext *worker()
        {
            auto *thread = cpu->m_scheduler.create(*cpu, 0x2000, 0x02000200, 77, 0, 0xC0000000, 17);
            cpu->m_scheduler.resume(thread->osThreadPtr);
            return thread;
        }
};

TEST_F(Gx2TimingTest, VsyncSleepsUntilBoundaryAndResumesAfterCall)
{
    auto &sch = cpu->m_scheduler;
    const auto *main = sch.current();
    const auto *other = worker();
    sch.advanceTicks(37000);
    cpu->m_pc = 0x1230;
    cpu->m_lr = 0x1234;
    call("GX2WaitForVsync");
    EXPECT_EQ(sch.currentHandle(), other->osThreadPtr);
    EXPECT_EQ(cpu->m_gpr[3], 77u);
    EXPECT_EQ(main->state, Core::ThreadContext::State::Sleeping);
    EXPECT_EQ(main->wakeTick, PERIOD);
    EXPECT_EQ(main->pc, 0x1234u);
    sch.advanceTicks(PERIOD - 37001);
    EXPECT_FALSE(sch.rescheduleAfterHle(*cpu));
    sch.advanceTicks(1);
    ASSERT_TRUE(sch.rescheduleAfterHle(*cpu));
    EXPECT_EQ(sch.currentHandle(), main->osThreadPtr);
    EXPECT_EQ(cpu->m_pc, 0x1234u);
}

TEST_F(Gx2TimingTest, SwapIntervalUsesMatchingGuestAndHostFrameDurations)
{
    auto &sch = cpu->m_scheduler;
    call("GX2GetSwapInterval");
    EXPECT_EQ(cpu->m_gpr[3], 1u);
    cpu->m_gpr[3] = 2;
    call("GX2SetSwapInterval");
    call("GX2GetSwapInterval");
    ASSERT_EQ(cpu->m_gpr[3], 2u);
    sch.waitForSwap(*cpu);
    const auto first = sch.now();
    sch.advanceTicks(5000); // CPU work consumes part of the display interval
    sch.waitForSwap(*cpu);
    EXPECT_EQ(sch.now() - first, Core::Timing::timeBaseHz / 30);
    EXPECT_DOUBLE_EQ(Core::Timing::swapDuration(sch.swapInterval()).count(), 1.0 / 30);
    cpu->m_gpr[3] = 1;
    call("GX2SetSwapInterval");
    sch.waitForSwap(*cpu);
    EXPECT_EQ(sch.now(), first + Core::Timing::timeBaseHz / 30 + PERIOD);
    EXPECT_DOUBLE_EQ(Core::Timing::swapDuration(sch.swapInterval()).count(), 1.0 / 60);
}

TEST_F(Gx2TimingTest, APlayersLimitSlowsTheClockWithoutTheGuestSeeingIt)
{
    auto &sch = cpu->m_scheduler;
    sch.waitForSwap(*cpu);
    const auto step = [&] {
        const auto before = sch.now();
        sch.waitForSwap(*cpu);
        return sch.now() - before;
    };
    sch.setMinimumSwapInterval(2);
    EXPECT_EQ(step(), Core::Timing::swapTicks(2));
    call("GX2GetSwapInterval");
    EXPECT_EQ(cpu->m_gpr[3], 1u);
    cpu->m_gpr[3] = 3; // slower than the limit already
    call("GX2SetSwapInterval");
    EXPECT_EQ(step(), Core::Timing::swapTicks(3));
    sch.setMinimumSwapInterval(1);
    cpu->m_gpr[3] = 1;
    call("GX2SetSwapInterval");
    EXPECT_EQ(step(), PERIOD);
    cpu->m_gpr[3] = 0; // the guest does not wait: the limit still does
    call("GX2SetSwapInterval");
    EXPECT_EQ(step(), PERIOD);
    sch.setMinimumSwapInterval(0);
    EXPECT_EQ(step(), 0u);
}

TEST_F(Gx2TimingTest, DisabledSwapWaitDoesNotAdvanceClockAndReenablingReanchorsIt)
{
    auto &sch = cpu->m_scheduler;
    sch.waitForSwap(*cpu);
    cpu->m_gpr[3] = 0;
    call("GX2SetSwapInterval");
    const auto before = sch.now();
    sch.waitForSwap(*cpu);
    EXPECT_EQ(sch.now(), before);
    EXPECT_DOUBLE_EQ(Core::Timing::swapDuration(sch.swapInterval()).count(), 0.0);
    sch.advanceTicks(10 * PERIOD);
    cpu->m_gpr[3] = 1;
    call("GX2SetSwapInterval");
    sch.waitForSwap(*cpu); // first present anchors at the current guest tick
    sch.waitForSwap(*cpu);
    EXPECT_EQ(sch.now(), before + 11 * PERIOD);
}

TEST_F(Gx2TimingTest, SwapIntervalDoesNotChangeVsyncFrequency)
{
    cpu->m_gpr[3] = 2;
    call("GX2SetSwapInterval");
    call("GX2WaitForVsync");
    EXPECT_EQ(cpu->m_scheduler.now(), PERIOD);
    call("GX2GetSwapInterval");
    EXPECT_EQ(cpu->m_gpr[3], 2u);
}

TEST_F(Gx2TimingTest, InvalidSwapIntervalsPreserveTheLastValidValue)
{
    for (const auto interval: {2u, 20u, 0xFFFFFFFFu}) {
        cpu->m_gpr[3] = interval;
        call("GX2SetSwapInterval");
        call("GX2GetSwapInterval");
        EXPECT_EQ(cpu->m_gpr[3], 2u);
    }
    cpu->m_scheduler = Core::Scheduler{};
    call("GX2GetSwapInterval");
    EXPECT_EQ(cpu->m_gpr[3], 1u);
}

TEST_F(Gx2TimingTest, VsyncWaitersShareTheSameDisplayTick)
{
    auto &sch = cpu->m_scheduler;
    const auto *main = sch.current();
    const auto *other = worker();
    call("GX2WaitForVsync");
    sch.advanceTicks(50000);
    call("GX2WaitForVsync");
    // Both threads slept; the idle scheduler advances to their common deadline.
    EXPECT_EQ(sch.now(), PERIOD);
    EXPECT_EQ(main->wakeTick, other->wakeTick);
    EXPECT_EQ(main->wakeTick, PERIOD);
    EXPECT_EQ(main->state, Core::ThreadContext::State::Running);
    EXPECT_EQ(other->state, Core::ThreadContext::State::Ready);
}

TEST_F(Gx2TimingTest, SoleVsyncWaiterAdvancesToNextBoundary)
{
    auto &sch = cpu->m_scheduler;
    sch.advanceTicks(PERIOD);
    const auto handle = sch.currentHandle();
    call("GX2WaitForVsync");
    EXPECT_EQ(sch.now(), 2 * PERIOD);
    EXPECT_EQ(sch.currentHandle(), handle);
    EXPECT_FALSE(cpu->m_hle_redirected);
}

TEST_F(Gx2TimingTest, CompletedFlipReturnsWithoutScheduling)
{
    auto &sch = cpu->m_scheduler;
    const auto handle = sch.currentHandle();
    const auto *other = worker();
    sch.advanceTicks(12345);
    call("GX2WaitForFlip");
    EXPECT_EQ(sch.currentHandle(), handle);
    EXPECT_EQ(other->state, Core::ThreadContext::State::Ready);
    EXPECT_EQ(sch.now(), 12345u);
    EXPECT_FALSE(cpu->m_hle_redirected);
}

TEST_F(Gx2TimingTest, SwapStatusReportsFlipAndIndependentVsyncTimes)
{
    auto &sch = cpu->m_scheduler;
    sch.advanceTicks(PERIOD + 12345);
    call("GX2SwapScanBuffers");
    sch.advanceTicks(PERIOD);
    constexpr std::uint32_t out = 0x28001000;
    cpu->m_gpr[3] = out;
    cpu->m_gpr[4] = out + 4;
    cpu->m_gpr[5] = out + 8;
    cpu->m_gpr[6] = out + 16;
    call("GX2GetSwapStatus");
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(out), cpu->m_memory.read<std::uint32_t>(out + 4));
    EXPECT_EQ(cpu->m_memory.read<std::uint64_t>(out + 8), PERIOD + 12345);
    EXPECT_EQ(cpu->m_memory.read<std::uint64_t>(out + 16), 2 * PERIOD);
}

TEST_F(Gx2CaptureTest, TextureCopyHonorsPitchesAndPreservesPadding)
{
    constexpr std::uint32_t SRC = 0x28001000, DST = 0x28002000;
    surface(SRC, 0x28010000, 64, 3, 2, 4, 16);
    surface(DST, 0x28020000, 64, 3, 2, 8, 1);
    for (unsigned i = 0; i < 16; i++)
        cpu->m_memory.write<std::uint32_t>(0x28020000 + i * 4, 0xDEADBEEF);
    for (unsigned y = 0; y < 2; y++)
        for (unsigned x = 0; x < 3; x++)
            cpu->m_memory.write<std::uint32_t>(0x28010000 + (y * 4 + x) * 4, 0x12340000 + y * 3 + x);
    copySurface(SRC, DST);
    for (unsigned y = 0; y < 2; y++) {
        for (unsigned x = 0; x < 3; x++)
            EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x28020000 + (y * 8 + x) * 4), 0x12340000 + y * 3 + x);
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x28020000 + (y * 8 + 3) * 4), 0xDEADBEEF);
    }
}

TEST_F(Gx2CaptureTest, SpecialLinearUploadSizeHasNoRowOrAllocationPadding)
{
    surface(0x28001000, 0, 0, 90, 106, 0, 16);
    cpu->m_gpr[3] = 0x28001000;
    call("GX2CalcSurfaceSizeAndAlignment");
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x2800103C), 90u);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x28001020), 90u * 106u * 4u);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x28001038), 1u);
}

TEST_F(Gx2CaptureTest, BaseSurfaceAllocationResolvesDefaultAndPadsTiles)
{
    constexpr unsigned S = 0x28001000;
    struct Case {
            unsigned width, height, depth, format, tile, expectedTile, pitch, size, align;
    };
    const Case cases[] = {
            {4, 4, 1, 0x1A, 0, 2, 8, 256, 256},
            {33, 17, 1, 0x1A, 0, 4, 64, 8192, 2048},
            {8, 32, 1, 0x1A, 0, 4, 32, 4096, 2048},
            {32, 8, 1, 0x1A, 0, 4, 32, 2048, 2048},
            {1024, 1024, 3, 0x34, 0, 4, 256, 0x180000, 4096},
            {26, 26, 1, 0x34, 2, 2, 8, 512, 256},
            {3, 2, 1, 1, 1, 1, 256, 512, 256},
            {3, 2, 1, 0x1A, 16, 16, 3, 24, 1},
    };
    for (const auto &c: cases) {
        SCOPED_TRACE(c.tile);
        surface(S, 0, 0, c.width, c.height, 0, c.tile);
        cpu->m_memory.write<std::uint32_t>(S, c.depth == 1 ? 1 : 5);
        cpu->m_memory.write<std::uint32_t>(S + 0xC, c.depth);
        cpu->m_memory.write<std::uint32_t>(S + 0x14, c.format);
        cpu->m_gpr[3] = S;
        call("GX2CalcSurfaceSizeAndAlignment");
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(S + 0x30), c.expectedTile);
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(S + 0x3C), c.pitch);
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(S + 0x20), c.size);
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(S + 0x38), c.align);
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(S + 0x10), 1u);
        cpu->m_memory.write<std::uint32_t>(S + 0x10, 4);
        cpu->m_gpr[3] = S;
        call("GX2CalcSurfaceSizeAndAlignment");
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(S + 0x30), c.expectedTile);
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(S + 0x20), c.size);
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(S + 0x3C), c.pitch);
    }
}

TEST_F(Gx2CaptureTest, DepthAllocationsContainEveryTexelInTheFinalTileRow)
{
    constexpr unsigned header = 0x28001000;
    for (const unsigned format: {0x80Eu, 5u, 0x11u})
        for (const unsigned tile: {1u, 2u, 4u, 16u})
            for (const auto dimensions: {std::array{33u, 17u}, std::array{640u, 360u}, std::array{1440u, 810u}}) {
                SCOPED_TRACE(format);
                SCOPED_TRACE(tile);
                SCOPED_TRACE(dimensions[0]);
                surface(header, 0, 0, dimensions[0], dimensions[1], 0, tile);
                cpu->m_memory.write<unsigned>(header + 0x14, format);
                cpu->m_memory.write<unsigned>(header + 0x1C, 5); // texture and depth attachment
                cpu->m_gpr[3] = header;
                call("GX2CalcSurfaceSizeAndAlignment");
                const auto pitch = cpu->m_memory.read<unsigned>(header + 0x3C);
                const auto bytes = cpu->m_memory.read<unsigned>(header + 0x20);
                const auto actualTile = cpu->m_memory.read<unsigned>(header + 0x30);
                const auto elementBytes = format == 5 ? 2u : 4u;
                ASSERT_GE(pitch, dimensions[0]);
                // Allocation must contain every address the replay sampler can reach,
                // including non-contiguous addresses in the partially used final tile.
                unsigned maximum = 0;
                for (unsigned y = 0; y < dimensions[1]; ++y)
                    for (unsigned x = 0; x < dimensions[0]; ++x)
                        maximum = std::max(maximum, Core::Gfx::tiledElementOffset(x, y, pitch, elementBytes * 8, actualTile, 0));
                EXPECT_LE(std::uint64_t(maximum) + elementBytes, bytes);
                EXPECT_EQ(cpu->m_memory.read<unsigned>(header + 0x10), 1u);
            }
}

TEST_F(Gx2CaptureTest, CubeMipmapAllocationIncludesPaddedFacesAndClearsUnusedOffsets)
{
    constexpr unsigned S = 0x28001000;
    surface(S, 0, 0, 32, 32, 0, 4);
    cpu->m_memory.write<unsigned>(S, 3);
    cpu->m_memory.write<unsigned>(S + 0xC, 6);
    cpu->m_memory.write<unsigned>(S + 0x10, 2);
    cpu->m_memory.write<unsigned>(S + 0x14, 0x816);
    cpu->m_memory.write<unsigned>(S + 0x34, 0xA5000300);
    cpu->m_gpr[3] = S;
    call("GX2CalcSurfaceSizeAndAlignment");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(S + 0x20), 32u * 32u * 6u * 4u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(S + 0x28), 16u * 16u * 8u * 4u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(S + 0x40), 32u * 32u * 6u * 4u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(S + 0x34), 0xA5010300u);
    for (unsigned index = 1; index < 13; ++index)
        EXPECT_EQ(cpu->m_memory.read<unsigned>(S + 0x40 + index * 4), 0u);
    cpu->m_memory.write<unsigned>(S + 0x10, 1);
    cpu->m_gpr[3] = S;
    call("GX2CalcSurfaceSizeAndAlignment");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(S + 0x28), 0u);
    for (unsigned index = 0; index < 13; ++index)
        EXPECT_EQ(cpu->m_memory.read<unsigned>(S + 0x40 + index * 4), 0u);
}

TEST_F(Gx2CaptureTest, DefaultAllocatedTextureCopyRoundTrip)
{
    constexpr unsigned SRC = 0x28001000, TILED = 0x28002000, DST = 0x28003000;
    surface(SRC, 0x28010000, 37 * 19 * 4, 37, 19, 37, 16);
    surface(TILED, 0x28020000, 0, 37, 19, 0, 0);
    surface(DST, 0x28030000, 37 * 19 * 4, 37, 19, 37, 16);
    cpu->m_gpr[3] = TILED;
    call("GX2CalcSurfaceSizeAndAlignment");
    for (unsigned i = 0; i < 37 * 19; ++i)
        cpu->m_memory.write<std::uint32_t>(0x28010000 + i * 4, 0xABCD0000 + i);
    copySurface(SRC, TILED);
    copySurface(TILED, DST);
    for (unsigned i = 0; i < 37 * 19; ++i)
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x28030000 + i * 4), 0xABCD0000 + i);
}

TEST(PrimitiveAssemblyTest, RestartIndexSplitsStripsAndFansWithFreshWinding)
{
    using namespace Core::Gfx;
    constexpr std::uint32_t R = 0xFFFF;
    // Two strips: the second starts its winding over instead of continuing the first.
    const std::vector<std::uint32_t> strip{0, 1, 2, 3, R, 4, 5, 6, R, 7, 8};
    EXPECT_EQ(restartTriangleList(6, strip, R), (std::vector<std::uint32_t>{0, 1, 2, 2, 1, 3, 4, 5, 6}));
    // Fans restart around a new center; an empty run (two restarts in a row) adds nothing.
    const std::vector<std::uint32_t> fan{0, 1, 2, 3, R, R, 4, 5, 6};
    EXPECT_EQ(restartTriangleList(5, fan, R), (std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3, 4, 5, 6}));
    // Without a restart index the list matches plain assembly.
    const std::vector<std::uint32_t> plain{9, 8, 7, 6};
    EXPECT_EQ(restartTriangleList(6, plain, R), (std::vector<std::uint32_t>{9, 8, 7, 7, 8, 6}));
}

TEST(SurfaceLayoutTest, ThinTileAddressesFitAllocatedPlanes)
{
    using namespace Core::Gfx;
    for (unsigned bytes: {1, 2, 4, 8, 16})
        for (unsigned tile: {0, 1, 2, 4, 16}) {
            const auto layout = baseSurfaceLayout(37, 19, 3, bytes, tile, 37, 19);
            ASSERT_TRUE(layout);
            for (unsigned y = 0; y < 19; ++y)
                for (unsigned x = 0; x < 37; ++x)
                    EXPECT_LE(tiledElementOffset(x, y, layout->pitch, bytes * 8, layout->tileMode, 0x700) + bytes, layout->imageSize / 3);
        }
    EXPECT_FALSE(baseSurfaceLayout(UINT32_MAX, UINT32_MAX, UINT32_MAX, 16, 4, UINT32_MAX, UINT32_MAX));
    EXPECT_FALSE(baseSurfaceLayout(8, 8, 1, 4, 7, 8, 8));
}

TEST_F(Gx2CaptureTest, TextureCopyMacroTileRoundTrip)
{
    constexpr std::uint32_t SRC = 0x28001000, TILED = 0x28002000, DST = 0x28003000;
    surface(SRC, 0x28010000, 2048, 32, 16, 32, 16);
    surface(TILED, 0x28020000, 2048, 32, 16, 32, 4);
    surface(DST, 0x28030000, 2048, 32, 16, 32, 16);
    for (unsigned i = 0; i < 512; i++)
        cpu->m_memory.write<std::uint32_t>(0x28010000 + i * 4, 0xABCD0000 + i);
    copySurface(SRC, TILED);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x28020000 + 0x300), 0xABCD0008u); // x=8, y=0: bank 1, pipe 1
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x28020000 + 0x100), 0xABCD0100u); // x=0, y=8: bank 0, pipe 1
    copySurface(TILED, DST);
    for (unsigned i = 0; i < 512; i++)
        EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x28030000 + i * 4), 0xABCD0000 + i);
}

TEST_F(Gx2CaptureTest, TextureCopyMovesCompressedMipLevelsAndCubeFaces)
{
    // Upload path of block-compressed textures: a linear staging surface copied level by level
    // (and face by face) into a tiled texture, then read back the same way.
    constexpr std::uint32_t STAGING = 0x28001000, TEXTURE = 0x28002000, BACK = 0x28003000;
    const auto layout = [&](std::uint32_t header, std::uint32_t dim, std::uint32_t tile, std::uint32_t image, std::uint32_t mips) {
        surface(header, 0, 0, 64, 64, 0, tile);
        cpu->m_memory.write<std::uint32_t>(header, dim);
        cpu->m_memory.write<std::uint32_t>(header + 0xC, dim == 3 ? 6 : 1);
        cpu->m_memory.write<std::uint32_t>(header + 0x10, 3);
        cpu->m_memory.write<std::uint32_t>(header + 0x14, 0x33); // BC3: 16-byte blocks
        cpu->m_gpr[3] = header;
        call("GX2CalcSurfaceSizeAndAlignment");
        cpu->m_memory.write<std::uint32_t>(header + 0x24, image);
        cpu->m_memory.write<std::uint32_t>(header + 0x2C, mips);
    };
    const auto copy = [&](std::uint32_t source, std::uint32_t level, std::uint32_t slice, std::uint32_t dest, std::uint32_t destSlice) {
        cpu->m_gpr[3] = source;
        cpu->m_gpr[4] = cpu->m_gpr[7] = level;
        cpu->m_gpr[5] = slice;
        cpu->m_gpr[6] = dest;
        cpu->m_gpr[8] = destSlice;
        call("GX2CopySurface");
    };
    layout(STAGING, 1, 16, 0x28100000, 0x28110000);
    layout(TEXTURE, 3, 4, 0x28200000, 0x28300000);
    layout(BACK, 1, 16, 0x28400000, 0x28410000);
    ASSERT_EQ(cpu->m_memory.read<std::uint32_t>(TEXTURE + 0x30), 4u);
    ASSERT_GT(cpu->m_memory.read<std::uint32_t>(TEXTURE + 0x28), 0u);
    // Level 1 is 8x8 blocks, level 2 4x4, stored back to back in the linear mip chain.
    const auto word = [](std::uint32_t level, std::uint32_t face, std::uint32_t i) { return (level << 24) | (face << 16) | i; };
    const std::array<std::uint32_t, 3> mipOffset{0, 0, 8 * 8 * 16};
    for (std::uint32_t face = 0; face < 6; ++face)
        for (std::uint32_t level = 0; level < 3; ++level) {
            const std::uint32_t blocks = 16 >> level, words = blocks * blocks * 4;
            const std::uint32_t base = level ? 0x28110000 + mipOffset[level] : 0x28100000;
            for (std::uint32_t i = 0; i < words; ++i)
                cpu->m_memory.write<std::uint32_t>(base + i * 4, word(level, face, i));
            copy(STAGING, level, 0, TEXTURE, face);
        }
    for (std::uint32_t face = 0; face < 6; ++face)
        for (std::uint32_t level = 0; level < 3; ++level) {
            copy(TEXTURE, level, face, BACK, 0);
            const std::uint32_t blocks = 16 >> level, words = blocks * blocks * 4;
            const std::uint32_t base = level ? 0x28410000 + mipOffset[level] : 0x28400000;
            for (std::uint32_t i = 0; i < words; ++i)
                ASSERT_EQ(cpu->m_memory.read<std::uint32_t>(base + i * 4), word(level, face, i)) << "level " << level << " face " << face;
        }
}

TEST_F(Gx2CaptureTest, AlphaTestRegistersRecordTheirFunctionAndReference)
{
    using namespace Core::Gfx;
    constexpr std::uint32_t reg = 0x28001000;
    cpu->m_gpr[3] = reg;
    cpu->m_gpr[4] = 1;
    cpu->m_gpr[5] = 6; // GEQUAL
    cpu->m_fpr[1] = .375;
    call("GX2InitAlphaTestReg");
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(reg), 6u | (1u << 3));
    EXPECT_EQ(std::bit_cast<float>(cpu->m_memory.read<std::uint32_t>(reg + 4)), .375f);
    cpu->m_gpr[3] = reg;
    call("GX2SetAlphaTestReg");
    cpu->m_gpr[3] = 0;
    cpu->m_gpr[4] = 3;
    cpu->m_fpr[1] = .5;
    call("GX2SetAlphaTest");
    cpu->m_gpr[3] = 1;
    call("GX2SetAlphaToMask");
    const auto &commands = gx2Stream().commands();
    ASSERT_GE(commands.size(), 3u);
    const auto &fromReg = commands[commands.size() - 3], &direct = commands[commands.size() - 2], &mask = commands.back();
    EXPECT_EQ(fromReg.type, Gx2Cmd::SetAlphaTest);
    EXPECT_EQ(fromReg.gpr[0], 1u);
    EXPECT_EQ(fromReg.gpr[1], 6u);
    EXPECT_EQ(float(fromReg.fpr[0]), .375f);
    EXPECT_EQ(direct.gpr[0], 0u);
    EXPECT_EQ(direct.gpr[1], 3u);
    EXPECT_EQ(mask.type, Gx2Cmd::SetAlphaToMask);
    EXPECT_EQ(mask.gpr[0], 1u);
}

TEST_F(Gx2CaptureTest, SurfaceQueriesDescribeLevelsSwizzleAndFormats)
{
    constexpr std::uint32_t S = 0x28001000;
    surface(S, 0, 0, 64, 64, 0, 0);
    cpu->m_memory.write<std::uint32_t>(S + 0x10, 3);
    cpu->m_memory.write<std::uint32_t>(S + 0x14, 0x31); // BC1: 8-byte blocks
    cpu->m_gpr[3] = S;
    call("GX2CalcSurfaceSizeAndAlignment");
    const auto query = [&](const char *name, std::uint32_t argument) {
        cpu->m_gpr[3] = S;
        cpu->m_gpr[4] = argument;
        call(name);
        return std::uint32_t(cpu->m_gpr[3]);
    };
    EXPECT_EQ(query("GX2GetSurfaceMipPitch", 0), cpu->m_memory.read<std::uint32_t>(S + 0x3C));
    EXPECT_EQ(query("GX2GetSurfaceMipSliceSize", 0), cpu->m_memory.read<std::uint32_t>(S + 0x20));
    for (std::uint32_t level = 1; level < 3; ++level) {
        const auto layout = Core::Gfx::latteSurfaceLayout(64, 64, 1, 0x31, 1, cpu->m_memory.read<std::uint32_t>(S + 0x30), level);
        ASSERT_TRUE(layout);
        EXPECT_EQ(query("GX2GetSurfaceMipPitch", level), layout->pitch);
        EXPECT_EQ(query("GX2GetSurfaceMipSliceSize", level), layout->imageSize);
    }
    EXPECT_EQ(query("GX2GetSurfaceMipPitch", 3), 0u); // Past the last level.

    cpu->m_memory.write<std::uint32_t>(S + 0x30, 4);
    cpu->m_memory.write<std::uint32_t>(S + 0x34, 0x20000); // Macro tiled down to level 2.
    query("GX2SetSurfaceSwizzle", 5);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(S + 0x34), 0x20500u);
    EXPECT_EQ(query("GX2GetSurfaceSwizzle", 0), 5u);
    EXPECT_EQ(query("GX2GetSurfaceSwizzleOffset", 1), 0x500u);
    EXPECT_EQ(query("GX2GetSurfaceSwizzleOffset", 2), 0u);

    const auto format = [&](const char *name, std::uint32_t value) {
        cpu->m_gpr[3] = value;
        call(name);
        return std::uint32_t(cpu->m_gpr[3]);
    };
    EXPECT_EQ(format("GX2SurfaceIsCompressed", 0x433), 1u);
    EXPECT_EQ(format("GX2SurfaceIsCompressed", 0x1A), 0u);
    EXPECT_EQ(format("GX2GetSurfaceFormatBits", 0x31), 4u);
    EXPECT_EQ(format("GX2GetSurfaceFormatBits", 0x33), 8u);
    EXPECT_EQ(format("GX2GetSurfaceFormatBits", 0x1A), 32u);
}

TEST_F(Gx2CaptureTest, TextureCopyRejectsShortAllocationBeforeWriting)
{
    constexpr std::uint32_t SRC = 0x28001000, DST = 0x28002000;
    surface(SRC, 0x28010000, 8, 3, 1, 3, 16);
    surface(DST, 0x28020000, 12, 3, 1, 3, 16);
    cpu->m_memory.write<std::uint32_t>(0x28020000, 0xDEADBEEF);
    copySurface(SRC, DST);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(0x28020000), 0xDEADBEEF);
}

TEST_F(Gx2CaptureTest, FetchDeclarationSurvivesCallerReuse)
{
    constexpr unsigned SHADER = 0x28001000, PROGRAM = 0x28002000, ATTRS = 0x28003000;
    const std::array<std::uint32_t, 8> attr{2, 1, 12, 0x80D, 0, 0, 0x00010405, 3};
    for (unsigned i = 0; i < attr.size(); i++)
        cpu->m_memory.write<std::uint32_t>(ATTRS + i * 4, attr[i]);
    cpu->m_gpr[3] = SHADER;
    cpu->m_gpr[4] = PROGRAM;
    cpu->m_gpr[5] = 1;
    cpu->m_gpr[6] = ATTRS;
    cpu->m_gpr[7] = cpu->m_gpr[8] = 0;
    call("GX2InitFetchShaderEx");
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(SHADER + 0xC), PROGRAM);
    EXPECT_EQ(cpu->m_memory.read<std::uint32_t>(SHADER + 0x10), 1u);
    cpu->m_memory.write<std::uint32_t>(ATTRS, 99);
    cpu->m_gpr[3] = SHADER;
    call("GX2SetFetchShader");
    const auto &commands = Core::Gfx::gx2Stream().commands();
    ASSERT_EQ(commands.size(), 1u);
    EXPECT_EQ(commands[0].payload, (std::vector<std::uint32_t>(attr.begin(), attr.end())));
}

TEST_F(Gx2CaptureTest, StripsFansAndResourceShadersCoverTheWholeRectangle)
{
    using namespace Core::Gfx;
    constexpr unsigned vs = 0x28001000, ps = 0x28002000, color = 0x28003000;
    constexpr unsigned vsCode = 0x28004000, psCode = 0x28005000, vertices = 0x28006000, indices = 0x28007000;
    const std::vector<unsigned> vertexProgram{60u | (1u << 13) | (1u << 15), (0x27u << 23) | 0x688u, (2u << 13) | (2u << 15),
                                              (0x28u << 23) | (1u << 21) | 0x688u};
    const std::vector<unsigned> pixelProgram{0, (0x28u << 23) | (1u << 21) | 0x688u};
    const auto shader = [&](unsigned header, unsigned offset, unsigned resource, unsigned code, const auto &words, bool resourceBacked) {
        for (unsigned off = 0; off < 0x140; off += 4)
            cpu->m_memory.write<unsigned>(header + off, 0);
        // The resource size, rather than the unused direct size, selects the bytecode.
        cpu->m_memory.write<unsigned>(header + offset, resourceBacked ? 0 : words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, resourceBacked ? 0 : code);
        cpu->m_memory.write<unsigned>(header + resource + 4, 8);
        cpu->m_memory.write<unsigned>(header + resource + 8, words.size() / 2);
        cpu->m_memory.write<unsigned>(header + resource + 12, resourceBacked ? code : 0);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(code + i * 4, std::byteswap(words[i]));
    };
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (const auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    std::shared_ptr<VulkanRasterBackend> backend;
    if (std::getenv("WEMU_TEST_VULKAN") && SpirvCompiler::available())
        backend = std::make_shared<VulkanRasterBackend>();
    for (const bool resourceBacked: {false, true})
        for (const bool indexed: {false, true})
            for (const unsigned mode: {4u, 5u, 6u, 0x13u, 0x14u}) {
                SCOPED_TRACE(resourceBacked);
                SCOPED_TRACE(indexed);
                SCOPED_TRACE(mode);
                gx2Stream().clear();
                shader(vs, 0xD0, 0x124, vsCode, vertexProgram, resourceBacked);
                shader(ps, 0xA4, 0xD8, psCode, pixelProgram, resourceBacked);
                cpu->m_memory.write<unsigned>(vs + 0x40, 2);
                cpu->m_memory.write<unsigned>(vs + 0x44, 0);
                cpu->m_memory.write<unsigned>(vs + 0x48, 1);
                cpu->m_memory.write<unsigned>(vs + 0xC, 1);
                cpu->m_memory.write<unsigned>(vs + 0x10, 0xFFFFFF00);
                cpu->m_memory.write<unsigned>(ps + 0x10, 1);
                surface(color, 0x28010000, 8 * 8 * 4, 8, 8, 8, 1);
                // Resource-backed variants also exercise the renderer's resolved
                // AA representation on both reference and accelerated paths.
                cpu->m_memory.write<unsigned>(color + 0x18, resourceBacked ? 2 : 0);
                record("GX2SetColorBuffer", {color, 0});
                record("GX2SetColorControl", {0xCC, 0, 0, 1});
                cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[5] = 0;
                cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
                cpu->m_fpr[6] = 1;
                record("GX2SetViewport", {});
                record("GX2SetScissor", {0, 0, 8, 8});
                Gx2Command polygon{Gx2Cmd::SetPolygonControl};
                polygon.gpr[0] = 6; // clockwise front, cull back: both strip triangles must survive
                gx2Stream().push(polygon);
                Gx2Command fetch{Gx2Cmd::SetFetchShader};
                fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
                gx2Stream().push(fetch);
                record("GX2SetVertexShader", {vs});
                record("GX2SetPixelShader", {ps});
                const float positions[4][2]{{-1, 1}, {1, 1}, {-1, -1}, {1, -1}};
                const std::vector<unsigned> order = mode == 4                   ? std::vector<unsigned>{0, 1, 2, 2, 1, 3}
                                                    : mode == 5 || mode == 0x13 ? std::vector<unsigned>{0, 1, 3, 2}
                                                                                : std::vector<unsigned>{0, 1, 2, 3};
                // Nonzero first/base vertex and reordered indices must use the same topology.
                for (unsigned i = 0; i < order.size(); ++i) {
                    const auto corner = positions[order[i]];
                    const std::array<float, 8> data{corner[0], corner[1], 0, 1, .25f, .625f, .75f, 1};
                    for (unsigned c = 0; c < data.size(); ++c)
                        cpu->m_memory.write<unsigned>(vertices + (i + 2) * 32 + c * 4, std::bit_cast<unsigned>(data[c]));
                    cpu->m_memory.write<std::uint16_t>(indices + i * 2, i);
                }
                record("GX2SetAttribBuffer", {0, 8 * 32, 32, vertices});
                if (indexed && resourceBacked) {
                    constexpr unsigned buffer = 0x28008000;
                    cpu->m_memory.write<unsigned>(buffer + 4, 2);
                    cpu->m_memory.write<unsigned>(buffer + 8, order.size() + 3);
                    cpu->m_memory.write<unsigned>(buffer + 12, indices - 6);
                    record("GX2RDrawIndexed", {mode, buffer, 4, unsigned(order.size()), 3, 2, 1});
                } else if (indexed)
                    record("GX2DrawIndexedEx", {mode, unsigned(order.size()), 4, indices, 2, 1});
                else
                    record("GX2DrawEx", {mode, unsigned(order.size()), 2, 1});
                record("GX2CopyColorBufferToScanBuffer", {color, 1});
                gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
                Gx2Replayer reference;
                reference.replay(gx2Stream(), &cpu->m_memory);
                const auto &pixels = reference.framebuffer();
                for (unsigned y = 0; y < 8; ++y)
                    for (unsigned x = 0; x < 8; ++x) {
                        const auto offset = (y * Gx2Replayer::kWidth + x) * 4;
                        ASSERT_EQ((std::array{pixels[offset], pixels[offset + 1], pixels[offset + 2]}), (std::array<std::uint8_t, 3>{64, 159, 191}))
                                << x << ',' << y;
                    }
                if (backend) {
                    const auto draws = backend->completedDraws();
                    Gx2Replayer native;
                    native.setRasterBackend(backend);
                    native.setNativeVerificationInterval(0); // exercise direct GPU vertex/index assembly
                    native.replay(gx2Stream(), &cpu->m_memory);
                    EXPECT_EQ(backend->completedDraws(), draws + 1) << backend->lastError();
                    EXPECT_EQ(native.framebuffer(), pixels);
                    // Explicitly enabled stencil whose front/back faces always
                    // pass and keep their values must not force CPU rasterization.
                    auto identity = gx2Stream();
                    Gx2Command stencil{Gx2Cmd::SetDepthStencilControl};
                    stencil.gpr[2] = 7;
                    stencil.gpr[3] = 1;
                    stencil.payload = {1u | (1u << 7) | (7u << 8) | (7u << 20)};
                    auto &commands = identity.mutableCommands();
                    commands.insert(
                            std::find_if(commands.begin(), commands.end(),
                                         [](const auto &command) { return command.type == Gx2Cmd::DrawEx || command.type == Gx2Cmd::DrawIndexedEx; }),
                            stencil);
                    Gx2Replayer stencilNative;
                    stencilNative.setRasterBackend(backend);
                    stencilNative.setNativeVerificationInterval(0);
                    stencilNative.replay(identity, &cpu->m_memory);
                    EXPECT_EQ(backend->completedDraws(), draws + 2) << backend->lastError();
                    EXPECT_EQ(stencilNative.framebuffer(), pixels);
                    // Real stencil comparisons/updates remain outside the
                    // validated native subset and must retain the fallback.
                    for (const unsigned active: {1u << 14, 1u << 26, 1u << 8, 1u << 20}) {
                        auto nonIdentity = identity;
                        for (auto &command: nonIdentity.mutableCommands())
                            if (command.type == Gx2Cmd::SetDepthStencilControl)
                                command.payload[0] ^= active;
                        Gx2Replayer fallback;
                        fallback.setRasterBackend(backend);
                        fallback.setNativeVerificationInterval(0);
                        fallback.replay(nonIdentity, &cpu->m_memory);
                        EXPECT_EQ(backend->completedDraws(), draws + 2);
                    }
                }
            }
}

TEST_F(Gx2CaptureTest, VertexTextureBindingSnapshotsSurface)
{
    surface(0x28001000, 0x28020000, 1024, 16, 16, 16, 1);
    cpu->m_memory.write<std::uint32_t>(0x28001084, 0x05050500);
    cpu->m_gpr[3] = 0x28001000;
    cpu->m_gpr[4] = 3;
    call("GX2SetVertexTexture");
    cpu->m_memory.write<std::uint32_t>(0x28001024, 0);
    cpu->m_memory.write<std::uint32_t>(0x28001084, 0);
    const auto &commands = Core::Gfx::gx2Stream().commands();
    ASSERT_EQ(commands.size(), 1u);
    EXPECT_EQ(commands[0].type, Core::Gfx::Gx2Cmd::SetVertexTexture);
    EXPECT_EQ(commands[0].gpr[1], 3u);
    ASSERT_EQ(commands[0].payload.size(), 0x9Cu / 4);
    EXPECT_EQ(commands[0].payload[9], 0x28020000u);
    EXPECT_EQ(commands[0].payload[0x84 / 4], 0x05050500u);
}

TEST_F(Gx2CaptureTest, DeclaredAttributesAndPixelSemanticRenderWithEveryIndexEndian)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned VERTS = 0x28010000, INDICES = 0x28011000;
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<std::uint32_t>(VS + i, 0);
        cpu->m_memory.write<std::uint32_t>(PS + i, 0);
    }
    cpu->m_memory.write<std::uint32_t>(VS + 0x40, 2);
    cpu->m_memory.write<std::uint32_t>(VS + 0x44, 5);
    cpu->m_memory.write<std::uint32_t>(VS + 0x48, 9);
    cpu->m_memory.write<std::uint32_t>(VS + 0xC, 1);
    cpu->m_memory.write<std::uint32_t>(VS + 0x10, 0xFFFF07FF); // PARAM1 has semantic 7
    cpu->m_memory.write<std::uint32_t>(PS + 0x10, 1);
    cpu->m_memory.write<std::uint32_t>(PS + 0x14, 7); // R0 consumes semantic 7
    const std::array<std::uint32_t, 4> vs{60u | (1u << 13) | (1u << 15), (0x28u << 23) | 0x688u, 1u | (2u << 13) | (2u << 15),
                                          (0x28u << 23) | (1u << 21) | 0x688u};
    const std::array<std::uint32_t, 8> ps{2,
                                          1u << 23,
                                          0,
                                          (0x28u << 23) | (1u << 21) | 0x688u,
                                          0x10u | (3u << 8),
                                          0x30000000u | (1u << 12) | (2u << 15) | (3u << 18),
                                          (5u << 15) | (1u << 23),
                                          0};
    auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        cpu->m_memory.write<std::uint32_t>(header + offset, words.size() * 4);
        cpu->m_memory.write<std::uint32_t>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); i++)
            cpu->m_memory.write<std::uint32_t>(ptr + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP, vs);
    shader(PS, 0xA4, PSP, ps);
    const std::array<std::uint32_t, 16> attrs{5, 1, 4, 0x811, 0, 0, 0x00010205, 3, 9, 2, 24, 0x80D, 0, 0, 0x00010405, 3};
    for (unsigned i = 0; i < attrs.size(); i++)
        cpu->m_memory.write<std::uint32_t>(0x28003000 + i * 4, attrs[i]);
    cpu->m_gpr[3] = 0x28001000;
    cpu->m_gpr[4] = 0x28002000;
    cpu->m_gpr[5] = 2;
    cpu->m_gpr[6] = 0x28003000;
    cpu->m_gpr[7] = cpu->m_gpr[8] = 0;
    call("GX2InitFetchShaderEx");
    const float vertices[4][8] = {
            {99, -1, 1, 0, 99, 99, 0, 0}, {99, 1, 1, 0, 99, 99, 1, 0}, {99, 1, -1, 0, 99, 99, 1, 1}, {99, -1, -1, 0, 99, 99, 0, 1}};
    for (unsigned v = 0; v < 4; v++)
        for (unsigned c = 0; c < 8; c++)
            cpu->m_memory.write<std::uint32_t>(VERTS + v * 32 + c * 4, std::bit_cast<std::uint32_t>(vertices[v][c]));
    surface(0x28009000, 0x28040000, 256, 8, 8, 8, 1);
    surface(0x2800A000, 0x28050000, 16, 2, 2, 2, 1);
    cpu->m_memory.write<std::uint32_t>(0x28009080, 1);
    cpu->m_memory.write<std::uint32_t>(0x2800A080, 1);
    const std::array<std::uint32_t, 4> colors{0xFF0000FF, 0x00FF00FF, 0x0000FFFF, 0xFFFF00FF};
    for (unsigned i = 0; i < colors.size(); i++)
        cpu->m_memory.write<std::uint32_t>(0x28050000 + i * 4, colors[i]);
    struct TextureCase {
            unsigned map;
            bool image;
            std::array<std::array<std::uint8_t, 4>, 4> expected;
            unsigned format{0x1A};
    };
    const TextureCase textureCases[] = {
            {0x00010203, true, {{{255, 255, 255, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {255, 255, 255, 255}}}, 1},
            {0x00010203, true, {{{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 0, 255}, {255, 255, 0, 255}}}, 7},
            {0x01000504, true, {{{0, 255, 255, 0}, {255, 0, 255, 0}, {0, 0, 255, 0}, {255, 255, 255, 0}}}, 7},
            {0x00010203, true, {{{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 0, 255}, {255, 255, 0, 255}}}, 0xF},
            {0x01000504, true, {{{0, 255, 255, 0}, {255, 0, 255, 0}, {0, 0, 255, 0}, {255, 255, 255, 0}}}, 0xF},
            {0x00010203, true, {{{170, 0, 85, 136}, {170, 0, 85, 136}, {170, 0, 85, 136}, {170, 0, 85, 136}}}, 0x32},
            {0x02010003, true, {{{85, 0, 170, 136}, {85, 0, 170, 136}, {85, 0, 170, 136}, {85, 0, 170, 136}}}, 0x33},
            {0x00010203, true, {{{255, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {255, 0, 0, 255}}}, 0x80E},
            {0x00010203, true, {{{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 0, 255}}}},
            {0x02010003, true, {{{0, 0, 255, 255}, {0, 255, 0, 255}, {255, 0, 0, 255}, {0, 255, 255, 255}}}},
            {0x05050500, true, {{{255, 255, 255, 255}, {255, 255, 255, 0}, {255, 255, 255, 0}, {255, 255, 255, 255}}}},
            {0x04050405, false, {{{0, 255, 0, 255}, {0, 255, 0, 255}, {0, 255, 0, 255}, {0, 255, 0, 255}}}},
            {0x00000005, false, {{{0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}, {0, 0, 0, 255}}}},
    };
    for (const auto &textureCase: textureCases)
        for (const unsigned compressedTile: {0u, 1u, 2u, 4u})
            for (const unsigned samplerMode: {0u, 2u, 6u})
                for (const unsigned type: {0u, 1u, 4u, 9u}) {
                    if (textureCase.format == 0x80E && compressedTile)
                        continue;
                    SCOPED_TRACE(textureCase.map);
                    SCOPED_TRACE(textureCase.format);
                    SCOPED_TRACE(compressedTile);
                    SCOPED_TRACE(samplerMode);
                    SCOPED_TRACE(type);
                    const auto expectNativeFramebuffer = [&](const Gx2Replayer &native, const Gx2Replayer &reference) {
                        const auto &actual = native.framebuffer();
                        const auto &expected = reference.framebuffer();
                        ASSERT_EQ(actual.size(), expected.size());
                        // Native BC2/3 RGB interpolation rounds differently across
                        // drivers (e.g. llvmpipe returns 169 where the CPU returns
                        // 170). Keep alpha and all other formats byte-exact.
                        const bool compressedRgb = textureCase.format == 0x32 || textureCase.format == 0x33;
                        for (std::size_t i = 0; i < actual.size(); ++i)
                            ASSERT_LE(std::abs(int(actual[i]) - int(expected[i])), compressedRgb && i % 4 < 3 ? 1 : 0) << "Framebuffer byte " << i;
                    };
                    if (textureCase.format == 1 || textureCase.format == 7 || textureCase.format == 0xF) {
                        const unsigned components = textureCase.format == 1 ? 1 : textureCase.format == 0xF ? 4 : 2;
                        // Include padded rows and both micro/macro-tiled source layouts.
                        const unsigned tile = compressedTile;
                        surface(0x2800A000, 0x28050000, 64 * 32 * components, 2, 2, 64, tile);
                        cpu->m_memory.write<std::uint32_t>(0x2800A014, textureCase.format);
                        for (unsigned y = 0; y < 2; ++y)
                            for (unsigned x = 0; x < 2; ++x) {
                                const auto offset = tiledElementOffset(x, y, 64, components * 8, tile, 0);
                                const auto color = colors[y * 2 + x];
                                for (unsigned c = 0; c < components; ++c)
                                    cpu->m_memory.write<std::uint8_t>(0x28050000 + offset + c,
                                                                      color >> (24 - (textureCase.format == 0xF ? c / 2 : c) * 8));
                            }
                    } else if (compressedTile || textureCase.format == 0x32 || textureCase.format == 0x33) {
                        // GX2 pitch is in compression blocks, not pixels. Cross both
                        // microtile and macro-tile rows with four solid-color quadrants.
                        const bool separateAlpha = textureCase.format == 0x32 || textureCase.format == 0x33;
                        const unsigned blockBytes = separateAlpha ? 16 : 8;
                        surface(0x2800A000, 0x28050000, 64 * 32 * blockBytes, 256, 128, 64, compressedTile);
                        cpu->m_memory.write<std::uint32_t>(0x2800A014, separateAlpha ? textureCase.format : 0x31);
                        const std::uint16_t endpoints[4]{0xF800, 0x07E0, 0x001F, 0xFFE0};
                        for (unsigned y = 0; y < 32; y++)
                            for (unsigned x = 0; x < 64; x++) {
                                const auto address = 0x28050000 + tiledElementOffset(x, y, 64, blockBytes * 8, compressedTile, 0);
                                const auto color = endpoints[(y >= 16 ? 2 : 0) + (x >= 32 ? 1 : 0)];
                                if (separateAlpha) {
                                    // BC2/3 always have four RGB colors, even with c0 <= c1.
                                    const std::array<std::uint8_t, 16> block{136, 136, 136, 136, 136, 136, 136, 136,
                                                                             31,  0,   0,   248, 255, 255, 255, 255};
                                    for (unsigned b = 0; b < block.size(); ++b)
                                        cpu->m_memory.write<std::uint8_t>(address + b, textureCase.format == 0x33 && b >= 2 && b < 8 ? 0 : block[b]);
                                } else
                                    for (unsigned b = 0; b < 8; b++)
                                        cpu->m_memory.write<std::uint8_t>(address + b, b < 4 ? color >> ((b & 1) * 8) : 0);
                            }
                    } else {
                        surface(0x2800A000, 0x28050000, 16, 2, 2, 2, 1);
                        cpu->m_memory.write<std::uint32_t>(0x2800A014, textureCase.format);
                        for (unsigned i = 0; i < colors.size(); i++)
                            cpu->m_memory.write<std::uint32_t>(0x28050000 + i * 4,
                                                               textureCase.format == 0x80E
                                                                       ? std::byteswap(std::bit_cast<std::uint32_t>(i == 0 || i == 3 ? 1.0f : 0.0f))
                                                                       : colors[i]);
                    }
                    for (unsigned v = 0; v < 4; v++)
                        cpu->m_memory.write<std::uint32_t>(VERTS + v * 32 + 24, std::bit_cast<std::uint32_t>(samplerMode ? -0.25f : vertices[v][6]));
                    cpu->m_memory.write<std::uint32_t>(0x2800A084, textureCase.map);
                    cpu->m_memory.write<std::uint32_t>(0x2800A024, textureCase.image ? 0x28050000 : 0);
                    const unsigned bytes = type == 1 || type == 9 ? 4 : 2;
                    const unsigned order[6]{0, 1, 2, 0, 2, 3};
                    for (unsigned i = 0; i < 6; i++)
                        for (unsigned b = 0; b < bytes; b++)
                            cpu->m_memory.write<std::uint8_t>(INDICES + i * bytes + b, order[i] >> ((type < 4 ? b : bytes - 1 - b) * 8));
                    gx2Stream().clear();
                    auto record = [&](const char *name, std::initializer_list<std::uint32_t> args) {
                        unsigned r = 3;
                        for (const auto arg: args)
                            cpu->m_gpr[r++] = arg;
                        call(name);
                    };
                    record("GX2SetColorBuffer", {0x28009000, 0});
                    record("GX2SetColorControl", {0xCC, 0, 0, 1});
                    cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
                    cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
                    record("GX2SetViewport", {});
                    record("GX2SetFetchShader", {0x28001000});
                    record("GX2SetVertexShader", {VS});
                    record("GX2SetPixelShader", {PS});
                    record("GX2SetPixelTexture", {0x2800A000, 3});
                    record("GX2SetVertexTexture", {0x2800A000, 0}); // unrelated binding must not block native collection
                    record("GX2InitSampler", {0x2800B000, samplerMode, 0});
                    record("GX2InitSamplerBorderType", {0x2800B000, 3});
                    cpu->m_fpr[1] = 1;
                    cpu->m_fpr[2] = 0;
                    cpu->m_fpr[3] = 1;
                    cpu->m_fpr[4] = 1;
                    record("GX2SetPixelSamplerBorderColor", {5});
                    record("GX2SetPixelSampler", {0x2800B000, 5});
                    cpu->m_memory.write<std::uint32_t>(0x2800B000, 0);
                    cpu->m_memory.write<std::uint32_t>(0x2800A084, 0); // caller may reuse the descriptor before replay
                    record("GX2SetAttribBuffer", {1, 128, 32, VERTS});
                    record("GX2SetAttribBuffer", {2, 128, 32, VERTS});
                    record("GX2DrawIndexedEx", {4, 6, type, INDICES, 0, 1});
                    record("GX2CopyColorBufferToScanBuffer", {0x28009000, 1});
                    gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
                    Gx2Replayer replayer;
                    replayer.setRasterWorkerCount(1);
                    replayer.replay(gx2Stream(), &cpu->m_memory);
                    Gx2Replayer parallel;
                    parallel.setRasterWorkerCount(4, 0);
                    parallel.setRasterVerificationInterval(1);
                    parallel.replay(gx2Stream(), &cpu->m_memory);
                    EXPECT_EQ(parallel.verifiedRasterTriangles(), 2u);
                    EXPECT_EQ(parallel.framebuffer(), replayer.framebuffer());
                    const auto &fb = replayer.framebuffer();
                    ASSERT_FALSE(fb.empty());
                    auto pixel = [&](unsigned x, unsigned y) {
                        const auto off = scanOffset(x, y, 8, 8);
                        return std::array<std::uint8_t, 4>{fb[off], fb[off + 1], fb[off + 2], fb[off + 3]};
                    };
                    const std::array<std::uint8_t, 4> border{255, 0, 255, 255};
                    EXPECT_EQ(pixel(1, 1), samplerMode == 6 ? border : textureCase.expected[0]);
                    EXPECT_EQ(pixel(6, 1), samplerMode == 6 ? border : textureCase.expected[samplerMode == 2 ? 0 : 1]);
                    EXPECT_EQ(pixel(1, 6), samplerMode == 6 ? border : textureCase.expected[2]);
                    EXPECT_EQ(pixel(6, 6), samplerMode == 6 ? border : textureCase.expected[samplerMode == 2 ? 2 : 3]);
                    if ((textureCase.format == 1 || textureCase.format == 7 || textureCase.format == 0xF || textureCase.format == 0x32 ||
                         textureCase.format == 0x33 || textureCase.format == 0x80E) &&
                        !samplerMode && !type && std::getenv("WEMU_TEST_VULKAN") && SpirvCompiler::available()) {
                        auto backend = std::make_shared<VulkanRasterBackend>();
                        Gx2Replayer native;
                        native.setRasterBackend(backend);
                        native.setNativeVerificationInterval(1);
                        native.replay(gx2Stream(), &cpu->m_memory);
                        EXPECT_EQ(backend->completedDraws(), 1u) << backend->lastError();
                        EXPECT_EQ(native.comparedNativeDraws(), 1u);
                        expectNativeFramebuffer(native, replayer);
                    }
                    if (textureCase.format == 1 && textureCase.map == 0x00010203 && !compressedTile && !samplerMode && !type) {
                        auto gatherWords = ps;
                        gatherWords[4] = (gatherWords[4] & ~31u) | 0x0Fu;
                        shader(PS, 0xA4, PSP, gatherWords);
                        auto gatherStream = gx2Stream();
                        for (auto &command: gatherStream.mutableCommands())
                            if (command.type == Gx2Cmd::SetPixelTexture)
                                command.payload[4] = 1;
                        Gx2Replayer reference;
                        reference.replay(gatherStream, &cpu->m_memory);
                        const auto offset = scanOffset(1, 1, 8, 8);
                        const auto &gathered = reference.framebuffer();
                        ASSERT_GT(gathered.size(), offset + 3);
                        EXPECT_EQ((std::array<std::uint8_t, 4>{gathered[offset], gathered[offset + 1], gathered[offset + 2], gathered[offset + 3]}),
                                  (std::array<std::uint8_t, 4>{0, 255, 0, 255}));
                        if (std::getenv("WEMU_TEST_VULKAN") && SpirvCompiler::available()) {
                            auto backend = std::make_shared<VulkanRasterBackend>();
                            Gx2Replayer native;
                            native.setRasterBackend(backend);
                            native.setNativeVerificationInterval(1);
                            native.replay(gatherStream, &cpu->m_memory);
                            EXPECT_EQ(backend->completedDraws(), 1u) << backend->lastError();
                            EXPECT_EQ(native.comparedNativeDraws(), 1u);
                            EXPECT_EQ(native.framebuffer(), gathered);
                            for (unsigned mipCount: {0u, 2u}) {
                                auto invalid = gatherStream;
                                for (auto &command: invalid.mutableCommands())
                                    if (command.type == Gx2Cmd::SetPixelTexture)
                                        command.payload[4] = mipCount;
                                auto rejectedBackend = std::make_shared<VulkanRasterBackend>();
                                Gx2Replayer rejected;
                                rejected.setRasterBackend(rejectedBackend);
                                rejected.replay(invalid, &cpu->m_memory);
                                EXPECT_EQ(rejectedBackend->completedDraws(), 0u);
                            }
                        }
                        shader(PS, 0xA4, PSP, ps);
                    }
                    if (textureCase.map == 0x00010203 && !compressedTile && !samplerMode && !type) {
                        struct BackendProbe final : RasterBackend {
                                unsigned calls{};
                                bool accept{}, malformed{}, expectBlend{}, expectSnapshot{};
                                const std::uint8_t *expectedBorrowed{};
                                std::array<float, 4> firstTexel{};
                                std::optional<RasterResult> render(const RasterDraw &draw) override
                                {
                                    ++calls;
                                    // Two triangles share the quad's four corners through indices.
                                    EXPECT_EQ(draw.vertices.size(), 4u);
                                    EXPECT_EQ(draw.indices.size(), 6u);
                                    EXPECT_EQ(draw.constants.size(), 256u);
                                    EXPECT_EQ(draw.width, 8u);
                                    EXPECT_EQ(draw.height, 8u);
                                    EXPECT_EQ(draw.channelMask, 15u);
                                    EXPECT_EQ(draw.blend.enabled, expectBlend);
                                    if (expectBlend) {
                                        EXPECT_EQ(draw.blend.alphaSource, draw.blend.colorSource);
                                        EXPECT_EQ(draw.blend.alphaDestination, draw.blend.colorDestination);
                                        EXPECT_EQ(draw.blend.alphaOperation, draw.blend.colorOperation);
                                    }
                                    EXPECT_EQ(draw.textures.size(), 1u);
                                    if (!draw.textures.empty()) {
                                        EXPECT_EQ(draw.textures[0].binding.resource, 3u);
                                        EXPECT_EQ(draw.textures[0].binding.sampler, 5u);
                                        firstTexel = draw.textures[0].texel(0, 0);
                                        if (calls == 1 && expectedBorrowed) {
                                            EXPECT_EQ(draw.textures[0].unorm8.data(), expectedBorrowed);
                                            EXPECT_EQ(draw.textures[0].unorm8Channels, 4u);
                                        }
                                        if (expectSnapshot)
                                            EXPECT_FALSE(draw.textures[0].unorm8.empty());
                                        if (!draw.textures[0].unorm8.empty()) {
                                            for (unsigned y = 0; y < draw.textures[0].height; ++y)
                                                for (unsigned x = 0; x < draw.textures[0].width; ++x) {
                                                    const auto reference = draw.textures[0].texel(x, y);
                                                    const auto &texture = draw.textures[0];
                                                    const auto channels = texture.unorm8Channels;
                                                    const auto offset = (y * texture.unorm8Pitch + x) * channels;
                                                    std::array<float, 4> raw{0, 0, 0, 1};
                                                    for (unsigned c = 0; c < channels; ++c)
                                                        raw[c] = texture.unorm8[offset + c] / 255.f;
                                                    if (channels == 1)
                                                        raw[1] = raw[2] = raw[0];
                                                    for (unsigned c = 0; c < 4; ++c) {
                                                        const auto selector = (texture.unorm8Map >> (24 - c * 8)) & 7;
                                                        EXPECT_FLOAT_EQ(selector < 4 ? raw[selector] : selector == 5 ? 1.f : 0.f, reference[c]);
                                                    }
                                                }
                                        }
                                    }
                                    if (!draw.vertices.empty()) {
                                        EXPECT_FLOAT_EQ(draw.vertices[0].inputs[0][1], 0.0f);
                                        EXPECT_FLOAT_EQ(draw.vertices[0].inputs[0][3], 1.0f);
                                    }
                                    if (!accept)
                                        return std::nullopt;
                                    RasterResult result;
                                    result.rgba.assign(draw.target.begin(), draw.target.end());
                                    for (unsigned y = 0; y < draw.height; ++y)
                                        for (unsigned x = 0; x < draw.width; ++x) {
                                            const auto off = (y * draw.pitch + x) * 4;
                                            const std::array<std::uint8_t, 4> color{9, 17, 33, 255};
                                            std::copy(color.begin(), color.end(), result.rgba.begin() + off);
                                        }
                                    if (malformed)
                                        result.rgba.pop_back();
                                    result.pixels = draw.width * draw.height;
                                    result.alphaSum = result.pixels * 255;
                                    return result;
                                }
                        };
                        auto backend = std::make_shared<BackendProbe>();
                        backend->expectSnapshot = textureCase.format == 1 || textureCase.format == 7 || textureCase.format == 0x1A;
                        if (textureCase.format == 0x1A)
                            backend->expectedBorrowed = cpu->m_memory.hostPtr(0x28050000);
                        Gx2Replayer fallback;
                        fallback.setRasterBackend(backend);
                        fallback.replay(gx2Stream(), &cpu->m_memory);
                        EXPECT_EQ(backend->calls, 1u);
                        std::array<float, 4> expectedTexel{};
                        for (unsigned c = 0; c < 4; ++c)
                            expectedTexel[c] = float(textureCase.expected[0][c]) / 255.f;
                        EXPECT_EQ(backend->firstTexel, expectedTexel);
                        EXPECT_EQ(fallback.framebuffer(), replayer.framebuffer());
                        if (textureCase.format == 0x1A) {
                            constexpr unsigned width = 854, height = 480, image = 0x28200000, target = 0x28400000;
                            for (unsigned y = 0; y < height; ++y)
                                for (unsigned x = 0; x < width; ++x)
                                    cpu->m_memory.write<std::uint32_t>(image + (y * width + x) * 4, ((x ^ y) & 1) ? 0xFFFFFFFF : 0x000000FF);
                            auto wideStream = gx2Stream();
                            for (auto &command: wideStream.mutableCommands()) {
                                const bool texture = command.type == Gx2Cmd::SetPixelTexture;
                                if (texture || command.type == Gx2Cmd::SetColorBuffer || command.type == Gx2Cmd::CopyColorBufferToScanBuffer) {
                                    command.payload[1] = width;
                                    command.payload[2] = height;
                                    command.payload[8] = width * height * 4;
                                    command.payload[9] = texture ? image : target;
                                    command.payload[12] = 16;
                                    command.payload[15] = width;
                                } else if (command.type == Gx2Cmd::SetViewport) {
                                    command.fpr[2] = width;
                                    command.fpr[3] = height;
                                } else if (command.type == Gx2Cmd::SetPixelSampler) {
                                    command.payload[0] = 2 | (2 << 3) | (1 << 9);
                                }
                            }
                            Gx2Replayer wide;
                            wide.setRasterWorkerCount(1);
                            wide.replay(wideStream, &cpu->m_memory);
                            unsigned maxError = 0, errorX = 0, errorY = 0;
                            for (unsigned y = 0; y < height; ++y)
                                for (unsigned x = 0; x < width; ++x) {
                                    const int expected = ((x ^ y) & 1) ? 255 : 0;
                                    const auto offset = scanOffset(x, y, width, height);
                                    for (unsigned c = 0; c < 3; ++c) {
                                        const auto error = unsigned(std::abs(int(wide.framebuffer()[offset + c]) - expected));
                                        if (error > maxError) {
                                            maxError = error;
                                            errorX = x;
                                            errorY = y;
                                        }
                                    }
                                }
                            EXPECT_LE(maxError, 1u)
                                    << "One-to-one linear sampling must not drift across texel centers at " << errorX << "," << errorY;
                            Gx2Replayer wideParallel;
                            wideParallel.setRasterWorkerCount(4, 0);
                            wideParallel.replay(wideStream, &cpu->m_memory);
                            EXPECT_EQ(wideParallel.framebuffer(), wide.framebuffer());
                        }
                        std::shared_ptr<VulkanRasterBackend> nativeBackend;
                        const auto enabled = [](const char *name) {
                            const auto *value = std::getenv(name);
                            return value && std::string_view(value) == "1";
                        };
                        if (textureCase.format == 0x1A && enabled("WEMU_NATIVE_DEFER_READBACK") && enabled("WEMU_NATIVE_RESIDENT_TEXTURES") &&
                            enabled("WEMU_NATIVE_RESIDENT_TARGETS")) {
                            struct DeferredProbe final : RasterBackend {
                                    unsigned calls{}, reads{}, clipped{};
                                    bool rejectSecond{}, separateTarget{};
                                    bool supportsRenderedTextures() const override { return true; }
                                    bool supportsRenderedTargets() const override { return true; }
                                    std::optional<RasterResult> render(const RasterDraw &) override { return std::nullopt; }
                                    std::optional<RasterResult> renderDeferred(const RasterDraw &draw) override
                                    {
                                        if (draw.scissor[0] >= int(draw.width) || draw.scissor[1] >= int(draw.height)) {
                                            ++clipped;
                                            return std::nullopt;
                                        }
                                        ++calls;
                                        if (calls == 2) {
                                            EXPECT_EQ(reads, 0u) << "Unused feedback binding must not materialize the target";
                                            EXPECT_EQ(bool(draw.renderedTarget), !separateTarget);
                                            if (rejectSecond)
                                                return std::nullopt;
                                        }
                                        if (separateTarget && calls == 3) {
                                            EXPECT_EQ(reads, 0u) << "Software drawing to another target must not materialize this output";
                                            EXPECT_TRUE(draw.renderedTarget);
                                        }
                                        RasterResult result;
                                        const auto bytes = draw.target.size();
                                        result.readback = std::make_shared<RasterReadback>(bytes, [this, bytes] {
                                            ++reads;
                                            return std::vector<std::uint8_t>(bytes, 71);
                                        });
                                        return result;
                                    }
                            };
                            auto chain = gx2Stream();
                            auto &commands = chain.mutableCommands();
                            const auto drawCommand = *std::find_if(commands.begin(), commands.end(),
                                                                   [](const auto &command) { return command.type == Gx2Cmd::DrawIndexedEx; });
                            record("GX2SetPixelTexture", {0x28009000, 15}); // Shader samples slot 3, not 15.
                            const auto unusedAlias = gx2Stream().commands().back();
                            gx2Stream().mutableCommands().pop_back();
                            auto present = std::find_if(commands.begin(), commands.end(),
                                                        [](const auto &command) { return command.type == Gx2Cmd::CopyColorBufferToScanBuffer; });
                            present = commands.insert(present, unusedAlias);
                            commands.insert(present + 1, drawCommand);
                            // A degenerate draw between native draws must not force
                            // their deferred output back to the CPU.
                            constexpr unsigned emptyIndices = 0x28011200;
                            for (unsigned i = 0; i < 24; ++i)
                                cpu->m_memory.write<std::uint8_t>(emptyIndices + i, 0);
                            auto degenerate = drawCommand;
                            degenerate.gpr[3] = emptyIndices;
                            const auto firstDraw = std::find_if(commands.begin(), commands.end(),
                                                                [](const auto &command) { return command.type == Gx2Cmd::DrawIndexedEx; });
                            commands.insert(firstDraw + 1, {Gx2Command{Gx2Cmd::SetScissor, {8, 8, 8, 8}}, drawCommand,
                                                            Gx2Command{Gx2Cmd::SetScissor, {0, 0, 8, 8}}, degenerate});
                            for (const bool reject: {false, true}) {
                                auto deferred = std::make_shared<DeferredProbe>();
                                deferred->rejectSecond = reject;
                                Gx2Replayer replay;
                                replay.setRasterBackend(deferred);
                                replay.setNativeVerificationInterval(0);
                                replay.replay(chain, &cpu->m_memory);
                                EXPECT_EQ(deferred->calls, 2u);
                                EXPECT_EQ(deferred->clipped, 1u);
                                EXPECT_EQ(deferred->reads, 1u);
                                if (reject)
                                    EXPECT_EQ(replay.framebuffer(), replayer.framebuffer());
                                else
                                    EXPECT_EQ(replay.framebuffer()[0], 71);
                            }
                            // A covered fallback on B must not read unrelated A;
                            // its subsequent native draw still consumes the GPU version.
                            auto separate = gx2Stream();
                            auto &separateCommands = separate.mutableCommands();
                            const auto originalTarget = *std::find_if(separateCommands.begin(), separateCommands.end(),
                                                                      [](const auto &command) { return command.type == Gx2Cmd::SetColorBuffer; });
                            auto otherTarget = originalTarget;
                            otherTarget.payload[0x24 / 4] = 0x28092000;
                            auto separatePresent = std::find_if(separateCommands.begin(), separateCommands.end(), [](const auto &command) {
                                return command.type == Gx2Cmd::CopyColorBufferToScanBuffer;
                            });
                            separateCommands.insert(separatePresent, {otherTarget, drawCommand, originalTarget, drawCommand});
                            auto separateProbe = std::make_shared<DeferredProbe>();
                            separateProbe->rejectSecond = separateProbe->separateTarget = true;
                            Gx2Replayer separateReplay;
                            separateReplay.setRasterBackend(separateProbe);
                            separateReplay.setNativeVerificationInterval(0);
                            separateReplay.replay(separate, &cpu->m_memory);
                            EXPECT_EQ(separateProbe->calls, 3u);
                            EXPECT_EQ(separateProbe->reads, 1u);
                            EXPECT_EQ(separateReplay.framebuffer()[0], 71);
                            if (textureCase.map == 0x00010203 && !compressedTile && !samplerMode && !type) {
                                struct VerificationProbe final : RasterBackend {
                                        unsigned calls{};
                                        std::vector<std::uint8_t> firstPixels;
                                        bool supportsRenderedTargets() const override { return true; }
                                        bool supportsRenderedTextures() const override { return true; }
                                        std::optional<RasterResult> render(const RasterDraw &) override { return std::nullopt; }
                                        std::optional<RasterResult> renderDeferred(const RasterDraw &draw) override
                                        {
                                            ++calls;
                                            auto pixels = calls == 1 ? firstPixels : std::vector<std::uint8_t>(draw.target.size(), 255);
                                            if (calls == 3)
                                                EXPECT_TRUE(draw.renderedTarget);
                                            RasterResult result;
                                            result.readback = std::make_shared<RasterReadback>(pixels.size(), [pixels] { return pixels; });
                                            return result;
                                        }
                                };
                                auto verifyStream = gx2Stream();
                                auto &verifyCommands = verifyStream.mutableCommands();
                                auto whiteTexture = *std::find_if(verifyCommands.begin(), verifyCommands.end(), [](const auto &command) {
                                    return command.type == Gx2Cmd::SetPixelTexture && command.gpr[1] == 3;
                                });
                                whiteTexture.payload[0x84 / 4] = 0x05050505;
                                const auto verifyPresent = std::find_if(verifyCommands.begin(), verifyCommands.end(), [](const auto &command) {
                                    return command.type == Gx2Cmd::CopyColorBufferToScanBuffer;
                                });
                                verifyCommands.insert(verifyPresent,
                                                      {whiteTexture, drawCommand, Gx2Command{Gx2Cmd::SetScissor, {8, 8, 8, 8}}, drawCommand});
                                auto verificationProbe = std::make_shared<VerificationProbe>();
                                for (unsigned y = 0; y < 8; ++y)
                                    for (unsigned x = 0; x < 8; ++x) {
                                        const auto pixel = replayer.framebuffer().begin() + scanOffset(x, y, 8, 8);
                                        verificationProbe->firstPixels.insert(verificationProbe->firstPixels.end(), pixel, pixel + 4);
                                    }
                                Gx2Replayer verified;
                                verified.setRasterBackend(verificationProbe);
                                // Draw 0 is checked, draw 1 stays deferred, and
                                // clipped draw 2 must compare its preserved GPU input.
                                verified.setNativeVerificationInterval(2);
                                verified.replay(verifyStream, &cpu->m_memory);
                                EXPECT_EQ(verificationProbe->calls, 3u);
                                EXPECT_EQ(verified.comparedNativeDraws(), 2u);
                                EXPECT_EQ(verified.differingNativeDraws(), 0u);
                                EXPECT_EQ(verified.framebuffer()[0], 255);
                            }
                        }
                        Gx2Replayer native;
                        if (std::getenv("WEMU_TEST_VULKAN") && SpirvCompiler::available()) {
                            nativeBackend = std::make_shared<VulkanRasterBackend>();
                            native.setRasterBackend(nativeBackend);
                            native.setNativeVerificationInterval(1);
                            native.replay(gx2Stream(), &cpu->m_memory);
                            EXPECT_EQ(native.comparedNativeDraws(), 1u);
                            EXPECT_EQ(native.differingNativeDraws(), native.framebuffer() == replayer.framebuffer() ? 0u : 1u);
                            EXPECT_EQ(nativeBackend->completedDraws(), 1u) << nativeBackend->lastError();
                            expectNativeFramebuffer(native, replayer);
                        }
                        auto accepted = std::make_shared<BackendProbe>();
                        // Disabling separate alpha blending does not disable RGB blending.
                        auto blendStream = gx2Stream();
                        for (auto &command: blendStream.mutableCommands())
                            if (command.type == Gx2Cmd::SetColorControl)
                                command.gpr[1] = 1;
                        Gx2Command blendCommand{Gx2Cmd::SetBlendControl};
                        blendCommand.gpr = {0, 0, 1, 0, 0, 13, 14, 2}; // preserve destination; separate alpha off
                        blendStream.mutableCommands().insert(blendStream.mutableCommands().begin(), blendCommand);
                        auto blendProbe = std::make_shared<BackendProbe>();
                        blendProbe->expectBlend = true;
                        Gx2Replayer blended, blendFallback;
                        blendFallback.setRasterBackend(blendProbe);
                        blended.replay(blendStream, &cpu->m_memory);
                        blendFallback.replay(blendStream, &cpu->m_memory);
                        EXPECT_EQ(blendProbe->calls, 1u);
                        EXPECT_EQ(blendFallback.framebuffer(), blended.framebuffer());
                        EXPECT_EQ(blended.framebuffer()[0], 0);
                        if (nativeBackend) {
                            Gx2Replayer nativeBlended;
                            nativeBlended.setRasterBackend(nativeBackend);
                            nativeBlended.replay(blendStream, &cpu->m_memory);
                            EXPECT_EQ(nativeBackend->completedDraws(), 2u) << nativeBackend->lastError();
                            EXPECT_EQ(nativeBlended.framebuffer(), blended.framebuffer());
                        }
                        accepted->accept = true;
                        Gx2Replayer committed;
                        committed.setRasterBackend(accepted);
                        committed.setNativeVerificationInterval(1);
                        committed.replay(gx2Stream(), &cpu->m_memory);
                        EXPECT_EQ(committed.comparedNativeDraws(), 1u);
                        EXPECT_EQ(committed.differingNativeDraws(), 1u);
                        EXPECT_EQ(accepted->calls, 1u);
                        EXPECT_EQ(committed.framebuffer()[0], 9);
                        EXPECT_EQ(committed.framebuffer()[1], 17);
                        EXPECT_EQ(committed.framebuffer()[2], 33);
                        accepted->malformed = true;
                        EXPECT_THROW(committed.replay(gx2Stream(), &cpu->m_memory), std::runtime_error);
                        for (const unsigned interval: {0u, 2u}) {
                            Gx2Replayer sampled;
                            sampled.setRasterWorkerCount(4, 0);
                            sampled.setRasterVerificationInterval(interval);
                            sampled.replay(gx2Stream(), &cpu->m_memory);
                            EXPECT_EQ(sampled.verifiedRasterTriangles(), interval ? 1u : 0u);
                            EXPECT_EQ(sampled.framebuffer(), replayer.framebuffer());
                        }
                        // Mirror an already rendered texture. Self-feedback must read the
                        // pre-draw image, and each later draw must see the updated backing.
                        cpu->m_memory.write<std::uint32_t>(0x28009084, 0x00010203);
                        for (unsigned v = 0; v < 4; ++v)
                            cpu->m_memory.write<std::uint32_t>(VERTS + v * 32 + 24, std::bit_cast<std::uint32_t>(1.0f - vertices[v][6]));
                        surface(0x2800C000, 0x28060000, 256, 8, 8, 8, 1);
                        for (unsigned pass = 0; pass < 3; ++pass) {
                            gx2Stream().clear();
                            const unsigned target = pass == 2 ? 0x2800C000 : 0x28009000;
                            record("GX2SetColorBuffer", {target, 0});
                            record("GX2SetPixelTexture", {0x28009000, 3});
                            record("GX2DrawIndexedEx", {4, 6, type, INDICES, 0, 1});
                            record("GX2CopyColorBufferToScanBuffer", {target, 1});
                            gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
                            replayer.replay(gx2Stream(), &cpu->m_memory);
                            parallel.replay(gx2Stream(), &cpu->m_memory);
                            fallback.replay(gx2Stream(), &cpu->m_memory);
                            EXPECT_EQ(backend->calls, pass + 2);
                            // The third draw samples the second draw's unmirrored result.
                            const auto expectedBefore = textureCase.expected[pass == 1 ? 1u : 0u];
                            for (unsigned c = 0; c < 4; ++c)
                                EXPECT_FLOAT_EQ(backend->firstTexel[c], expectedBefore[c] / 255.0f);
                            EXPECT_EQ(fallback.framebuffer(), replayer.framebuffer());
                            if (nativeBackend) {
                                native.replay(gx2Stream(), &cpu->m_memory);
                                EXPECT_EQ(nativeBackend->completedDraws(), pass + 3u) << nativeBackend->lastError();
                                expectNativeFramebuffer(native, replayer);
                                if (pass == 2)
                                    EXPECT_GE(nativeBackend->reusedDraws(), 2u);
                            }
                            EXPECT_EQ(parallel.framebuffer(), replayer.framebuffer());
                            const unsigned flip = pass == 1 ? 0 : 1;
                            EXPECT_EQ(pixel(1, 1), textureCase.expected[0 ^ flip]);
                            EXPECT_EQ(pixel(6, 1), textureCase.expected[1 ^ flip]);
                            EXPECT_EQ(pixel(1, 6), textureCase.expected[2 ^ flip]);
                            EXPECT_EQ(pixel(6, 6), textureCase.expected[3 ^ flip]);
                        }
                        surface(0x2800A000, 0x28050000, 48, 2, 2, 2, 16);
                        cpu->m_memory.write<std::uint32_t>(0x2800A000, 5);
                        cpu->m_memory.write<std::uint32_t>(0x2800A00C, 3);
                        cpu->m_memory.write<std::uint32_t>(0x2800A084, 0x00010203);
                        for (unsigned layer = 0; layer < 3; ++layer)
                            for (unsigned texel = 0; texel < 4; ++texel)
                                cpu->m_memory.write<std::uint32_t>(0x28050000 + layer * 16 + texel * 4, colors[layer]);
                        struct LayerCase {
                                float coordinate;
                                unsigned first, count, expected;
                        };
                        const LayerCase layers[] = {{-20, 0, 3, 0},  {0.49f, 0, 3, 0}, {0.5f, 0, 3, 1},
                                                    {1.5f, 0, 3, 2}, {20, 0, 3, 2},    {0, 1, 2, 1},
                                                    {1, 1, 2, 2},    {-20, 1, 2, 1},   {0, 3, 1, 3},
                                                    {0, 2, 2, 3},    {0, 0, 0, 3},     {std::numeric_limits<float>::quiet_NaN(), 0, 3, 3}};
                        unsigned validArrayDraws = 0;
                        for (const auto &layer: layers) {
                            // TEX selects R0.x for Z; use constant U to exercise fractional layer rounding.
                            for (unsigned v = 0; v < 4; ++v)
                                cpu->m_memory.write<std::uint32_t>(VERTS + v * 32 + 24, std::bit_cast<std::uint32_t>(layer.coordinate));
                            cpu->m_memory.write<std::uint32_t>(0x2800A07C, layer.first);
                            cpu->m_memory.write<std::uint32_t>(0x2800A080, layer.count);
                            gx2Stream().clear();
                            record("GX2SetPixelTexture", {0x2800A000, 3});
                            record("GX2DrawIndexedEx", {4, 6, type, INDICES, 0, 1});
                            record("GX2CopyColorBufferToScanBuffer", {0x2800C000, 1});
                            gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
                            replayer.replay(gx2Stream(), &cpu->m_memory);
                            fallback.replay(gx2Stream(), &cpu->m_memory);
                            const bool validView = layer.count && layer.first < 3 && layer.count <= 3 - layer.first;
                            validArrayDraws += validView;
                            EXPECT_EQ(backend->calls, 4u + validArrayDraws);
                            EXPECT_EQ(fallback.framebuffer(), replayer.framebuffer());
                            if (nativeBackend) {
                                native.replay(gx2Stream(), &cpu->m_memory);
                                EXPECT_EQ(nativeBackend->completedDraws(), 5u + validArrayDraws) << nativeBackend->lastError();
                                EXPECT_EQ(native.framebuffer(), replayer.framebuffer());
                            }
                            const std::array<std::array<std::uint8_t, 4>, 3> layerColors{{{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}}};
                            EXPECT_EQ(pixel(1, 1), layer.expected == 3 ? border : layerColors[layer.expected]);
                        }
                        // A patterned macro-tiled layer catches missing slice bank rotation.
                        surface(0x2800A000, 0x28050000, 3 * 2048, 32, 16, 32, 4);
                        cpu->m_memory.write<std::uint32_t>(0x2800A000, 5);
                        cpu->m_memory.write<std::uint32_t>(0x2800A00C, 3);
                        cpu->m_memory.write<std::uint32_t>(0x2800A034, 0x300);
                        cpu->m_memory.write<std::uint32_t>(0x2800A07C, 0);
                        cpu->m_memory.write<std::uint32_t>(0x2800A080, 3);
                        for (unsigned layer = 0; layer < 3; ++layer)
                            for (unsigned y = 0; y < 16; ++y)
                                for (unsigned x = 0; x < 32; ++x) {
                                    const auto off = layer * 2048 + tiledElementOffset(x, y, 32, 32, 4, ((3 + layer * 2) & 7) << 8);
                                    cpu->m_memory.write<std::uint32_t>(0x28050000 + off, (x << 24) | (y << 16) | ((40 * layer) << 8) | 255);
                                }
                        for (unsigned v = 0; v < 4; ++v)
                            cpu->m_memory.write<std::uint32_t>(VERTS + v * 32 + 24, std::bit_cast<std::uint32_t>(vertices[v][6]));
                        // Shader programs are cached by header identity; bind a distinct constant-layer shader.
                        constexpr unsigned ARRAY_PS = 0x2800D000, ARRAY_PSP = 0x2800E000;
                        for (unsigned i = 0; i < 0x200; i += 4)
                            cpu->m_memory.write<std::uint32_t>(ARRAY_PS + i, 0);
                        cpu->m_memory.write<std::uint32_t>(ARRAY_PS + 0x10, 1);
                        cpu->m_memory.write<std::uint32_t>(ARRAY_PS + 0x14, 7);
                        auto arrayPs = ps;
                        arrayPs[6] |= 5u << 26; // TEX Z selector: constant 1
                        shader(ARRAY_PS, 0xA4, ARRAY_PSP, arrayPs);
                        gx2Stream().clear();
                        record("GX2SetPixelShader", {ARRAY_PS});
                        record("GX2SetPixelTexture", {0x2800A000, 3});
                        record("GX2DrawIndexedEx", {4, 6, type, INDICES, 0, 1});
                        record("GX2CopyColorBufferToScanBuffer", {0x2800C000, 1});
                        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
                        replayer.replay(gx2Stream(), &cpu->m_memory);
                        EXPECT_EQ(pixel(1, 1), (std::array<std::uint8_t, 4>{6, 3, 40, 255}));
                        EXPECT_EQ(pixel(6, 6), (std::array<std::uint8_t, 4>{26, 13, 40, 255}));
                        if (nativeBackend) {
                            native.replay(gx2Stream(), &cpu->m_memory);
                            EXPECT_EQ(native.framebuffer(), replayer.framebuffer());
                            EXPECT_EQ(nativeBackend->completedDraws(), 6u + validArrayDraws) << nativeBackend->lastError();
                        }
                        surface(0x2800A000, 0x28050000, 24, 4, 4, 1, 16);
                        cpu->m_memory.write<std::uint32_t>(0x2800A000, 5);
                        cpu->m_memory.write<std::uint32_t>(0x2800A00C, 3);
                        cpu->m_memory.write<std::uint32_t>(0x2800A014, 0x34);
                        cpu->m_memory.write<std::uint32_t>(0x2800A080, 1);
                        cpu->m_memory.write<std::uint32_t>(0x2800A084, 0x05050500);
                        for (unsigned layer = 0; layer < 3; ++layer)
                            for (unsigned byte = 0; byte < 8; ++byte)
                                cpu->m_memory.write<std::uint8_t>(0x28050000 + layer * 8 + byte, byte < 2 ? 40 + layer * 80 : 0);
                        for (unsigned layer = 0; layer < 4; ++layer) {
                            cpu->m_memory.write<std::uint32_t>(0x2800A07C, layer % 3);
                            // Last case must reject a wrapping allocation before accessing guest memory.
                            cpu->m_memory.write<std::uint32_t>(0x2800A024, layer == 3 ? 0xFFFFFFF0 : 0x28050000);
                            gx2Stream().clear();
                            record("GX2SetPixelTexture", {0x2800A000, 3});
                            record("GX2DrawIndexedEx", {4, 6, type, INDICES, 0, 1});
                            record("GX2CopyColorBufferToScanBuffer", {0x2800C000, 1});
                            gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
                            replayer.replay(gx2Stream(), &cpu->m_memory);
                            EXPECT_EQ(pixel(1, 1), layer == 3 ? border : (std::array<std::uint8_t, 4>{255, 255, 255, std::uint8_t(40 + layer * 80)}));
                            if (nativeBackend) {
                                native.replay(gx2Stream(), &cpu->m_memory);
                                EXPECT_EQ(native.framebuffer(), replayer.framebuffer());
                                EXPECT_EQ(nativeBackend->completedDraws(), 6u + validArrayDraws + std::min(layer + 1, 3u))
                                        << nativeBackend->lastError();
                            }
                        }
                        // Rebind an unchanged view after guest writes: decoded array caches
                        // must compare source bytes, not trust address/shape identity alone.
                        cpu->m_memory.write<std::uint32_t>(0x2800A024, 0x28050000);
                        cpu->m_memory.write<std::uint8_t>(0x28050000, 199);
                        cpu->m_memory.write<std::uint8_t>(0x28050001, 199);
                        gx2Stream().clear();
                        record("GX2SetPixelTexture", {0x2800A000, 3});
                        record("GX2DrawIndexedEx", {4, 6, type, INDICES, 0, 1});
                        record("GX2CopyColorBufferToScanBuffer", {0x2800C000, 1});
                        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
                        replayer.replay(gx2Stream(), &cpu->m_memory);
                        EXPECT_EQ(pixel(1, 1), (std::array<std::uint8_t, 4>{255, 255, 255, 199}));
                        if (nativeBackend) {
                            native.replay(gx2Stream(), &cpu->m_memory);
                            EXPECT_EQ(native.framebuffer(), replayer.framebuffer());
                            EXPECT_EQ(nativeBackend->completedDraws(), 10u + validArrayDraws) << nativeBackend->lastError();
                        }
                    }
                }
}

TEST_F(Gx2CaptureTest, DepthClearsExportsOcclusionAndSamplingMatchNative)
{
    using namespace Core::Gfx;
    constexpr unsigned colorHeader = 0x28009000, depthHeader = 0x2800A000, colorImage = 0x28040000, depthImage = 0x28050000;
    constexpr unsigned vsHeader = 0x28001000, psColorHeader = 0x28002000, psDepthHeader = 0x28003000, psSampleHeader = 0x28006000;
    constexpr unsigned vertices = 0x28010000;
    const std::vector<std::uint32_t> vs{60u | (1u << 13) | (1u << 15), (0x27u << 23) | 0x688u, (2u << 13) | (2u << 15),
                                        (0x28u << 23) | (1u << 21) | 0x688u};
    const std::vector<std::uint32_t> colorPs{0, (0x28u << 23) | (1u << 21) | 0x688u};
    const std::vector<std::uint32_t> depthPs{61, (0x28u << 23) | (1u << 21) | 0xFF8u};
    const std::vector<std::uint32_t> samplePs{2, 1u << 23, 0, (0x28u << 23) | (1u << 21) | 0x688u, 0x10u, 0x30000000u | (0x688u << 9), 1u << 23, 0};
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        for (unsigned off = 0; off < 0x200; off += 4)
            cpu->m_memory.write<std::uint32_t>(header + off, 0);
        cpu->m_memory.write<std::uint32_t>(header + offset, words.size() * 4);
        cpu->m_memory.write<std::uint32_t>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<std::uint32_t>(ptr + i * 4, std::byteswap(words[i]));
    };
    shader(vsHeader, 0xD0, 0x28007000, vs);
    shader(psColorHeader, 0xA4, 0x28008000, colorPs);
    shader(psDepthHeader, 0xA4, 0x2800B000, depthPs);
    shader(psSampleHeader, 0xA4, 0x2800C000, samplePs);
    for (unsigned header: {psColorHeader, psDepthHeader, psSampleHeader})
        cpu->m_memory.write<std::uint32_t>(header + 0x10, 1);
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const auto mesh = [&](float z, const std::array<float, 4> &value) {
        const float positions[6][2] = {{-1, 1}, {1, 1}, {-1, -1}, {1, 1}, {1, -1}, {-1, -1}};
        for (unsigned v = 0; v < 6; ++v) {
            const std::array<float, 8> data{positions[v][0], positions[v][1], z, 1, value[0], value[1], value[2], value[3]};
            for (unsigned c = 0; c < 8; ++c)
                cpu->m_memory.write<std::uint32_t>(vertices + v * 32 + c * 4, std::bit_cast<std::uint32_t>(data[c]));
        }
    };
    for (const auto config:
         {std::array{0x80Eu, 0u}, std::array{5u, 0u}, std::array{0x80Eu, 4u}, std::array{5u, 4u}, std::array{0x11u, 0u}, std::array{0x11u, 4u}}) {
        const auto format = config[0];
        const auto tile = config[1];
        SCOPED_TRACE(tile);
        SCOPED_TRACE(format);
        gx2Stream().clear();
        surface(colorHeader, colorImage, 256, 8, 8, 8, 1);
        surface(depthHeader, depthImage, 10 * 8 * (format == 5 ? 2 : 4), 8, 8, 10, 0);
        cpu->m_memory.write<std::uint32_t>(depthHeader + 0x14, format);
        if (tile) {
            cpu->m_memory.write<unsigned>(depthHeader + 0x30, tile);
            cpu->m_memory.write<unsigned>(depthHeader + 0x1C, 5);
            record("GX2CalcSurfaceSizeAndAlignment", {depthHeader});
        }
        cpu->m_memory.write<std::uint32_t>(depthHeader + 0x80, 1);
        cpu->m_memory.write<std::uint32_t>(depthHeader + 0x84, 0x00040505); // depth,0,1,1
        for (auto &f: cpu->m_fpr)
            f = 0;
        cpu->m_fpr[4] = 1;
        cpu->m_fpr[5] = 1;
        record("GX2ClearBuffersEx", {colorHeader, depthHeader, 0, 1});
        record("GX2SetColorBuffer", {colorHeader, 0});
        record("GX2SetDepthBuffer", {depthHeader});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[5] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
        cpu->m_fpr[6] = 1;
        record("GX2SetViewport", {});
        record("GX2SetScissor", {0, 0, 8, 8});
        Gx2Command fetch{Gx2Cmd::SetFetchShader};
        fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
        gx2Stream().push(fetch);
        record("GX2SetVertexShader", {vsHeader});
        record("GX2SetAttribBuffer", {0, 6 * 32, 32, vertices});
        record("GX2SetDepthOnlyControl", {1, 1, 1});
        record("GX2SetPixelShader", {psDepthHeader});
        record("GX2DrawEx", {4, 6, 0, 1});
        mesh(0, {.25f, 0, 0, 1});
        Gx2Replayer reference, native;
        std::shared_ptr<VulkanRasterBackend> backend;
        if (std::getenv("WEMU_TEST_VULKAN") && SpirvCompiler::available()) {
            backend = std::make_shared<VulkanRasterBackend>(true, true);
            native.setRasterBackend(backend);
            native.setNativeVerificationInterval(1);
        }
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        if (backend)
            EXPECT_EQ(backend->completedDraws(), 1u) << backend->lastError();
        if (format == 0x80Eu) {
            // Equal-depth fractional geometry must remain occluded by LESS.
            // Independently rounded weights previously made a constant .25
            // plane drift below the stored value in isolated pixels.
            gx2Stream().clear();
            record("GX2SetPixelShader", {psColorHeader});
            record("GX2DrawEx", {4, 6, 0, 1});
            record("GX2CopyColorBufferToScanBuffer", {colorHeader, 1});
            gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
            mesh(-.5f, {1, 0, 0, 1});
            for (unsigned v = 0; v < 6; ++v) {
                const float x = v == 1 || v == 3 || v == 4 ? .88711f : -.84383f;
                const float y = v == 0 || v == 1 || v == 3 ? .67123f : -.95371f;
                cpu->m_memory.write<std::uint32_t>(vertices + v * 32, std::bit_cast<std::uint32_t>(x));
                cpu->m_memory.write<std::uint32_t>(vertices + v * 32 + 4, std::bit_cast<std::uint32_t>(y));
            }
            reference.replay(gx2Stream(), &cpu->m_memory);
            native.replay(gx2Stream(), &cpu->m_memory);
            for (std::size_t i = 0; i < reference.framebuffer().size(); i += 4)
                EXPECT_EQ(reference.framebuffer()[i], 0);
            EXPECT_EQ(native.framebuffer(), reference.framebuffer());
        }
        // A stencil-only clear leaves depth .25; z=.5 is occluded.
        gx2Stream().clear();
        cpu->m_fpr[1] = 1;
        record("GX2ClearDepthStencilEx", {depthHeader, 0, 2});
        record("GX2SetPixelShader", {psColorHeader});
        record("GX2DrawEx", {4, 6, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {colorHeader, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        mesh(0, {1, 0, 0, 1});
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        EXPECT_EQ(reference.framebuffer()[0], 0);
        EXPECT_EQ(native.framebuffer(), reference.framebuffer());
        // Depth clear makes the same triangle visible.
        gx2Stream().mutableCommands()[0].gpr[2] = 1;
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        EXPECT_EQ(reference.framebuffer()[0], 255);
        EXPECT_EQ(native.framebuffer(), reference.framebuffer());
        // A near triangle updates the depth surface; a later sampler sees it.
        gx2Stream().clear();
        record("GX2SetPixelShader", {psColorHeader});
        record("GX2DrawEx", {4, 6, 0, 1});
        mesh(-.75f, {1, 0, 0, 1});
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        gx2Stream().clear();
        record("GX2SetDepthOnlyControl", {0, 0, 1});
        record("GX2SetPixelShader", {psSampleHeader});
        cpu->m_memory.write<std::uint32_t>(depthHeader + 0xC, 0); // 2D texture views may leave the unused depth field zero.
        record("GX2SetPixelTexture", {depthHeader, 0});
        record("GX2DrawEx", {4, 6, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {colorHeader, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        mesh(0, {.5f, .5f, 0, 1});
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        EXPECT_EQ(reference.framebuffer()[0], 32);
        EXPECT_EQ(reference.framebuffer()[1], 0);
        EXPECT_EQ(native.framebuffer(), reference.framebuffer());
        if (format == 0x11u) {
            const auto control = [&](unsigned compare, unsigned operation, unsigned depthCompare = 7) {
                const unsigned word = 1u | (1u << 1) | (depthCompare << 4) | (1u << 7) | (compare << 8) | (operation << 11) | (operation << 14) |
                                      (operation << 17) | (compare << 20) | (operation << 23) | (operation << 26) | (operation << 29);
                cpu->m_memory.write<unsigned>(0x2800D000, word);
                record("GX2SetDepthStencilControlReg", {0x2800D000});
            };
            const auto replay = [&] {
                record("GX2CopyColorBufferToScanBuffer", {colorHeader, 1});
                gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
                reference.replay(gx2Stream(), &cpu->m_memory);
                native.replay(gx2Stream(), &cpu->m_memory);
                EXPECT_EQ(native.framebuffer(), reference.framebuffer());
            };
            gx2Stream().clear();
            for (unsigned c = 1; c <= 4; ++c)
                cpu->m_fpr[c] = c == 4 ? 1 : 0;
            record("GX2ClearColor", {colorHeader});
            cpu->m_fpr[1] = 1;
            record("GX2ClearDepthStencilEx", {depthHeader, 0, 3});
            record("GX2SetScissor", {0, 0, 4, 8});
            record("GX2SetColorControl", {0xCC, 0, 0, 0});
            record("GX2SetStencilMask", {255, 255, 1, 255, 255, 1});
            control(7, 2); // ALWAYS/REPLACE, writing stencil without color or depth
            record("GX2SetPixelShader", {psColorHeader});
            record("GX2DrawEx", {4, 6, 0, 1});
            mesh(0, {0, 1, 0, 1});
            const auto beforeStencil = backend ? backend->completedDraws() : 0;
            replay();
            gx2Stream().clear();
            record("GX2SetColorControl", {0xCC, 0, 0, 1});
            record("GX2SetScissor", {0, 0, 8, 8});
            control(2, 0); // EQUAL/KEEP, color only on the written half
            record("GX2DrawEx", {4, 6, 0, 1});
            replay();
            for (unsigned y = 0; y < 8; ++y)
                for (unsigned x = 0; x < 8; ++x)
                    EXPECT_EQ(reference.framebuffer()[scanOffset(x, y, 8, 8) + 1], x < 4 ? 255 : 0);
            gx2Stream().clear();
            record("GX2SetColorControl", {0xCC, 0, 0, 0});
            record("GX2SetStencilMask", {255, 0, 9, 255, 0, 9});
            control(7, 2); // zero write mask preserves the stored stencil
            record("GX2DrawEx", {4, 6, 0, 1});
            replay();
            gx2Stream().clear();
            record("GX2SetColorControl", {0xCC, 0, 0, 1});
            record("GX2SetStencilMask", {255, 255, 0, 255, 255, 0});
            control(2, 0);
            record("GX2DrawEx", {4, 6, 0, 1});
            mesh(0, {0, 0, 1, 1});
            replay();
            for (unsigned y = 0; y < 8; ++y)
                for (unsigned x = 0; x < 8; ++x) {
                    const auto pixel = scanOffset(x, y, 8, 8);
                    EXPECT_EQ(reference.framebuffer()[pixel + 1], x < 4 ? 255 : 0);
                    EXPECT_EQ(reference.framebuffer()[pixel + 2], x < 4 ? 0 : 255);
                }
            if (backend && std::getenv("WEMU_NATIVE_DEFER_READBACK"))
                EXPECT_EQ(backend->completedDraws(), beforeStencil + 4) << backend->lastError();
            // Check all operations through stencil-fail, depth-fail and pass,
            // including clamp/wrap boundaries, against fixed expected bytes.
            for (const auto values:
                 {std::array{0u, 5u, 9u, 5u}, std::array{1u, 5u, 9u, 0u}, std::array{2u, 5u, 9u, 9u}, std::array{3u, 255u, 9u, 255u},
                  std::array{3u, 5u, 9u, 6u}, std::array{4u, 0u, 9u, 0u}, std::array{4u, 5u, 9u, 4u}, std::array{5u, 0xAAu, 9u, 0x55u},
                  std::array{6u, 255u, 9u, 0u}, std::array{7u, 0u, 9u, 255u}})
                for (unsigned outcome = 0; outcome < 3; ++outcome) {
                    SCOPED_TRACE(::testing::PrintToString(values));
                    SCOPED_TRACE(outcome);
                    gx2Stream().clear();
                    cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[3] = 0;
                    cpu->m_fpr[4] = 1;
                    record("GX2ClearColor", {colorHeader});
                    record("GX2ClearDepthStencilEx", {depthHeader, values[1], 2});
                    record("GX2SetColorControl", {0xCC, 0, 0, 0});
                    record("GX2SetStencilMask", {255, 255, values[2], 255, 255, values[2]});
                    control(outcome == 0 ? 0 : 7, values[0], outcome == 1 ? 0 : 7);
                    record("GX2DrawEx", {4, 6, 0, 1});
                    replay();
                    gx2Stream().clear();
                    record("GX2SetColorControl", {0xCC, 0, 0, 1});
                    record("GX2SetStencilMask", {255, 255, values[3], 255, 255, values[3]});
                    control(2, 0);
                    record("GX2DrawEx", {4, 6, 0, 1});
                    mesh(0, {1, 1, 1, 1});
                    replay();
                    for (unsigned y = 0; y < 8; ++y)
                        for (unsigned x = 0; x < 8; ++x)
                            EXPECT_EQ(reference.framebuffer()[scanOffset(x, y, 8, 8)], 255);
                }
        }
        if (backend)
            EXPECT_EQ(native.differingNativeDraws(), 0u);
    }
}

TEST_F(Gx2CaptureTest, EarlyDepthRejectsPointsAndTrianglesButPreservesDepthExports)
{
    using namespace Core::Gfx;
    constexpr unsigned color = 0x28001000, depth = 0x28002000, vs = 0x28003000, ps = 0x28004000, depthPs = 0x28005000;
    constexpr unsigned vertices = 0x28010000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const auto shader = [&](unsigned header, unsigned offset, unsigned pointer, const std::vector<unsigned> &words) {
        for (unsigned i = 0; i < 0x200; i += 4)
            cpu->m_memory.write<unsigned>(header + i, 0);
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    };
    shader(vs, 0xD0, 0x28006000,
           {60u | (1u << 13) | (1u << 15), (Latte::CF_EXP << 23) | 0x688u, (2u << 13) | (2u << 15),
            (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u});
    shader(ps, 0xA4, 0x28007000, {0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u});
    shader(depthPs, 0xA4, 0x28008000, {61, (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0xFF8u});
    for (unsigned mode: {1u, 4u}) {
        SCOPED_TRACE(mode);
        const unsigned count = mode == 1 ? 1 : 6;
        const auto mesh = [&](float z) {
            const std::array<std::array<float, 2>, 6> xy{{{-1, 1}, {1, 1}, {-1, -1}, {1, 1}, {1, -1}, {-1, -1}}};
            for (unsigned v = 0; v < count; ++v) {
                const std::array<float, 8> data{mode == 1 ? .25f : xy[v][0], mode == 1 ? -.25f : xy[v][1], z, 1, .125f, 0, 0, 1};
                for (unsigned c = 0; c < data.size(); ++c)
                    cpu->m_memory.write<unsigned>(vertices + v * 32 + c * 4, std::bit_cast<unsigned>(data[c]));
            }
        };
        gx2Stream().clear();
        surface(color, 0x28040000, 64, 4, 4, 4, 1);
        surface(depth, 0x28050000, 64, 4, 4, 4, 0);
        cpu->m_memory.write<unsigned>(depth + 0x14, 0x80E);
        for (unsigned c = 1; c <= 4; ++c)
            cpu->m_fpr[c] = 0;
        record("GX2ClearColor", {color});
        cpu->m_fpr[1] = .25;
        record("GX2ClearDepthStencilEx", {depth, 0, 1});
        record("GX2SetColorBuffer", {color, 0});
        record("GX2SetDepthBuffer", {depth});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        record("GX2SetDepthOnlyControl", {1, 1, 1});
        cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 4;
        cpu->m_fpr[5] = 0;
        cpu->m_fpr[6] = 1;
        record("GX2SetViewport", {});
        record("GX2SetScissor", {0, 0, 4, 4});
        Gx2Command fetch{Gx2Cmd::SetFetchShader};
        fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
        gx2Stream().push(fetch);
        record("GX2SetVertexShader", {vs});
        record("GX2SetPixelShader", {ps});
        record("GX2SetAttribBuffer", {0, count * 32, 32, vertices});
        record("GX2DrawEx", {mode, count, 0, 1});
        mesh(.5f); // Window depth .75 fails LESS against .25.
        Gx2Replayer reference, native;
        std::shared_ptr<VulkanRasterBackend> backend;
        if (std::getenv("WEMU_TEST_VULKAN")) {
            backend = std::make_shared<VulkanRasterBackend>(true, true);
            native.setRasterBackend(backend);
            native.setNativeVerificationInterval(1);
        }
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        EXPECT_EQ(reference.earlyDepthRejectedFragments(), mode == 1 ? 1u : 0u);
        EXPECT_EQ(reference.earlyDepthRejectedTriangles(), mode == 1 ? 0u : 2u);
        // Disabled color makes a proven unconditional color-only shader dead.
        // Even its otherwise unsupported cube texture must not prevent the GPU
        // from rendering the original geometry and writing geometric depth.
        gx2Stream().clear();
        shader(0x2800A000, 0xA4, 0x2800C000,
               {2, (1u << 23) | (1u << 10), 0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | (7u << 17) | 0x688u, 0x0E, 0x001FFE00, 0x6DB00000, 0, 0x11,
                0x30000000u | (1u << 12) | (2u << 15) | (3u << 18), 1u << 23, 0});
        surface(0x2800B000, 0x28060000, 6 * 4 * 4 * 4, 4, 4, 4, 1);
        cpu->m_memory.write<unsigned>(0x2800B000, 3);
        cpu->m_memory.write<unsigned>(0x2800B000 + 0xC, 6);
        record("GX2SetPixelTexture", {0x2800B000, 0});
        record("GX2SetPixelShader", {0x2800A000});
        // Even with color enabled, readonly unsupported sampling cannot alter
        // depth or coverage. Reject hidden fragments before legacy sampling.
        record("GX2DrawEx", {mode, count, 0, 1});
        const auto rejectedFragments = reference.earlyDepthRejectedFragments();
        const auto rejectedTriangles = reference.earlyDepthRejectedTriangles();
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        EXPECT_EQ(reference.earlyDepthRejectedFragments() - rejectedFragments, mode == 1 ? 1u : 0u);
        EXPECT_EQ(reference.earlyDepthRejectedTriangles() - rejectedTriangles, mode == 1 ? 0u : 2u);
        gx2Stream().clear();
        if (mode == 1)
            record("GX2SetColorControl", {0xCC, 0, 0, 0});
        else
            record("GX2SetTargetChannelMasks", {0, 0, 0, 0, 0, 0, 0, 0});
        record("GX2DrawEx", {mode, count, 0, 1});
        mesh(-.75f);
        const auto beforeDepthOnly = backend ? backend->completedDraws() : 0;
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        if (backend)
            EXPECT_EQ(backend->completedDraws(), beforeDepthOnly + 1) << backend->lastError();
        // A masked color export can discard and must still execute with color
        // writes disabled. Incorrect elimination would overwrite depth .125.
        gx2Stream().clear();
        shader(0x2800D000, 0xA4, 0x2800E000,
               {4, 9u << 26, 0, (Latte::CF_EXP << 23) | 0x688u, 0, (0x0Eu << 23) | 1, 0, 1u << 21, 0x80000000u | Latte::SRC_0 | (Latte::SRC_1 << 13),
                (Latte::OP2_PRED_SETGT << 7) | 12u});
        record("GX2SetPixelShader", {0x2800D000});
        record("GX2DrawEx", {mode, count, 0, 1});
        mesh(-.875f);
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        gx2Stream().clear();
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        record("GX2SetTargetChannelMasks", {15, 0, 0, 0, 0, 0, 0, 0});
        record("GX2SetPixelShader", {ps});
        record("GX2SetDepthOnlyControl", {1, 0, 2});
        record("GX2DrawEx", {mode, count, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {color, 1});
        mesh(-.75f);
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        const auto depthOnlyCenter = scanOffset(2, 2, 4, 4);
        EXPECT_EQ(reference.framebuffer()[depthOnlyCenter], 32u);
        EXPECT_EQ(native.framebuffer(), reference.framebuffer());
        gx2Stream().clear();
        cpu->m_fpr[1] = .25;
        record("GX2ClearDepthStencilEx", {depth, 0, 1});
        record("GX2SetDepthOnlyControl", {1, 1, 1});
        record("GX2SetColorControl", {0xCC, 0, 0, 0});
        record("GX2SetPixelShader", {depthPs});
        record("GX2DrawEx", {mode, count, 0, 1});
        mesh(.5f);
        const auto beforeDepthExport = reference.earlyDepthRejectedFragments();
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory); // Exported .125 passes despite geometric .75.
        EXPECT_EQ(reference.earlyDepthRejectedFragments(), beforeDepthExport);
        gx2Stream().clear();
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        record("GX2SetPixelShader", {ps});
        record("GX2SetDepthOnlyControl", {1, 0, 2});
        record("GX2DrawEx", {mode, count, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {color, 1});
        mesh(-.75f); // Window .125 equals the previous shader's depth export.
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        const auto center = scanOffset(2, 2, 4, 4);
        EXPECT_EQ(reference.framebuffer()[center], 32u);
        EXPECT_EQ(reference.framebuffer()[center + 3], 255u);
        if (mode == 4) {
            // NOTEQUAL can change the stored range in either direction. A later
            // triangle must see bounds expanded by the first triangle's writes.
            gx2Stream().clear();
            cpu->m_fpr[1] = .5;
            record("GX2ClearDepthStencilEx", {depth, 0, 1});
            record("GX2SetDepthOnlyControl", {1, 1, 5});
            record("GX2DrawEx", {4, 6, 0, 1});
            record("GX2CopyColorBufferToScanBuffer", {color, 1});
            const std::array<std::array<float, 2>, 3> xy{{{-1, 1}, {3, 1}, {-1, -3}}};
            for (unsigned v = 0; v < 6; ++v) {
                const std::array<float, 8> data{xy[v % 3][0], xy[v % 3][1], v < 3 ? -.5f : 0.f, 1, v < 3 ? 1.f : 0.f, v < 3 ? 0.f : 1.f, 0, 1};
                for (unsigned c = 0; c < data.size(); ++c)
                    cpu->m_memory.write<unsigned>(vertices + v * 32 + c * 4, std::bit_cast<unsigned>(data[c]));
            }
            reference.replay(gx2Stream(), &cpu->m_memory);
            native.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ(reference.framebuffer()[center], 0u);
            EXPECT_EQ(reference.framebuffer()[center + 1], 255u);
            EXPECT_EQ(native.framebuffer(), reference.framebuffer());
            // A depth-only shader covers the selected array layer even outside
            // an unrelated smaller color attachment. Descriptors are snapshots.
            gx2Stream().clear();
            surface(color, 0x28040000, 16, 2, 2, 2, 1);
            surface(depth, 0x28050000, 128, 4, 4, 4, 0);
            cpu->m_memory.write<unsigned>(depth, 5);
            cpu->m_memory.write<unsigned>(depth + 0xC, 2);
            cpu->m_memory.write<unsigned>(depth + 0x14, 0x80E);
            cpu->m_memory.write<unsigned>(depth + 0x78, 0);
            cpu->m_memory.write<unsigned>(depth + 0x7C, 1);
            cpu->m_fpr[1] = .75;
            record("GX2ClearDepthStencilEx", {depth, 0, 1});
            cpu->m_memory.write<unsigned>(depth + 0x78, 1);
            cpu->m_fpr[1] = .25;
            record("GX2ClearDepthStencilEx", {depth, 0, 1});
            record("GX2SetDepthBuffer", {depth});
            record("GX2SetColorBuffer", {color, 0});
            record("GX2SetDepthOnlyControl", {1, 1, 1});
            record("GX2SetPixelShader", {depthPs});
            record("GX2DrawEx", {4, 6, 0, 1});
            cpu->m_memory.write<unsigned>(depth + 0x78, 0); // Reuse the descriptor before replay.
            mesh(.5f);
            reference.replay(gx2Stream(), &cpu->m_memory);
            native.replay(gx2Stream(), &cpu->m_memory);
            gx2Stream().clear();
            surface(color, 0x28040000, 64, 4, 4, 4, 1);
            record("GX2SetColorBuffer", {color, 0});
            record("GX2SetPixelShader", {ps});
            record("GX2SetDepthOnlyControl", {1, 0, 2});
            record("GX2DrawEx", {4, 6, 0, 1});
            record("GX2CopyColorBufferToScanBuffer", {color, 1});
            mesh(-.75f);
            reference.replay(gx2Stream(), &cpu->m_memory);
            native.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ(reference.framebuffer()[center], 32u);
            EXPECT_EQ(reference.framebuffer()[center + 1], 0u);
            EXPECT_EQ(native.framebuffer(), reference.framebuffer());
            gx2Stream().clear();
            record("GX2SetDepthBuffer", {depth}); // Layer zero still holds .75.
            record("GX2DrawEx", {4, 6, 0, 1});
            record("GX2CopyColorBufferToScanBuffer", {color, 1});
            mesh(.5f);
            for (unsigned v = 0; v < 6; ++v) {
                cpu->m_memory.write<unsigned>(vertices + v * 32 + 16, 0);
                cpu->m_memory.write<unsigned>(vertices + v * 32 + 20, std::bit_cast<unsigned>(1.f));
            }
            reference.replay(gx2Stream(), &cpu->m_memory);
            native.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ(reference.framebuffer()[center], 0u);
            EXPECT_EQ(reference.framebuffer()[center + 1], 255u);
            EXPECT_EQ(native.framebuffer(), reference.framebuffer());
        }
    }
}

TEST_F(Gx2CaptureTest, AlphaTestedDepthOnlyPassesWriteDepthOnlyWhereTheTestPasses)
{
    // Cut-out depth pre-passes (MK8's baby eye quads) disable color writes and rely on the alpha
    // test to shape their depth. A color-only shader is dead without color writes, but its
    // exported alpha still decides which pixels write depth.
    using namespace Core::Gfx;
    constexpr unsigned colorHeader = 0x28009000, depthHeader = 0x2800A000, colorImage = 0x28040000, depthImage = 0x28050000;
    constexpr unsigned vsHeader = 0x28001000, psHeader = 0x28002000, vertices = 0x28010000;
    const std::vector<std::uint32_t> vs{60u | (1u << 13) | (1u << 15), (0x27u << 23) | 0x688u, (2u << 13) | (2u << 15),
                                        (0x28u << 23) | (1u << 21) | 0x688u};
    const std::vector<std::uint32_t> ps{0, (0x28u << 23) | (1u << 21) | 0x688u}; // exports the interpolated color
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        for (unsigned off = 0; off < 0x200; off += 4)
            cpu->m_memory.write<std::uint32_t>(header + off, 0);
        cpu->m_memory.write<std::uint32_t>(header + offset, words.size() * 4);
        cpu->m_memory.write<std::uint32_t>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<std::uint32_t>(ptr + i * 4, std::byteswap(words[i]));
    };
    shader(vsHeader, 0xD0, 0x28007000, vs);
    shader(psHeader, 0xA4, 0x28008000, ps);
    cpu->m_memory.write<std::uint32_t>(psHeader + 0x10, 1);
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const auto mesh = [&](unsigned base, float z, const std::array<float, 4> &value) {
        const float positions[6][2] = {{-1, 1}, {1, 1}, {-1, -1}, {1, 1}, {1, -1}, {-1, -1}};
        for (unsigned v = 0; v < 6; ++v) {
            const std::array<float, 8> data{positions[v][0], positions[v][1], z, 1, value[0], value[1], value[2], value[3]};
            for (unsigned c = 0; c < 8; ++c)
                cpu->m_memory.write<std::uint32_t>(base + v * 32 + c * 4, std::bit_cast<std::uint32_t>(data[c]));
        }
    };
    for (const bool alphaTest: {true, false}) {
        SCOPED_TRACE(alphaTest);
        gx2Stream().clear();
        surface(colorHeader, colorImage, 256, 8, 8, 8, 1);
        surface(depthHeader, depthImage, 10 * 8 * 4, 8, 8, 10, 0);
        cpu->m_memory.write<std::uint32_t>(depthHeader + 0x14, 0x80E);
        for (auto &f: cpu->m_fpr)
            f = 0;
        cpu->m_fpr[4] = 1;
        cpu->m_fpr[5] = 1;
        record("GX2ClearBuffersEx", {colorHeader, depthHeader, 0, 1});
        record("GX2SetColorBuffer", {colorHeader, 0});
        record("GX2SetDepthBuffer", {depthHeader});
        cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[5] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
        cpu->m_fpr[6] = 1;
        record("GX2SetViewport", {});
        record("GX2SetScissor", {0, 0, 8, 8});
        Gx2Command fetch{Gx2Cmd::SetFetchShader};
        fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
        gx2Stream().push(fetch);
        record("GX2SetVertexShader", {vsHeader});
        record("GX2SetPixelShader", {psHeader});
        record("GX2SetDepthOnlyControl", {1, 1, 1}); // LESS, write
        // Depth-only pre-pass at window depth .5 exporting alpha 0.
        record("GX2SetColorControl", {0xCC, 0, 0, 0});
        cpu->m_fpr[1] = .5;
        record("GX2SetAlphaTest", {alphaTest ? 1u : 0u, 4}); // GREATER .5
        record("GX2SetAttribBuffer", {0, 6 * 32, 32, vertices});
        record("GX2DrawEx", {4, 6, 0, 1});
        // Visible red quad behind it, at window depth .75.
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        record("GX2SetAlphaTest", {0, 7});
        record("GX2SetAttribBuffer", {0, 6 * 32, 32, vertices + 0x200});
        record("GX2DrawEx", {4, 6, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {colorHeader, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        mesh(vertices, 0, {0, 1, 0, 0});
        mesh(vertices + 0x200, .5f, {1, 0, 0, 1});
        Gx2Replayer reference, native;
        std::shared_ptr<VulkanRasterBackend> backend;
        if (std::getenv("WEMU_TEST_VULKAN") && SpirvCompiler::available()) {
            backend = std::make_shared<VulkanRasterBackend>(true, true);
            native.setRasterBackend(backend);
        }
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        const auto center = scanOffset(4, 4, 8, 8);
        ASSERT_GT(reference.framebuffer().size(), center + 3);
        // Failing pixels leave the cleared depth, so the red quad shows; without the test the
        // pre-pass occludes it.
        EXPECT_EQ(reference.framebuffer()[center], alphaTest ? 255u : 0u);
        EXPECT_EQ(native.framebuffer(), reference.framebuffer());
    }
}

TEST_F(Gx2CaptureTest, ColorExportsFillTheTargetsEnabledInTheShaderMask)
{
    // Latte hands the i-th color export to the i-th render target with a non-zero CB_SHADER_MASK
    // nibble. MK8's G-buffer shaders export one color with the mask 0xF0: it is the normal written
    // to target 1, while target 0 stays bound with its channels masked.
    using namespace Core::Gfx;
    constexpr unsigned firstHeader = 0x28009000, secondHeader = 0x2800A000, firstImage = 0x28040000, secondImage = 0x28050000;
    constexpr unsigned vsHeader = 0x28001000, psHeader = 0x28002000, vertices = 0x28010000;
    const std::vector<std::uint32_t> vs{60u | (1u << 13) | (1u << 15), (0x27u << 23) | 0x688u, (2u << 13) | (2u << 15),
                                        (0x28u << 23) | (1u << 21) | 0x688u};
    const std::vector<std::uint32_t> ps{0, (0x28u << 23) | (1u << 21) | 0x688u}; // exports the interpolated color
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        for (unsigned off = 0; off < 0x200; off += 4)
            cpu->m_memory.write<std::uint32_t>(header + off, 0);
        cpu->m_memory.write<std::uint32_t>(header + offset, words.size() * 4);
        cpu->m_memory.write<std::uint32_t>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<std::uint32_t>(ptr + i * 4, std::byteswap(words[i]));
    };
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const float positions[6][2] = {{-1, 1}, {1, 1}, {-1, -1}, {1, 1}, {1, -1}, {-1, -1}};
    for (unsigned v = 0; v < 6; ++v) {
        const std::array<float, 8> data{positions[v][0], positions[v][1], 0, 1, 0, 1, 0, 1};
        for (unsigned c = 0; c < 8; ++c)
            cpu->m_memory.write<std::uint32_t>(vertices + v * 32 + c * 4, std::bit_cast<std::uint32_t>(data[c]));
    }
    for (const unsigned shaderMask: {0xF0u, 0x0Fu}) {
        SCOPED_TRACE(shaderMask);
        gx2Stream().clear();
        shader(vsHeader, 0xD0, 0x28007000, vs);
        shader(psHeader, 0xA4, 0x28008000, ps);
        cpu->m_memory.write<std::uint32_t>(psHeader + 0x10, 1);
        cpu->m_memory.write<std::uint32_t>(psHeader + 0x94, shaderMask); // CB_SHADER_MASK
        surface(firstHeader, firstImage, 256, 8, 8, 8, 1);
        surface(secondHeader, secondImage, 256, 8, 8, 8, 1);
        for (auto &f: cpu->m_fpr)
            f = 0;
        cpu->m_fpr[4] = 1;
        record("GX2ClearColor", {firstHeader});
        record("GX2ClearColor", {secondHeader});
        record("GX2SetColorBuffer", {firstHeader, 0});
        record("GX2SetColorBuffer", {secondHeader, 1});
        cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[5] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
        cpu->m_fpr[6] = 1;
        record("GX2SetViewport", {});
        record("GX2SetScissor", {0, 0, 8, 8});
        Gx2Command fetch{Gx2Cmd::SetFetchShader};
        fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
        gx2Stream().push(fetch);
        record("GX2SetVertexShader", {vsHeader});
        record("GX2SetPixelShader", {psHeader});
        record("GX2SetDepthOnlyControl", {0, 0, 7});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        // Target 0 is masked: only the shader mask decides whether the export reaches target 1.
        record("GX2SetTargetChannelMasks", {0, 0xF, 0, 0, 0, 0, 0, 0});
        record("GX2SetAttribBuffer", {0, 6 * 32, 32, vertices});
        record("GX2DrawEx", {4, 6, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {secondHeader, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        Gx2Replayer reference, native;
        std::shared_ptr<VulkanRasterBackend> backend;
        if (std::getenv("WEMU_TEST_VULKAN") && SpirvCompiler::available()) {
            backend = std::make_shared<VulkanRasterBackend>(true, true);
            native.setRasterBackend(backend);
        }
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        const auto center = scanOffset(4, 4, 8, 8);
        ASSERT_GT(reference.framebuffer().size(), center + 3);
        // Green in target 1 only when the mask routes the single export there.
        EXPECT_EQ(reference.framebuffer()[center + 1], shaderMask == 0xF0 ? 255u : 0u);
        EXPECT_EQ(native.framebuffer(), reference.framebuffer());
    }
}

TEST_F(Gx2CaptureTest, DepthClearDescriptorsAndControlRegistersAreCapturedAtCallTime)
{
    using namespace Core::Gfx;
    constexpr unsigned color = 0x28001000, depth = 0x28002000, control = 0x28003000;
    surface(color, 0x28040000, 256, 8, 8, 8, 1);
    surface(depth, 0x28050000, 256, 8, 8, 8, 0);
    cpu->m_memory.write<std::uint32_t>(depth + 0x14, 0x80E);
    cpu->m_memory.write<unsigned>(depth + 0x74, 0);
    cpu->m_memory.write<unsigned>(depth + 0x78, 1);
    cpu->m_memory.write<unsigned>(depth + 0x7C, 1);
    cpu->m_gpr[3] = color;
    cpu->m_gpr[4] = depth;
    cpu->m_gpr[5] = 23;
    cpu->m_gpr[6] = 1;
    cpu->m_fpr[5] = .75;
    call("GX2ClearBuffersEx");
    ASSERT_EQ(gx2Stream().size(), 1u);
    const auto both = gx2Stream().commands()[0];
    ASSERT_EQ(both.payload.size(), 64u);
    EXPECT_EQ(both.payload[9], 0x28040000u);
    EXPECT_EQ(both.payload[41], 0x28050000u);
    EXPECT_EQ(both.payload[32 + 0x78 / 4], 1u);
    EXPECT_EQ(both.payload[32 + 0x7C / 4], 1u);
    EXPECT_DOUBLE_EQ(both.fpr[4], .75);
    EXPECT_EQ(both.gpr[2], 23u);
    EXPECT_EQ(both.gpr[3], 1u);
    cpu->m_gpr[3] = depth;
    cpu->m_gpr[4] = 0;
    cpu->m_gpr[5] = 1;
    cpu->m_fpr[1] = .25;
    call("GX2ClearDepthStencilEx");
    ASSERT_EQ(gx2Stream().commands()[1].payload.size(), 32u);
    cpu->m_memory.write<std::uint32_t>(depth + 0x24, 0);
    EXPECT_EQ(gx2Stream().commands()[1].payload[9], 0x28050000u);
    const unsigned word = (1u << 1) | (1u << 2) | (3u << 4);
    cpu->m_memory.write<std::uint32_t>(control, word);
    cpu->m_gpr[3] = control;
    call("GX2SetDepthStencilControlReg");
    cpu->m_memory.write<std::uint32_t>(control, 0);
    const auto state = gx2Stream().commands().back();
    EXPECT_EQ(state.type, Gx2Cmd::SetDepthStencilControl);
    EXPECT_EQ(state.gpr[0], 1u);
    EXPECT_EQ(state.gpr[1], 1u);
    EXPECT_EQ(state.gpr[2], 3u);
    EXPECT_EQ(state.gpr[3], 0u);
    EXPECT_EQ(state.payload, std::vector<std::uint32_t>{word});
}

TEST_F(Gx2CaptureTest, IndexedPointsPreserveHdrFloatTargetsThroughVertexTextureSampling)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000, INDEX = 0x28011000;
    constexpr unsigned HDR = 0x28009000, OUT = 0x2800A000, HDR_IMAGE = 0x28040000, OUT_IMAGE = 0x28050000;
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0x40, 2);
    cpu->m_memory.write<unsigned>(VS + 0x44, 0);
    cpu->m_memory.write<unsigned>(VS + 0x48, 1);
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF07);
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    cpu->m_memory.write<unsigned>(PS + 0x14, 7);
    const auto shader = [&](unsigned header, unsigned offset, unsigned pointer, const std::vector<unsigned> &words) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    };
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const std::array<unsigned, 16> attributes{0, 0, 0, 0x811, 0, 0, 0x00010205, 3, 1, 0, 12, 0x811, 0, 0, 0x00010205, 3};
    for (unsigned i = 0; i < attributes.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attributes[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 2, ATTRS, 0, 0});
    const std::array<std::array<float, 6>, 2> vertices{{{-.25f, .5f, 0, 2.f, -.5f, .25f}, {.75f, -.5f, 0, 3.f, .5f, 2.f}}};
    for (unsigned v = 0; v < 2; ++v)
        for (unsigned c = 0; c < 6; ++c)
            cpu->m_memory.write<unsigned>(VERTS + v * 24 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    surface(HDR, HDR_IMAGE, 6 * 2 * 16, 4, 2, 6, 1);
    cpu->m_memory.write<unsigned>(HDR + 0x14, 0x823);
    surface(OUT, OUT_IMAGE, 6 * 2 * 16, 4, 2, 6, 1);
    cpu->m_memory.write<unsigned>(OUT + 0x14, 0x823);
    for (unsigned header: {HDR, OUT}) {
        cpu->m_memory.write<unsigned>(header + 0x10, 1);
        cpu->m_memory.write<unsigned>(header + 0x80, 1);
        cpu->m_memory.write<unsigned>(header + 0x84, 0x00010203);
    }
    const std::vector<unsigned> plainVs{60u | (1u << 13) | (1u << 15), (Latte::CF_EXP << 23) | 0x688u, (2u << 13) | (2u << 15),
                                        (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u};
    const std::vector<unsigned> plainPs{0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u};
    for (unsigned hdrFormat: {0x823u, 0x816u})
        for (unsigned type: {0u, 1u, 4u, 9u}) {
            SCOPED_TRACE(hdrFormat);
            surface(HDR, HDR_IMAGE, (hdrFormat == 0x816 ? 2 : 1) * 6 * 2 * colorElementBytes(colorFormat(hdrFormat)), 4, 2, 6, 1);
            if (hdrFormat == 0x816) {
                cpu->m_memory.write<unsigned>(HDR, 5);
                cpu->m_memory.write<unsigned>(HDR + 0xC, 2);
                cpu->m_memory.write<unsigned>(HDR + 0x7C, 1);
            }
            cpu->m_memory.write<unsigned>(HDR + 0x14, hdrFormat);
            cpu->m_memory.write<unsigned>(HDR + 0x10, 1);
            cpu->m_memory.write<unsigned>(HDR + 0x80, 1);
            cpu->m_memory.write<unsigned>(HDR + 0x84, 0x00010203);
            SCOPED_TRACE(type);
            const unsigned bytes = type == 1 || type == 9 ? 4 : 2;
            const std::array<unsigned, 3> order{0, 0, 1};
            for (unsigned i = 0; i < 3; ++i)
                for (unsigned b = 0; b < bytes; ++b)
                    cpu->m_memory.write<std::uint8_t>(INDEX + i * bytes + b, order[i] >> ((type < 4 ? b : bytes - 1 - b) * 8));
            shader(VS, 0xD0, VSP, plainVs);
            shader(PS, 0xA4, PSP, plainPs);
            gx2Stream().clear();
            for (unsigned c = 1; c <= 4; ++c)
                cpu->m_fpr[c] = 0;
            record("GX2ClearColor", {HDR});
            record("GX2ClearColor", {OUT});
            cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
            cpu->m_fpr[3] = 4;
            cpu->m_fpr[4] = 2;
            cpu->m_fpr[5] = 0;
            cpu->m_fpr[6] = 1;
            record("GX2SetViewport", {});
            record("GX2SetScissor", {0, 0, 4, 2});
            record("GX2SetFetchShader", {FETCH});
            record("GX2SetVertexShader", {VS});
            record("GX2SetPixelShader", {PS});
            record("GX2SetAttribBuffer", {0, 48, 24, VERTS});
            record("GX2SetColorBuffer", {HDR, 0});
            record("GX2SetColorControl", {0xCC, 1, 0, 1});
            record("GX2SetBlendControl", {0, 1, 1, 0, 1, 1, 1, 0});
            record("GX2DrawIndexedEx", {1, 3, type, INDEX, 0, 1});
            auto first = gx2Stream(); // preserve first program; replay second after swapping bytecode
            Gx2Replayer reference;
            reference.replay(first, &cpu->m_memory);
            std::shared_ptr<VulkanRasterBackend> backend;
            Gx2Replayer native;
            if (std::getenv("WEMU_TEST_VULKAN")) {
                backend = std::make_shared<VulkanRasterBackend>(true, true);
                native.setRasterBackend(backend);
                native.setNativeVerificationInterval(1);
                native.replay(first, &cpu->m_memory);
                ASSERT_EQ(backend->completedDraws(), 1u) << backend->lastError();
            }
            // Sample the actual float target in the vertex shader; scale before UNORM
            // conversion so clamping the intermediate would produce a different pixel.
            const std::vector<unsigned> texturedVs{3,
                                                   1u << 23,
                                                   60u | (1u << 13) | (1u << 15),
                                                   (Latte::CF_EXP << 23) | 0x688u,
                                                   (2u << 13) | (3u << 15),
                                                   (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u,
                                                   0x13u | (2u << 16),
                                                   0x30000000u | 3u | (1u << 12) | (2u << 15) | (3u << 18),
                                                   1u << 23,
                                                   0};
            std::vector<unsigned> scaledPs{2, (8u << 26) | (3u << 18), 0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u};
            for (unsigned c = 0; c < 4; ++c) {
                scaledPs.push_back((c << 10) | (128u << 13) | (c << 23) | (c == 3 ? 0x80000000u : 0));
                scaledPs.push_back((Latte::OP2_MUL << 7) | 16u | (c << 29));
            }
            for (unsigned off = 0; off < 0x200; off += 4) {
                cpu->m_memory.write<unsigned>(0x2800D000 + off, cpu->m_memory.read<unsigned>(VS + off));
                cpu->m_memory.write<unsigned>(0x2800E000 + off, cpu->m_memory.read<unsigned>(PS + off));
            }
            shader(0x2800D000, 0xD0, 0x2800F000, texturedVs);
            shader(0x2800E000, 0xA4, 0x28012000, scaledPs);
            for (unsigned v = 0; v < 2; ++v) {
                cpu->m_memory.write<unsigned>(VERTS + v * 24 + 12, std::bit_cast<unsigned>(v ? .875f : .375f));
                cpu->m_memory.write<unsigned>(VERTS + v * 24 + 16, std::bit_cast<unsigned>(v ? .75f : .25f));
            }
            gx2Stream().clear();
            record("GX2SetVertexShader", {0x2800D000});
            record("GX2SetPixelShader", {0x2800E000});
            for (unsigned off = 0; off < 0x9C; off += 4)
                cpu->m_memory.write<unsigned>(0x28016000 + off, cpu->m_memory.read<unsigned>(HDR + off));
            cpu->m_memory.write<unsigned>(0x28016000 + 0x7C, 0);
            record("GX2SetVertexTexture", {0x28016000, 0});
            record("GX2InitSampler", {0x2800B000, 2, 0});
            record("GX2SetVertexSampler", {0x2800B000, 0});
            record("GX2SetColorBuffer", {OUT, 0});
            record("GX2SetColorControl", {0xCC, 0, 0, 1});
            for (unsigned c = 0; c < 4; ++c)
                cpu->m_memory.write<unsigned>(0x2800C000 + c * 4, std::bit_cast<unsigned>(.125f));
            for (unsigned i = 0; i < 96; ++i)
                for (unsigned b = 0; b < bytes; ++b)
                    cpu->m_memory.write<std::uint8_t>(INDEX + i * bytes + b, (i == 95 ? 1u : 0u) >> ((type < 4 ? b : bytes - 1 - b) * 8));
            record("GX2SetPixelUniformReg", {0, 4, 0x2800C000});
            record("GX2DrawIndexedEx", {1, 96, type, INDEX, 0, 1});
            record("GX2CopyColorBufferToScanBuffer", {OUT, 1});
            reference.replay(gx2Stream(), &cpu->m_memory);
            const auto offset = scanOffset(1, 0, 4, 2);
            const auto &fb = reference.framebuffer();
            EXPECT_EQ((std::array{fb[offset], fb[offset + 1], fb[offset + 2], fb[offset + 3]}),
                      (std::array<std::uint8_t, 4>{128, 0, 16, static_cast<std::uint8_t>(hdrFormat == 0x816 ? 32 : 64)}));
            if (backend) {
                native.replay(gx2Stream(), &cpu->m_memory);
                // An array vertex texture whose storage does not overlap the target stays native.
                EXPECT_EQ(backend->completedDraws(), 2u) << backend->lastError();
                EXPECT_EQ(native.comparedNativeDraws(), 2u);
                EXPECT_EQ(native.differingNativeDraws(), 0u);
                EXPECT_EQ(native.framebuffer(), reference.framebuffer());
            }
            // Reference/native must read captured bank 3 bytes, not registers or
            // the later contents of the reused guest buffer.
            auto blockPs = scaledPs;
            blockPs[0] |= (3u << 22) | (1u << 30);
            for (unsigned off = 0; off < 0x200; off += 4) // earlier tests fill this memory
                cpu->m_memory.write<unsigned>(0x28013000 + off, 0);
            cpu->m_memory.write<unsigned>(0x28013010, 1);
            cpu->m_memory.write<unsigned>(0x28013014, 7);
            shader(0x28013000, 0xA4, 0x28014000, blockPs);
            for (unsigned c = 0; c < 4; ++c)
                cpu->m_memory.write<unsigned>(0x28015000 + c * 4, std::byteswap(std::bit_cast<unsigned>(.25f)));
            gx2Stream().clear();
            record("GX2SetPixelShader", {0x28013000});
            record("GX2SetPixelUniformBlock", {3, 16, 0x28015000});
            for (unsigned c = 0; c < 4; ++c)
                cpu->m_memory.write<unsigned>(0x28015000 + c * 4, 0);
            record("GX2DrawIndexedEx", {1, 96, type, INDEX, 0, 1});
            record("GX2CopyColorBufferToScanBuffer", {OUT, 1});
            reference.replay(gx2Stream(), &cpu->m_memory);
            const auto &blockFb = reference.framebuffer();
            EXPECT_EQ((std::array{blockFb[offset], blockFb[offset + 1], blockFb[offset + 2], blockFb[offset + 3]}),
                      (std::array<std::uint8_t, 4>{255, 0, 32, static_cast<std::uint8_t>(hdrFormat == 0x816 ? 64 : 128)}));
            if (backend) {
                native.replay(gx2Stream(), &cpu->m_memory);
                EXPECT_EQ(backend->completedDraws(), 3u) << backend->lastError();
                EXPECT_EQ(native.comparedNativeDraws(), 3u);
                EXPECT_EQ(native.differingNativeDraws(), 0u);
                EXPECT_EQ(native.framebuffer(), reference.framebuffer());
            }
            // Restore color attributes before the next independent first pass.
            for (unsigned v = 0; v < 2; ++v)
                for (unsigned c = 3; c < 6; ++c)
                    cpu->m_memory.write<unsigned>(VERTS + v * 24 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
        }
}

TEST_F(Gx2CaptureTest, RenderedHdrArraySamplingPreservesLayersMappingAndChangedVersions)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28001000, PS = 0x28002000, VSP = 0x28003000, PSP = 0x28004000;
    constexpr unsigned HDR = 0x28005000, TEX = 0x28006000, OUT = 0x28007000, VERTS = 0x28010000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const auto shader = [&](unsigned header, unsigned offset, unsigned pointer, const std::vector<unsigned> &words) {
        for (unsigned i = 0; i < 0x200; i += 4)
            cpu->m_memory.write<unsigned>(header + i, 0);
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP,
           {60u | (1u << 13) | (1u << 15), (Latte::CF_EXP << 23) | 0x688u, 2u << 13 | (2u << 15), (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u});
    cpu->m_memory.write<unsigned>(VS + 0x40, 2);
    cpu->m_memory.write<unsigned>(VS + 0x44, 0);
    cpu->m_memory.write<unsigned>(VS + 0x48, 1);
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF07);
    std::vector<unsigned> ps{3,          Latte::CF_TEX << 23,
                             5,          (8u << 26) | (3u << 18),
                             1u << 15,   (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u,
                             0x13,       1u | 0x30000000u | (0x688u << 9),
                             0x68800000, 0};
    for (unsigned c = 0; c < 4; ++c) {
        ps.push_back(1u | (c << 10) | (128u << 13) | (c << 23) | (c == 3 ? 0x80000000u : 0u));
        ps.push_back((Latte::OP2_MUL << 7) | 16u | (1u << 21) | (c << 29));
    }
    shader(PS, 0xA4, PSP, ps);
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    cpu->m_memory.write<unsigned>(PS + 0x14, 7);
    for (unsigned format: {0x816u, 0x823u}) {
        SCOPED_TRACE(format);
        gx2Stream().clear();
        surface(HDR, 0x28040000, 3 * 4 * 2 * colorElementBytes(colorFormat(format)), 2, 2, 4, 1);
        cpu->m_memory.write<unsigned>(HDR, 5);
        cpu->m_memory.write<unsigned>(HDR + 0xC, 3);
        cpu->m_memory.write<unsigned>(HDR + 0x10, 1);
        cpu->m_memory.write<unsigned>(HDR + 0x14, format);
        cpu->m_memory.write<unsigned>(HDR + 0x7C, 1);
        for (unsigned layer = 0; layer < 3; ++layer) {
            cpu->m_memory.write<unsigned>(HDR + 0x78, layer);
            cpu->m_fpr[1] = double(1u << layer);
            cpu->m_fpr[2] = double(2u << layer);
            cpu->m_fpr[3] = double(4u << layer);
            cpu->m_fpr[4] = 1;
            record("GX2ClearColor", {HDR});
        }
        for (unsigned off = 0; off < 0x74; off += 4)
            cpu->m_memory.write<unsigned>(TEX + off, cpu->m_memory.read<unsigned>(HDR + off));
        cpu->m_memory.write<unsigned>(TEX + 0x74, 0);
        cpu->m_memory.write<unsigned>(TEX + 0x78, 1);
        cpu->m_memory.write<unsigned>(TEX + 0x7C, 1);
        cpu->m_memory.write<unsigned>(TEX + 0x80, 2);
        cpu->m_memory.write<unsigned>(TEX + 0x84, 0x02010005); // B,G,R,1
        surface(OUT, 0x28050000, 4 * 4 * 4, 4, 4, 4, 1);
        cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[5] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 4;
        cpu->m_fpr[6] = 1;
        record("GX2SetViewport", {});
        record("GX2SetScissor", {0, 0, 4, 4});
        Gx2Command fetch{Gx2Cmd::SetFetchShader};
        fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
        gx2Stream().push(fetch);
        record("GX2SetVertexShader", {VS});
        record("GX2SetPixelShader", {PS});
        record("GX2SetAttribBuffer", {0, 3 * 32, 32, VERTS});
        record("GX2SetColorBuffer", {OUT, 0});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        record("GX2InitSampler", {0x28008000, 2, 0});
        record("GX2SetPixelSampler", {0x28008000, 0});
        record("GX2SetPixelTexture", {TEX, 0});
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(0x28009000 + c * 4, std::bit_cast<unsigned>(1.f / 17));
        record("GX2SetPixelUniformReg", {0, 4, 0x28009000});
        Gx2Replayer reference, native;
        std::shared_ptr<VulkanRasterBackend> backend;
        if (std::getenv("WEMU_TEST_VULKAN")) {
            backend = std::make_shared<VulkanRasterBackend>(true, true);
            native.setRasterBackend(backend);
            native.setNativeVerificationInterval(1);
        }
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        for (unsigned pass = 0; pass < 20; ++pass) {
            SCOPED_TRACE(pass);
            gx2Stream().clear();
            if (pass == 1)
                record("GX2SetTargetChannelMasks", {7, 0, 0, 0, 0, 0, 0, 0}); // A different pipeline shares the same snapshot upload.
            if (pass == 2) {
                // A clear changes canonical rendered data without changing guest RAM.
                cpu->m_memory.write<unsigned>(HDR + 0x78, 2);
                cpu->m_fpr[1] = 1;
                cpu->m_fpr[2] = 2;
                cpu->m_fpr[3] = 4;
                cpu->m_fpr[4] = 1;
                record("GX2ClearColor", {HDR});
            }
            if (pass >= 3) {
                const auto image = pass == 19 ? 0x28040000u : 0x28080000u + (pass - 3) * 0x1000u;
                if (pass != 19) {
                    cpu->m_memory.write<unsigned>(HDR + 0x24, image);
                    record("GX2ClearColor", {HDR});
                }
                cpu->m_memory.write<unsigned>(TEX + 0x24, image);
                record("GX2SetPixelTexture", {TEX, 0});
            }
            const float positions[3][2]{{-1, 1}, {3, 1}, {-1, -3}};
            for (unsigned v = 0; v < 3; ++v) {
                const std::array data{positions[v][0], positions[v][1], 0.f, 1.f, .5f, .5f, float(pass != 0), 1.f};
                for (unsigned c = 0; c < 8; ++c)
                    cpu->m_memory.write<unsigned>(VERTS + v * 32 + c * 4, std::bit_cast<unsigned>(data[c]));
            }
            record("GX2DrawEx", {4, 3, 0, 1});
            record("GX2CopyColorBufferToScanBuffer", {OUT, 1});
            reference.replay(gx2Stream(), &cpu->m_memory);
            native.replay(gx2Stream(), &cpu->m_memory);
            const std::array<std::uint8_t, 4> expected = pass == 0   ? std::array<std::uint8_t, 4>{120, 60, 30, 15}
                                                         : pass == 1 ? std::array<std::uint8_t, 4>{240, 120, 60, 15}
                                                                     : std::array<std::uint8_t, 4>{60, 30, 15, 15};
            EXPECT_EQ((std::array{reference.framebuffer()[0], reference.framebuffer()[1], reference.framebuffer()[2], reference.framebuffer()[3]}),
                      expected);
            EXPECT_EQ(native.framebuffer(), reference.framebuffer());
            if (backend) {
                EXPECT_EQ(backend->completedDraws(), pass + 1u) << backend->lastError();
                EXPECT_EQ(native.differingNativeDraws(), 0u);
                // Sixteen intervening views evict the first strong mip snapshot;
                // the final draw must recover the still-uploaded immutable owner.
                EXPECT_EQ(backend->sharedTextureUploads(), pass < 2 ? 1u : pass < 19 ? pass : 18u);
                if (pass)
                    EXPECT_GE(backend->sharedTextureHits(), 1u);
            }
        }
    }
}

TEST_F(Gx2CaptureTest, MipmappedUnorm16ArraysMixRenderedAndGuestSlices)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28001000, PS = 0x28002000, VSP = 0x28003000, PSP = 0x28004000;
    constexpr unsigned SLICE = 0x28005000, TEX = 0x28006000, OUT = 0x28007000, SAMPLER = 0x28008000, VERTS = 0x28010000;
    constexpr unsigned IMAGE = 0x28040000, SLICES = 3, LEVELS = 2, SIZE = 16;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const auto shader = [&](unsigned header, unsigned offset, unsigned pointer, const std::vector<unsigned> &words) {
        for (unsigned i = 0; i < 0x200; i += 4)
            cpu->m_memory.write<unsigned>(header + i, 0);
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP,
           {60u | (1u << 13) | (1u << 15), (Latte::CF_EXP << 23) | 0x688u, 2u << 13 | (2u << 15), (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u});
    cpu->m_memory.write<unsigned>(VS + 0x40, 2);
    cpu->m_memory.write<unsigned>(VS + 0x44, 0);
    cpu->m_memory.write<unsigned>(VS + 0x48, 1);
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF07);
    // SAMPLE_L from r0.xy, layer r0.z, LOD r0.w.
    shader(PS, 0xA4, PSP,
           {2, Latte::CF_TEX << 23, 0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u, 0x11, 0x30000000u | (0x688u << 9),
            (1u << 23) | (2u << 26) | (3u << 29), 0});
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    cpu->m_memory.write<unsigned>(PS + 0x14, 7);
    for (unsigned format: {5u, 0xFu, 0x1Fu}) {
        SCOPED_TRACE(format);
        gx2Stream().clear();
        surface(TEX, IMAGE, 0, SIZE, SIZE, 0, 1);
        cpu->m_memory.write<unsigned>(TEX, 5);
        cpu->m_memory.write<unsigned>(TEX + 0xC, SLICES);
        cpu->m_memory.write<unsigned>(TEX + 0x10, LEVELS);
        cpu->m_memory.write<unsigned>(TEX + 0x14, format);
        cpu->m_memory.write<unsigned>(TEX + 0x1C, 3);
        record("GX2CalcSurfaceSizeAndAlignment", {TEX});
        const auto imageSize = cpu->m_memory.read<unsigned>(TEX + 0x20), mipSize = cpu->m_memory.read<unsigned>(TEX + 0x28);
        ASSERT_GT(imageSize, 0u);
        ASSERT_GT(mipSize, 0u);
        cpu->m_memory.write<unsigned>(TEX + 0x2C, IMAGE + imageSize);
        // Every guest slice of a level holds one value, exactly n/255 as 16 bits.
        const auto fill = [&](unsigned address, unsigned bytes, unsigned level) {
            const auto layout = latteSurfaceLayout(SIZE, SIZE, SLICES, format, 5, 1, level); // mips pad their slice count
            ASSERT_TRUE(layout);
            for (unsigned i = 0; i < bytes; ++i)
                cpu->m_memory.write<std::uint8_t>(address + i, std::uint8_t(20 * (i / (bytes / layout->depth)) + 100 * level + 10));
        };
        fill(IMAGE, imageSize, 0);
        fill(IMAGE + imageSize, mipSize, 1);
        cpu->m_memory.write<unsigned>(TEX + 0x74, 0);
        cpu->m_memory.write<unsigned>(TEX + 0x78, LEVELS);
        cpu->m_memory.write<unsigned>(TEX + 0x7C, 0);
        cpu->m_memory.write<unsigned>(TEX + 0x80, SLICES);
        cpu->m_memory.write<unsigned>(TEX + 0x84, 0x00000005); // R,R,R,1
        const auto selectSlice = [&](unsigned slice) {
            for (unsigned off = 0; off < 0x74; off += 4)
                cpu->m_memory.write<unsigned>(SLICE + off, cpu->m_memory.read<unsigned>(TEX + off));
            cpu->m_memory.write<unsigned>(SLICE + 0x74, 0);
            cpu->m_memory.write<unsigned>(SLICE + 0x78, slice);
            cpu->m_memory.write<unsigned>(SLICE + 0x7C, 1);
        };
        const auto viewport = [&](unsigned size) {
            cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[5] = 0;
            cpu->m_fpr[3] = cpu->m_fpr[4] = size;
            cpu->m_fpr[6] = 1;
            record("GX2SetViewport", {});
            record("GX2SetScissor", {0, 0, size, size});
        };
        surface(OUT, 0x280A0000, 4 * 4 * 4, 4, 4, 4, 1);
        Gx2Command fetch{Gx2Cmd::SetFetchShader};
        fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
        gx2Stream().push(fetch);
        record("GX2SetVertexShader", {VS});
        record("GX2SetPixelShader", {PS});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        record("GX2InitSampler", {SAMPLER, 2, 0});
        record("GX2InitSamplerZMFilter", {SAMPLER, 1, 1});
        cpu->m_fpr[1] = cpu->m_fpr[3] = 0;
        cpu->m_fpr[2] = 13;
        record("GX2InitSamplerLOD", {SAMPLER});
        record("GX2SetPixelSampler", {SAMPLER, 0});
        record("GX2SetPixelTexture", {TEX, 0});
        Gx2Replayer reference, native;
        std::shared_ptr<VulkanRasterBackend> backend;
        if (std::getenv("WEMU_TEST_VULKAN")) {
            backend = std::make_shared<VulkanRasterBackend>(true, true);
            native.setRasterBackend(backend);
            native.setNativeVerificationInterval(1);
        }
        unsigned vertices = VERTS;
        // Draws read their vertices when replayed: each gets its own.
        const auto draw = [&](unsigned slice, unsigned level) {
            const float positions[3][2]{{-1, 1}, {3, 1}, {-1, -3}};
            for (unsigned v = 0; v < 3; ++v) {
                const std::array data{positions[v][0], positions[v][1], 0.f, 1.f, .5f, .5f, float(slice), float(level)};
                for (unsigned c = 0; c < 8; ++c)
                    cpu->m_memory.write<unsigned>(vertices + v * 32 + c * 4, std::bit_cast<unsigned>(data[c]));
            }
            record("GX2SetAttribBuffer", {0, 3 * 32, 32, vertices});
            record("GX2DrawEx", {4, 3, 0, 1});
            vertices += 0x100;
        };
        std::array<std::array<unsigned, SLICES>, LEVELS> expected{{{10, 30, 50}, {110, 130, 150}}};
        const auto expectAll = [&] {
            for (unsigned level = 0; level < LEVELS; ++level)
                for (unsigned slice = 0; slice < SLICES; ++slice) {
                    SCOPED_TRACE(std::format("level={} slice={}", level, slice));
                    record("GX2SetColorBuffer", {OUT, 0});
                    viewport(4);
                    draw(slice, level);
                    record("GX2CopyColorBufferToScanBuffer", {OUT, 1});
                    reference.replay(gx2Stream(), &cpu->m_memory);
                    native.replay(gx2Stream(), &cpu->m_memory);
                    gx2Stream().clear();
                    EXPECT_EQ(unsigned(reference.framebuffer()[0]), expected[level][slice]);
                    EXPECT_EQ(native.framebuffer(), reference.framebuffer());
                }
            EXPECT_EQ(native.differingNativeDraws(), 0u);
        };
        expectAll(); // guest memory only
        // One slice cleared, the others still in guest memory.
        selectSlice(1);
        cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[3] = cpu->m_fpr[4] = 200.0 / 255;
        record("GX2ClearColor", {SLICE});
        expected[0][1] = 200;
        expectAll();
        // One slice rendered while the draw samples another slice of the same array.
        for (const auto source: {std::pair{1u, 0u}, std::pair{0u, 1u}}) {
            selectSlice(2);
            record("GX2SetColorBuffer", {SLICE, 0});
            viewport(SIZE);
            draw(source.first, source.second);
            expected[0][2] = expected[source.second][source.first];
            expectAll();
        }
        if (backend)
            EXPECT_GT(backend->completedDraws(), 0u) << backend->lastError();
    }
}

TEST_F(Gx2CaptureTest, ScanoutScalesSmallSourcesAndInvalidSourcesDoNotRetainPreviousPixels)
{
    using namespace Core::Gfx;
    constexpr std::uint32_t header = 0x28001000, image = 0x28100000;
    auto *pixels = cpu->m_memory.hostPtr(image);
    ASSERT_NE(pixels, nullptr);
    const auto bytes = Gx2Replayer::kWidth * Gx2Replayer::kHeight * 4;
    std::fill_n(pixels, bytes, 73);
    Gx2Replayer replayer;
    const auto present = [&](unsigned width, unsigned height, unsigned format, std::uint32_t address) {
        gx2Stream().clear();
        surface(header, address, bytes, width, height, width, 1);
        cpu->m_memory.write<std::uint32_t>(header + 0x14, format);
        gx2Stream().push(Gx2Command{Gx2Cmd::ClearColor, {}, {0.25, 0.5, 0.75, 1}});
        cpu->m_gpr[3] = header;
        cpu->m_gpr[4] = 1;
        call("GX2CopyColorBufferToScanBuffer");
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        replayer.replay(gx2Stream(), &cpu->m_memory);
    };
    present(Gx2Replayer::kWidth, Gx2Replayer::kHeight, 0x1A, image);
    ASSERT_EQ(replayer.framebuffer().size(), bytes);
    EXPECT_EQ(replayer.framebuffer().front(), 73);
    EXPECT_EQ(replayer.framebuffer().back(), 73);
    for (const auto format: {0x1Au, 0x823u}) {
        if (format == 0x823)
            for (unsigned i = 0; i < 2 * 3; ++i)
                writeFloatColor(pixels + i * 16, {.2f, .4f, .6f, 1.f}, 15);
        present(2, 3, format, image);
        const auto &frame = replayer.framebuffer();
        const auto pixel = [&](unsigned x, unsigned y) {
            const auto index = (y * Gx2Replayer::kWidth + x) * 4;
            return std::array{frame[index], frame[index + 1], frame[index + 2], frame[index + 3]};
        };
        EXPECT_EQ(pixel(0, 0), (format == 0x1A ? std::array<std::uint8_t, 4>{73, 73, 73, 73} : std::array<std::uint8_t, 4>{51, 102, 153, 255}));
        for (const auto xy: {std::array{2u, 0u}, std::array{0u, 3u}, std::array{1279u, 719u}})
            EXPECT_EQ(pixel(xy[0], xy[1]),
                      (format == 0x1A ? std::array<std::uint8_t, 4>{73, 73, 73, 73} : std::array<std::uint8_t, 4>{51, 102, 153, 255}));
    }
    present(2, 3, 0x1A, 0); // Invalid scan source still produces the complete clear frame.
    EXPECT_EQ(replayer.framebuffer()[0], 64);
    EXPECT_EQ(replayer.framebuffer().back(), 255);
}

TEST_F(Gx2CaptureTest, GamePadScanoutDecodesFloatColorTargets)
{
    using namespace Core::Gfx;
    constexpr std::uint32_t header = 0x28001000, image = 0x28100000;
    auto *pixels = cpu->m_memory.hostPtr(image);
    ASSERT_NE(pixels, nullptr);
    Gx2Replayer replayer;
    replayer.setDrcCapture(true);
    // 2x2 sources: the left column and the right column are scaled to each half of the panel.
    for (const auto format: {0x1Au, 0x823u, 0x816u}) {
        const auto elementBytes = colorElementBytes(colorFormat(format));
        for (unsigned i = 0; i < 4; ++i) {
            const std::array<float, 4> value = i % 2 ? std::array{1.f, .5f, .25f, 1.f} : std::array{.25f, .5f, 1.f, 1.f};
            if (format == 0x1A)
                for (unsigned c = 0; c < 4; ++c)
                    pixels[i * 4 + c] = std::uint8_t(std::lround(value[c] * 255));
            else
                writeFloatColor(pixels + i * elementBytes, value, 15, colorFormat(format));
        }
        gx2Stream().clear();
        surface(header, image, 4 * elementBytes, 2, 2, 2, 1);
        cpu->m_memory.write<std::uint32_t>(header + 0x14, format);
        cpu->m_gpr[3] = header;
        cpu->m_gpr[4] = 4;
        call("GX2CopyColorBufferToScanBuffer");
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        replayer.replay(gx2Stream(), &cpu->m_memory);
        const auto &frame = replayer.drcFramebuffer();
        ASSERT_EQ(frame.size(), std::size_t(Gx2Replayer::kDrcWidth) * Gx2Replayer::kDrcHeight * 4);
        const auto pixel = [&](unsigned x, unsigned y) {
            const auto index = (y * Gx2Replayer::kDrcWidth + x) * 4;
            return std::array{frame[index], frame[index + 1], frame[index + 2], frame[index + 3]};
        };
        EXPECT_EQ(pixel(0, 0), (std::array<std::uint8_t, 4>{64, 128, 255, 255})) << std::hex << format;
        EXPECT_EQ(pixel(Gx2Replayer::kDrcWidth - 1, Gx2Replayer::kDrcHeight - 1), (std::array<std::uint8_t, 4>{255, 128, 64, 255}))
                << std::hex << format;
    }
}

TEST_F(Gx2CaptureTest, HighVertexSemanticsSurviveContextReload)
{
    using namespace Core::Gfx;
    RegisterLibcFunctions();
    for (unsigned burst: {0u, 7u})
        for (unsigned dimension: {5u, 3u}) {
            SCOPED_TRACE(burst);
            SCOPED_TRACE(dimension);
            gx2Stream().clear();
            constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
            constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000;
            constexpr unsigned COLOR = 0x28009000, IMAGE = 0x28040000;
            for (unsigned i = 0; i < 0x200; i += 4) {
                cpu->m_memory.write<unsigned>(VS + i, 0);
                cpu->m_memory.write<unsigned>(PS + i, 0);
            }
            cpu->m_memory.write<unsigned>(VS + 0x40, 9);
            for (unsigned i = 0; i < 9; ++i)
                cpu->m_memory.write<unsigned>(VS + 0x44 + i * 4, i);
            cpu->m_memory.write<unsigned>(VS + 0xC, 3);
            cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFFFF);
            cpu->m_memory.write<unsigned>(VS + 0x14, 0xFFFFFFFF);
            cpu->m_memory.write<unsigned>(VS + 0x18, 0xFFFFFF07);
            cpu->m_memory.write<unsigned>(PS + 0x10, 8);
            for (unsigned i = 0; i < 8; ++i)
                cpu->m_memory.write<unsigned>(PS + 0x14 + i * 4, i == 7 ? 7 : 255);
            const std::array<unsigned, 4> vertex{60u | (1u << 13) | (9u << 15), (0x28u << 23) | 0x688u, 8u | (2u << 13) | (5u << 15),
                                                 (0x28u << 23) | (1u << 21) | 0x688u};
            const std::array<unsigned, 2> pixel{7u << 15, (0x28u << 23) | (1u << 21) | (burst << 17) | 0x688u};
            const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
                cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
                cpu->m_memory.write<unsigned>(header + offset + 4, ptr);
                for (unsigned i = 0; i < words.size(); ++i)
                    cpu->m_memory.write<unsigned>(ptr + i * 4, std::byteswap(words[i]));
            };
            shader(VS, 0xD0, VSP, vertex);
            shader(PS, 0xA4, PSP, pixel);
            const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
                unsigned r = 3;
                for (auto arg: args)
                    cpu->m_gpr[r++] = arg;
                call(name);
            };
            // Only R9 contains a position; R5 supplies the red parameter export.
            const std::array<unsigned, 16> attrs{8, 0, 0, 0x813, 0, 0, 0x00010203, 3, 4, 0, 16, 0x813, 0, 0, 0x00010203, 3};
            for (unsigned i = 0; i < attrs.size(); ++i)
                cpu->m_memory.write<unsigned>(ATTRS + i * 4, attrs[i]);
            record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 2, ATTRS, 0, 0});
            const std::array<std::array<float, 8>, 3> vertices{{{-1, 1, 0, 1, 1, 0, 0, 1}, {3, 1, 0, 1, 1, 0, 0, 1}, {-1, -3, 0, 1, 1, 0, 0, 1}}};
            for (unsigned v = 0; v < vertices.size(); ++v)
                for (unsigned c = 0; c < 8; ++c)
                    cpu->m_memory.write<unsigned>(VERTS + v * 32 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
            surface(COLOR, IMAGE, (dimension == 3 ? 6 : 2) * 8 * 8 * 4, 8, 8, 8, 1);
            cpu->m_memory.write<unsigned>(COLOR, dimension);
            cpu->m_memory.write<unsigned>(COLOR + 0xC, dimension == 3 ? 6 : 2);
            cpu->m_memory.write<unsigned>(COLOR + 0x78, 1);
            cpu->m_memory.write<unsigned>(COLOR + 0x7C, 1);
            record("GX2SetContextState", {0x2800B000});
            record("GX2SetColorBuffer", {COLOR, 0});
            if (dimension == 3) {
                cpu->m_memory.write<unsigned>(0x28012000, 0xCCu << 16);
                record("GX2SetColorControlReg", {0x28012000});
                cpu->m_memory.write<unsigned>(0x28012000, 1u << 4);
            } else
                record("GX2SetColorControl", {0xCC, 0, 0, 1});
            surface(0x2800F000, 0x28060000, 4 * 4 * 4, 4, 4, 4, 1);
            cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
            cpu->m_fpr[3] = cpu->m_fpr[4] = 1;
            record("GX2ClearColor", {0x2800F000});
            record("GX2SetColorBuffer", {0x2800F000, 1});
            if (dimension == 3) {
                cpu->m_memory.write<unsigned>(0x28012004, 15);
                record("GX2SetTargetChannelMasksReg", {0x28012004});
                cpu->m_memory.write<unsigned>(0x28012004, 0xF0);
            } else
                record("GX2SetTargetChannelMasks", {15, 0, 0, 0, 0, 0, 0, 0});
            cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
            cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
            record("GX2SetViewport", {});
            record("GX2SetFetchShader", {FETCH});
            record("GX2SetVertexShader", {VS});
            record("GX2SetPixelShader", {PS});
            record("GX2SetAttribBuffer", {0, 96, 32, VERTS});
            record("GX2SetContextState", {0x2800C000});
            record("GX2SetColorControl", {0xCC, 0, 1, 1});
            record("GX2SetAttribBuffer", {0, 0, 0, 0});
            for (unsigned i = 0; i < 0x200; i += 4) {
                cpu->m_memory.write<unsigned>(0x2800D000 + i, cpu->m_memory.read<unsigned>(VS + i));
                cpu->m_memory.write<unsigned>(0x2800E000 + i, cpu->m_memory.read<unsigned>(PS + i));
            }
            cpu->m_memory.write<unsigned>(0x2800D000 + 0xC, 0);
            cpu->m_memory.write<unsigned>(0x2800E000 + 0x10, 1);
            cpu->m_memory.write<unsigned>(0x2800E000 + 0x14, 7);
            record("GX2SetVertexShader", {0x2800D000});
            record("GX2SetPixelShader", {0x2800E000});
            record("GX2SetContextState", {0x2800B000});
            record("GX2BeginDisplayListEx", {0x2801A000, 256, 0});
            record("GX2DrawEx", {4, 3, 0, 1});
            record("GX2EndDisplayList", {0x2801A000});
            const auto bytes = cpu->m_gpr[3];
            record("memcpy", {0x2801B000, 0x2801A000, bytes});
            record("GX2CallDisplayList", {0x2801B000, bytes});
            record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
            gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
            Gx2Replayer replay;
            replay.setRasterWorkerCount(1);
            replay.replay(gx2Stream(), &cpu->m_memory);
            if (std::getenv("WEMU_TEST_VULKAN")) {
                auto backend = std::make_shared<VulkanRasterBackend>(true, true);
                Gx2Replayer native;
                native.setRasterBackend(backend);
                native.setNativeVerificationInterval(1);
                native.replay(gx2Stream(), &cpu->m_memory);
                EXPECT_EQ(backend->completedDraws(), 1u) << backend->lastError();
                EXPECT_EQ(native.differingNativeDraws(), 0u);
                EXPECT_EQ(native.framebuffer(), replay.framebuffer());
                gx2Stream().clear();
                record("GX2CopyColorBufferToScanBuffer", {0x2800F000, 1});
                native.replay(gx2Stream(), &cpu->m_memory);
                EXPECT_EQ((std::array{native.framebuffer()[0], native.framebuffer()[1], native.framebuffer()[2], native.framebuffer()[3]}),
                          (std::array<std::uint8_t, 4>{0, 0, 255, 255}));
            }
            const auto &image = replay.framebuffer();
            for (unsigned y = 0; y < 8; ++y)
                for (unsigned x = 0; x < 8; ++x) {
                    const auto i = (y * Gx2Replayer::kWidth + x) * 4;
                    EXPECT_EQ(image[i], 255u);
                    EXPECT_EQ(image[i + 1], 0u);
                    EXPECT_EQ(image[i + 2], 0u);
                    EXPECT_EQ(image[i + 3], 255u);
                }
            gx2Stream().clear();
            record("GX2CopyColorBufferToScanBuffer", {0x2800F000, 1});
            replay.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ((std::array{replay.framebuffer()[0], replay.framebuffer()[1], replay.framebuffer()[2], replay.framebuffer()[3]}),
                      (std::array<std::uint8_t, 4>{0, 0, 255, 255}));
        }
}

TEST_F(Gx2CaptureTest, DirectVertexArraysAreReusedUntilGuestVertexBytesChange)
{
    using namespace Core::Gfx;
    if (!std::getenv("WEMU_TEST_VULKAN"))
        GTEST_SKIP();
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000, INDEX = 0x28011000;
    constexpr unsigned COLOR = 0x28009000, IMAGE = 0x28040000, UNIFORM = 0x28012000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0x40, 1);
    cpu->m_memory.write<unsigned>(VS + 0x44, 0);
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    // Position from attribute 0, parameter 0 from c0.
    std::vector<unsigned> vertex{3,
                                 (8u << 26) | (3u << 18),
                                 60u | (1u << 13) | (1u << 15),
                                 (Latte::CF_EXP << 23) | 0x688u,
                                 (2u << 13) | (2u << 15),
                                 (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u};
    for (unsigned c = 0; c < 4; ++c) {
        vertex.push_back(256u | (c << 10) | (c == 3 ? 0x80000000u : 0u));
        vertex.push_back((Latte::OP2_MOV << 7) | 16u | (2u << 21) | (c << 29));
    }
    const std::vector<unsigned> pixel{0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u};
    for (const auto &[header, offset, pointer, words]: {std::tuple{VS, 0xD0u, VSP, vertex}, std::tuple{PS, 0xA4u, PSP, pixel}}) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    }
    const std::array<unsigned, 8> attribute{0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    for (unsigned i = 0; i < attribute.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attribute[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    const auto writeQuad = [&](float right) {
        const std::array<std::array<float, 4>, 4> vertices{{{-1, 1, 0, 1}, {right, 1, 0, 1}, {-1, -1, 0, 1}, {right, -1, 0, 1}}};
        for (unsigned v = 0; v < vertices.size(); ++v)
            for (unsigned c = 0; c < 4; ++c)
                cpu->m_memory.write<unsigned>(VERTS + v * 16 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    };
    // Enough indices for the conversion cache: the quad repeated twelve times.
    constexpr unsigned count = 72;
    const std::array<unsigned, 6> quad{0, 1, 2, 2, 1, 3};
    for (unsigned i = 0; i < count; ++i)
        cpu->m_memory.write<std::uint16_t>(INDEX + i * 2, quad[i % quad.size()]);
    surface(COLOR, IMAGE, 4 * 4 * 4, 4, 4, 4, 1);
    for (unsigned offset: {0x74u, 0x78u, 0x7Cu})
        cpu->m_memory.write<unsigned>(COLOR + offset, 0);
    for (unsigned c = 0; c < 4; ++c)
        cpu->m_memory.write<unsigned>(UNIFORM + c * 4, std::bit_cast<unsigned>(c == 1 || c == 3 ? 1.f : 0.f));
    Gx2Replayer reference, native;
    const auto backend = std::make_shared<VulkanRasterBackend>(true, true);
    native.setRasterBackend(backend);
    native.setNativeVerificationInterval(0);
    const auto frame = [&](bool repeat = false) {
        gx2Stream().clear();
        cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[3] = cpu->m_fpr[4] = 0;
        record("GX2ClearColor", {COLOR});
        record("GX2SetFetchShader", {FETCH});
        record("GX2SetVertexShader", {VS});
        record("GX2SetPixelShader", {PS});
        record("GX2SetAttribBuffer", {0, 64, 16, VERTS});
        record("GX2SetColorBuffer", {COLOR, 0});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        cpu->m_fpr[3] = cpu->m_fpr[4] = 4;
        record("GX2SetViewport", {});
        record("GX2SetVertexUniformReg", {0, 4, UNIFORM});
        record("GX2DrawIndexedEx", {4, count, 4, INDEX, 0, 1});
        if (repeat)
            record("GX2DrawIndexedEx", {4, count, 4, INDEX, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
    };
    // Only deferred direct rendering keeps the arrays on the GPU between draws.
    const auto *deferred = std::getenv("WEMU_NATIVE_DEFER_READBACK");
    const unsigned resident = deferred && std::string_view(deferred) == "1" ? 1 : 0;
    writeQuad(1);
    frame();
    ASSERT_EQ(backend->completedDraws(), 1u) << backend->lastError();
    EXPECT_EQ(native.framebuffer(), reference.framebuffer());
    // A draw is cached from its second sighting and moves to the GPU once reused.
    frame();
    EXPECT_EQ(native.directVertexReuses(), 0u);
    frame();
    EXPECT_EQ(native.directVertexReuses(), 1u);
    EXPECT_EQ(backend->residentVertexHits(), 0u);
    frame();
    EXPECT_EQ(native.directVertexReuses(), 2u);
    EXPECT_EQ(backend->residentVertexHits(), resident);
    EXPECT_EQ(native.framebuffer(), reference.framebuffer());
    // Narrowing the quad in guest memory must reach the GPU despite unchanged indices.
    writeQuad(0);
    frame();
    EXPECT_EQ(backend->completedDraws(), 5u) << backend->lastError();
    EXPECT_EQ(native.directVertexReuses(), 2u);
    EXPECT_EQ(backend->residentVertexHits(), resident);
    EXPECT_EQ(native.framebuffer(), reference.framebuffer());
    const auto &fb = native.framebuffer();
    EXPECT_NE(std::vector(fb.begin(), fb.begin() + 4), std::vector(fb.end() - 4, fb.end()));
    // A pose that changes every frame must still reuse its conversion in a later pass.
    // Earlier admission policy permanently abandoned such geometry after four changes.
    // Every pose is new content: earlier ones stay cached by content and would hit twice.
    for (unsigned pose = 0; pose < 10; ++pose) {
        writeQuad(float(pose + 1) / 16);
        const auto hits = native.directVertexReuses();
        frame(true);
        EXPECT_EQ(native.directVertexReuses(), hits + 1);
        EXPECT_EQ(native.framebuffer(), reference.framebuffer());
    }
    // A stream-output pass can replace a cached mesh between draws in the same frame.
    constexpr unsigned STREAM_VS = 0x28014000, STREAM_PROGRAM = 0x28015000, STREAM_BUFFER = 0x28016000, STREAM_INPUT = 0x28017000;
    for (unsigned off = 0; off < 0x200; off += 4)
        cpu->m_memory.write<unsigned>(STREAM_VS + off, 0);
    cpu->m_memory.write<unsigned>(STREAM_PROGRAM, std::byteswap(1u << 15));
    cpu->m_memory.write<unsigned>(STREAM_PROGRAM + 4, std::byteswap((0x20u << 23) | (1u << 21) | (15u << 12) | 3u));
    cpu->m_memory.write<unsigned>(STREAM_VS + 0xD0, 8);
    cpu->m_memory.write<unsigned>(STREAM_VS + 0xD4, STREAM_PROGRAM);
    cpu->m_memory.write<unsigned>(STREAM_VS + 0x40, 1);
    cpu->m_memory.write<unsigned>(STREAM_VS + 0x110, 1);
    cpu->m_memory.write<unsigned>(STREAM_VS + 0x114, 16);
    for (unsigned off = 0; off < 32; off += 4)
        cpu->m_memory.write<unsigned>(STREAM_BUFFER + off, 0);
    cpu->m_memory.write<unsigned>(STREAM_BUFFER, 64);
    cpu->m_memory.write<unsigned>(STREAM_BUFFER + 4, VERTS);
    // Stream exports use GPU little-endian bytes, including the graphics fetch afterwards.
    cpu->m_memory.write<unsigned>(ATTRS + 7 * 4, 0);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    const auto gpuQuad = [&](unsigned address, float right) {
        const std::array<std::array<float, 4>, 4> vertices{{{-1, 1, 0, 1}, {right, 1, 0, 1}, {-1, -1, 0, 1}, {right, -1, 0, 1}}};
        for (unsigned v = 0; v < vertices.size(); ++v)
            for (unsigned c = 0; c < 4; ++c)
                cpu->m_memory.write<unsigned>(address + v * 16 + c * 4, std::byteswap(std::bit_cast<unsigned>(vertices[v][c])));
    };
    gpuQuad(VERTS, 0);
    gpuQuad(STREAM_INPUT, 1);
    frame();
    frame();
    gx2Stream().clear();
    cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[3] = cpu->m_fpr[4] = 0;
    record("GX2ClearColor", {COLOR});
    record("GX2SetScissor", {0, 0, 2, 4});
    record("GX2DrawIndexedEx", {4, count, 4, INDEX, 0, 1});
    record("GX2SetVertexShader", {STREAM_VS});
    record("GX2SetAttribBuffer", {0, 64, 16, STREAM_INPUT});
    record("GX2SetStreamOutBuffer", {0, STREAM_BUFFER});
    record("GX2SetStreamOutContext", {0, STREAM_BUFFER, 1});
    record("GX2SetStreamOutEnable", {1});
    gx2Stream().push(Gx2Command{Gx2Cmd::SetRasterizerClipControl, {0, 1, 0}});
    record("GX2DrawEx", {1, 4, 0, 1});
    record("GX2SetStreamOutEnable", {0});
    gx2Stream().push(Gx2Command{Gx2Cmd::SetRasterizerClipControl, {1, 1, 0}});
    record("GX2SetVertexShader", {VS});
    record("GX2SetAttribBuffer", {0, 64, 16, VERTS});
    record("GX2SetScissor", {2, 0, 2, 4});
    record("GX2DrawIndexedEx", {4, count, 4, INDEX, 0, 1});
    record("GX2DrawIndexedEx", {4, count, 4, INDEX, 0, 1});
    record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
    gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
    reference.replay(gx2Stream(), &cpu->m_memory);
    gpuQuad(VERTS, 0);
    const auto hits = native.directVertexReuses();
    native.replay(gx2Stream(), &cpu->m_memory);
    EXPECT_EQ(native.directVertexReuses(), hits + 2);
    EXPECT_EQ(native.framebuffer(), reference.framebuffer());
    EXPECT_EQ(native.framebuffer()[3 * 4 + 1], 255); // New geometry reaches the right-hand scissor.
}

TEST_F(Gx2CaptureTest, IndexedVertexReusePreservesParametersAndRefreshesEachDraw)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000, INDEX = 0x28011000;
    constexpr unsigned COLOR = 0x28009000, IMAGE = 0x28040000, UNIFORM = 0x28012000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0x40, 1);
    cpu->m_memory.write<unsigned>(VS + 0x44, 0);
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    std::vector<unsigned> vertex{3,
                                 (8u << 26) | (3u << 18),
                                 60u | (1u << 13) | (1u << 15),
                                 (Latte::CF_EXP << 23) | 0x688u,
                                 (2u << 13) | (2u << 15),
                                 (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u};
    for (unsigned c = 0; c < 4; ++c) {
        vertex.push_back(256u | (c << 10) | (c == 3 ? 0x80000000u : 0u));
        vertex.push_back((Latte::OP2_MOV << 7) | 16u | (2u << 21) | (c << 29));
    }
    const std::vector<unsigned> pixel{0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u};
    for (const auto &[header, offset, pointer, words]: {std::tuple{VS, 0xD0u, VSP, vertex}, std::tuple{PS, 0xA4u, PSP, pixel}}) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    }
    const std::array<unsigned, 8> attribute{0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    for (unsigned i = 0; i < attribute.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attribute[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    const std::array<std::array<float, 4>, 4> vertices{{{-1, 1, 0, 1}, {1, 1, 0, 1}, {-1, -1, 0, 1}, {1, -1, 0, 1}}};
    for (unsigned v = 0; v < vertices.size(); ++v)
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(VERTS + v * 16 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    const std::array<unsigned, 6> indices{0, 1, 2, 2, 1, 3};
    for (unsigned i = 0; i < indices.size(); ++i)
        cpu->m_memory.write<std::uint16_t>(INDEX + i * 2, indices[i]);
    surface(COLOR, IMAGE, 4 * 4 * 4, 4, 4, 4, 1);
    for (unsigned offset: {0x74u, 0x78u, 0x7Cu})
        cpu->m_memory.write<unsigned>(COLOR + offset, 0);
    Gx2Replayer cached, uncached;
    cached.setRasterWorkerCount(1);
    uncached.setRasterWorkerCount(1);
    uncached.setVertexCacheEnabled(false);
    for (unsigned pass = 0; pass < 2; ++pass) {
        gx2Stream().clear();
        record("GX2SetFetchShader", {FETCH});
        record("GX2SetVertexShader", {VS});
        record("GX2SetPixelShader", {PS});
        record("GX2SetAttribBuffer", {0, 64, 16, VERTS});
        record("GX2SetColorBuffer", {COLOR, 0});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 4;
        record("GX2SetViewport", {});
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(UNIFORM + c * 4, std::bit_cast<unsigned>(c == pass || c == 3 ? 1.f : 0.f));
        record("GX2SetVertexUniformReg", {0, 4, UNIFORM});
        record("GX2DrawIndexedEx", {4, 6, 4, INDEX, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        cached.replay(gx2Stream(), &cpu->m_memory);
        uncached.replay(gx2Stream(), &cpu->m_memory);
        EXPECT_EQ(cached.framebuffer(), uncached.framebuffer());
        EXPECT_EQ(cached.framebuffer()[pass], 255u);
        EXPECT_EQ(cached.framebuffer()[1 - pass], 0u);
        // Triangle assembly shades each distinct index once, so the shared corners of the
        // quad never reach the per-draw vertex cache, which stays a fallback.
        EXPECT_EQ(cached.vertexShaderExecutions(), 4u * (pass + 1));
        EXPECT_EQ(cached.vertexShaderCacheHits(), 0u);
        EXPECT_EQ(uncached.vertexShaderExecutions(), 4u * (pass + 1));
    }

    // Hidden triangle meshes must preserve the target and avoid executing their
    // vertex shaders. Point primitives ignore face culling and still render.
    const auto originalFrame = cached.framebuffer();
    const auto executions = cached.vertexShaderExecutions();
    gx2Stream().clear();
    record("GX2SetCullOnlyControl", {0, 1, 1});
    for (unsigned c = 0; c < 4; ++c)
        cpu->m_memory.write<unsigned>(UNIFORM + c * 4, std::bit_cast<unsigned>(c == 2 || c == 3 ? 1.f : 0.f));
    record("GX2SetVertexUniformReg", {0, 4, UNIFORM});
    record("GX2DrawIndexedEx", {4, 6, 4, INDEX, 0, 1});
    record("GX2DrawEx", {0x13, 4, 0, 1});
    record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
    gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
    cached.replay(gx2Stream(), &cpu->m_memory);
    EXPECT_EQ(cached.vertexShaderExecutions(), executions);
    EXPECT_EQ(cached.framebuffer(), originalFrame);
    gx2Stream().clear();
    record("GX2DrawEx", {1, 1, 0, 1});
    record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
    gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
    cached.replay(gx2Stream(), &cpu->m_memory);
    EXPECT_EQ(cached.vertexShaderExecutions(), executions + 1);
    EXPECT_EQ(cached.framebuffer()[2], 255);
    EXPECT_EQ(cached.framebuffer()[1], 0);
    gx2Stream().clear();
    record("GX2SetCullOnlyControl", {0, 0, 0});
    cached.replay(gx2Stream(), &cpu->m_memory);

    // A ground triangle crosses the eye plane. Its visible half belongs below
    // the horizon; dividing the negative-W vertex first paints the upper half.
    surface(COLOR, IMAGE, 8 * 8 * 4, 8, 8, 8, 1);
    for (bool whollyBehind: {false, true}) {
        SCOPED_TRACE(whollyBehind);
        const std::array<std::array<float, 4>, 3> ground{
                {{-1, -.5f, 0, whollyBehind ? -1.f : 1.f}, {1, -.5f, 0, whollyBehind ? -1.f : 1.f}, {0, -.5f, 0, -1}}};
        for (unsigned v = 0; v < ground.size(); ++v)
            for (unsigned c = 0; c < 4; ++c)
                cpu->m_memory.write<unsigned>(VERTS + v * 16 + c * 4, std::bit_cast<unsigned>(ground[v][c]));
        gx2Stream().clear();
        record("GX2SetFetchShader", {FETCH});
        record("GX2SetVertexShader", {VS});
        record("GX2SetPixelShader", {PS});
        record("GX2SetAttribBuffer", {0, 64, 16, VERTS});
        record("GX2SetColorBuffer", {COLOR, 0});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 1;
        record("GX2ClearColor", {COLOR});
        cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
        record("GX2SetViewport", {});
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(UNIFORM + c * 4, std::bit_cast<unsigned>(c == 0 || c == 3 ? 1.f : 0.f));
        record("GX2SetVertexUniformReg", {0, 4, UNIFORM});
        record("GX2DrawEx", {4, 3, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        cached.replay(gx2Stream(), &cpu->m_memory);
        for (unsigned y = 0; y < 8; ++y)
            for (unsigned x = 1; x < 7; ++x) {
                const auto offset = scanOffset(x, y, 8, 8);
                EXPECT_EQ(cached.framebuffer()[offset], !whollyBehind && y >= 6 ? 255 : 0) << x << ',' << y;
                EXPECT_EQ(cached.framebuffer()[offset + 2], whollyBehind || y < 6 ? 255 : 0) << x << ',' << y;
            }
        if (std::getenv("WEMU_TEST_VULKAN")) {
            auto backend = std::make_shared<VulkanRasterBackend>(true, true);
            Gx2Replayer native;
            native.setRasterBackend(backend);
            native.setNativeVerificationInterval(1);
            native.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ(native.framebuffer(), cached.framebuffer());
            EXPECT_EQ(native.differingNativeDraws(), 0u);
            // Vertex programs run on the GPU, which clips the wholly hidden triangle itself.
            EXPECT_EQ(backend->completedDraws(), 1u) << backend->lastError();
        }
    }
}

TEST_F(Gx2CaptureTest, ShaderResourceQueriesReturnHeaderCounts)
{
    constexpr unsigned header = 0x28005000;
    for (unsigned resources: {0u, 0x80004B1Cu, 0xFFFFFFFFu}) {
        cpu->m_memory.write<unsigned>(header, resources);
        for (const char *name: {"GX2GetPixelShaderGPRs", "GX2GetVertexShaderGPRs", "GX2GetGeometryShaderGPRs"}) {
            cpu->m_gpr[3] = header;
            call(name);
            EXPECT_EQ(cpu->m_gpr[3], resources & 0xFF);
        }
        for (const char *name: {"GX2GetPixelShaderStackEntries", "GX2GetVertexShaderStackEntries", "GX2GetGeometryShaderStackEntries"}) {
            cpu->m_gpr[3] = header;
            call(name);
            EXPECT_EQ(cpu->m_gpr[3], (resources >> 8) & 0xFF);
        }
    }
    EXPECT_TRUE(Core::Gfx::gx2Stream().commands().empty());
}

TEST_F(Gx2CaptureTest, RecordingAdditionalListsPreservesLiveShaderBindings)
{
    using namespace Core::Gfx;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    constexpr unsigned first = 0x28001000, shader = 0x28002000;
    record("GX2BeginDisplayListEx", {first, 256, 0});
    record("GX2SetVertexShader", {shader});
    record("GX2EndDisplayList", {first});
    const auto firstSize = cpu->m_gpr[3];
    for (unsigned i = 0; i < 8193; ++i) {
        const unsigned buffer = 0x28100000 + i * 256;
        record("GX2BeginDisplayListEx", {buffer, 256, 0});
        record("GX2SetPixelShader", {shader + 0x100});
        record("GX2EndDisplayList", {buffer});
    }
    gx2Stream().clear();
    record("GX2CallDisplayList", {first, firstSize});
    ASSERT_EQ(gx2Stream().commands().size(), 1u);
    EXPECT_EQ(gx2Stream().commands()[0].type, Gx2Cmd::SetVertexShader);
    EXPECT_EQ(gx2Stream().commands()[0].gpr[0], shader);
    // Flushes of rendered surfaces keep their place among the commands; others do not matter.
    gx2Stream().clear();
    record("GX2Invalidate", {0x8, 0, 0xFFFFFFFFu});
    EXPECT_TRUE(gx2Stream().commands().empty());
    record("GX2Invalidate", {0x12, 0x20000000, 0x1000});
    record("GX2DrawDone", {});
    ASSERT_EQ(gx2Stream().commands().size(), 2u);
    EXPECT_EQ(gx2Stream().commands()[0].type, Gx2Cmd::Invalidate);
    EXPECT_EQ(gx2Stream().commands()[0].gpr[1], 0x20000000u);
    EXPECT_EQ(gx2Stream().commands()[1].type, Gx2Cmd::Invalidate);
    gx2Stream().clear();
    record("GX2BeginDisplayListEx", {first, 256, 0});
    record("GX2SetPixelShader", {shader + 0x200});
    record("GX2EndDisplayList", {first});
    record("GX2CallDisplayList", {first, cpu->m_gpr[3]});
    ASSERT_EQ(gx2Stream().commands().size(), 1u);
    EXPECT_EQ(gx2Stream().commands()[0].type, Gx2Cmd::SetPixelShader);
    EXPECT_EQ(gx2Stream().commands()[0].gpr[0], shader + 0x200);
}

TEST_F(Gx2CaptureTest, CurrentDisplayListReportsCapacityWithoutClobberingInactiveOutputs)
{
    constexpr unsigned buffer = 0x28001000, output = 0x28002000;
    const auto query = [&] {
        cpu->m_gpr[3] = output;
        cpu->m_gpr[4] = output + 4;
        call("GX2GetCurrentDisplayList");
        return cpu->m_gpr[3];
    };
    cpu->m_memory.write<unsigned>(output, 0x12345678);
    cpu->m_memory.write<unsigned>(output + 4, 0xABCDEF);
    EXPECT_EQ(query(), 0u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output), 0x12345678u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output + 4), 0xABCDEFu);
    cpu->m_gpr[3] = buffer;
    cpu->m_gpr[4] = 1024;
    call("GX2BeginDisplayListEx");
    EXPECT_EQ(query(), 1u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output), buffer);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output + 4), 1024u);
    call("GX2SetPixelShader");
    EXPECT_EQ(query(), 1u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(output + 4), 1024u);
    cpu->m_gpr[3] = buffer;
    call("GX2EndDisplayList");
    EXPECT_EQ(cpu->m_gpr[3], 64u); // Used bytes remain a separate EndDisplayList result.
}

TEST_F(Gx2CaptureTest, CopiedDisplayListsKeepSnapshotsAndRejectPartialOrOverwrittenCopies)
{
    using namespace Core::Gfx;
    RegisterLibcFunctions();
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (auto value: args)
            cpu->m_gpr[reg++] = value;
        call(name);
    };
    constexpr unsigned source = 0x28300000, copy = 0x28301000, partial = 0x28302000, shader = 0x28005000;
    record("GX2BeginDisplayListEx", {source, 256, 0});
    record("GX2SetPixelShader", {shader});
    record("GX2EndDisplayList", {source});
    const auto bytes = cpu->m_gpr[3];
    record("memcpy", {copy, source, bytes});
    record("memcpy", {partial, source, bytes - 1});
    record("GX2BeginDisplayListEx", {source, 256, 0});
    record("GX2SetVertexShader", {shader});
    record("GX2EndDisplayList", {source});
    gx2Stream().clear();
    record("GX2CallDisplayList", {copy, bytes});
    record("GX2CallDisplayList", {source, bytes});
    record("GX2CallDisplayList", {partial, bytes});
    ASSERT_EQ(gx2Stream().size(), 2u);
    EXPECT_EQ(gx2Stream().commands()[0].type, Gx2Cmd::SetPixelShader);
    EXPECT_EQ(gx2Stream().commands()[1].type, Gx2Cmd::SetVertexShader);
    gx2Stream().clear();
    record("memcpy", {copy, source, 0});
    record("GX2CallDisplayList", {copy, bytes});
    ASSERT_EQ(gx2Stream().size(), 1u);
    record("memset", {copy, 0, 4});
    gx2Stream().clear();
    record("GX2CallDisplayList", {copy, bytes});
    EXPECT_TRUE(gx2Stream().commands().empty());
    ReleaseGx2HostResources();
    record("GX2CallDisplayList", {source, bytes});
    EXPECT_TRUE(gx2Stream().commands().empty());
}

TEST_F(Gx2CaptureTest, IndependentColorAttachmentsReceiveDistinctBurstOutputs)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000;
    constexpr unsigned COLOR = 0x28009000, SECOND = 0x2800A000, DEPTH = 0x2800B000, TEXTURE = 0x2800C000;
    constexpr unsigned SAMPLING_PS = 0x2800D000, SAMPLING_PSP = 0x2800E000, COLOR_IMAGE = 0x28040000, SECOND_IMAGE = 0x28050000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    const std::array<unsigned, 8> attrs{0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    for (unsigned i = 0; i < attrs.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attrs[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    const std::array<std::array<float, 4>, 3> vertices{{{-1, 1, 0, 1}, {3, 1, 0, 1}, {-1, -3, 0, 1}}};
    for (unsigned v = 0; v < vertices.size(); ++v)
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(VERTS + v * 16 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF00);
    cpu->m_memory.write<unsigned>(VS + 0x14, 0xFFFFFFFF);
    cpu->m_memory.write<unsigned>(VS + 0x18, 0xFFFFFFFF);
    const std::array<unsigned, 2> vertex{60u | (1u << 13) | (1u << 15), (0x28u << 23) | (1u << 21) | 0x688u};
    std::vector<unsigned> pixel{2, (8u << 26) | (7u << 18), 0, (0x28u << 23) | (1u << 21) | (1u << 17) | 0x688u};
    for (unsigned reg = 0; reg < 2; ++reg)
        for (unsigned c = 0; c < 4; ++c) {
            pixel.push_back((c == reg || c == 3 ? 249u : 248u) | (c == 3 ? 1u << 31 : 0));
            pixel.push_back(16u | (0x19u << 7) | (reg << 21) | (c << 29));
        }
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(ptr + i * 4, std::byteswap(words[i]));
    };
    // Export 1 reads red from the original black attachment. Drawing export 0
    // first would replace that red component with one and turn green into yellow.
    std::vector<unsigned> sampling{12, (1u << 23) | (1u << 10), 3, (8u << 26) | (7u << 18), 0, (0x28u << 23) | (1u << 21) | (1u << 17) | 0x688u};
    sampling.insert(sampling.end(), pixel.begin() + 4, pixel.end());
    sampling[6 + 1 * 2] = 6u | (1u << 10); // MOV r0.y, r6.y from the second attachment
    sampling[6 + 8] = 5u; // MOV r1.x, r5.x
    sampling.resize(24);
    sampling.insert(sampling.end(), {0x10u, 5u | (0x688u << 9) | 0xF0000000u, 1u << 23, 0u});
    sampling.insert(sampling.end(), {0x110u, 6u | (0x688u << 9) | 0xF0000000u, (1u << 23) | (1u << 15), 0u});
    for (unsigned i = 0; i < 0x200; i += 4)
        cpu->m_memory.write<unsigned>(SAMPLING_PS + i, 0);
    shader(VS, 0xD0, VSP, vertex);
    shader(PS, 0xA4, PSP, pixel);
    shader(SAMPLING_PS, 0xA4, SAMPLING_PSP, sampling);
    surface(COLOR, COLOR_IMAGE, 256, 8, 8, 8, 1);
    surface(SECOND, SECOND_IMAGE, 256, 8, 8, 8, 1);
    for (const auto header: {COLOR, SECOND}) {
        cpu->m_memory.write<unsigned>(header + 0x74, 0);
        cpu->m_memory.write<unsigned>(header + 0x78, 0);
        cpu->m_memory.write<unsigned>(header + 0x7C, 1);
    }
    surface(DEPTH, 0x28060000, 256, 8, 8, 8, 0);
    cpu->m_memory.write<unsigned>(DEPTH + 0x14, 0x80E);
    // With LESS and writes enabled (mode 3), passing the first attachment's
    // updated depth to the second pass would incorrectly reject every pixel.
    // Both passes must sample the initial colors, including with depth writes.
    for (const auto [depthMode, overlap, sampled]: {std::tuple{0u, 0u, false},
                                                    {1u, 0u, false},
                                                    {2u, 0u, false},
                                                    {3u, 0u, false},
                                                    {0u, COLOR_IMAGE, false},
                                                    {0u, SECOND_IMAGE, false},
                                                    {3u, COLOR_IMAGE, true},
                                                    {0u, COLOR_IMAGE, true}}) {
        SCOPED_TRACE(depthMode);
        SCOPED_TRACE(overlap);
        SCOPED_TRACE(sampled);
        gx2Stream().clear();
        for (const auto header: {COLOR, SECOND}) {
            for (unsigned c = 1; c <= 4; ++c)
                cpu->m_fpr[c] = 0;
            record("GX2ClearColor", {header});
        }
        record("GX2SetColorBuffer", {COLOR, 0});
        record("GX2SetColorBuffer", {SECOND, 1});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        record("GX2SetTargetChannelMasks", {15, 15, 0, 0, 0, 0, 0, 0});
        if (depthMode) {
            cpu->m_fpr[1] = depthMode == 2 ? .25 : 1.; // geometry lies at window depth 0.5
            record("GX2ClearDepthStencilEx", {DEPTH, 0, 1});
            record("GX2SetDepthBuffer", {DEPTH});
            record("GX2SetDepthOnlyControl", {1, depthMode == 3, depthMode == 1 ? 3u : 1u});
        } else
            record("GX2SetDepthOnlyControl", {0, 0, 1});
        cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
        cpu->m_fpr[5] = 0;
        cpu->m_fpr[6] = 1;
        record("GX2SetViewport", {});
        record("GX2SetFetchShader", {FETCH});
        record("GX2SetVertexShader", {VS});
        record("GX2SetPixelShader", {sampled ? SAMPLING_PS : PS});
        if (overlap) {
            surface(TEXTURE, overlap, 256, 8, 8, 8, 1);
            cpu->m_memory.write<unsigned>(TEXTURE + 0x78, 1);
            cpu->m_memory.write<unsigned>(TEXTURE + 0x80, 1);
            record("GX2SetPixelTexture", {TEXTURE, 0});
            if (sampled) {
                constexpr unsigned secondTexture = 0x2800F000;
                surface(secondTexture, SECOND_IMAGE, 256, 8, 8, 8, 1);
                cpu->m_memory.write<unsigned>(secondTexture + 0x78, 1);
                cpu->m_memory.write<unsigned>(secondTexture + 0x80, 1);
                record("GX2SetPixelTexture", {secondTexture, 1});
            }
        }
        record("GX2SetAttribBuffer", {0, 48, 16, VERTS});
        record("GX2DrawEx", {4, 3, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
        const auto captured = gx2Stream();
        for (bool native: {false, true}) {
            if (native && !std::getenv("WEMU_TEST_VULKAN"))
                continue;
            Gx2Replayer replay;
            auto backend = std::make_shared<VulkanRasterBackend>(true, true);
            if (native)
                replay.setRasterBackend(backend);
            replay.setNativeVerificationInterval(1);
            replay.replay(captured, &cpu->m_memory);
            const bool drawn = depthMode != 2;
            EXPECT_EQ((std::array{replay.framebuffer()[0], replay.framebuffer()[1], replay.framebuffer()[2], replay.framebuffer()[3]}),
                      (drawn ? std::array<std::uint8_t, 4>{255, 0, 0, 255} : std::array<std::uint8_t, 4>{}));
            if (native) {
                EXPECT_EQ(backend->completedDraws(), 2u) << backend->lastError();
                EXPECT_EQ(replay.differingNativeDraws(), 0u);
            }
            gx2Stream().clear();
            record("GX2CopyColorBufferToScanBuffer", {SECOND, 1});
            replay.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ((std::array{replay.framebuffer()[0], replay.framebuffer()[1], replay.framebuffer()[2], replay.framebuffer()[3]}),
                      (drawn ? std::array<std::uint8_t, 4>{0, 255, 0, 255} : std::array<std::uint8_t, 4>{}));
        }
    }
}

TEST_F(Gx2CaptureTest, DisabledZClippingKeepsGeometryInFrontOfTheNearPlane)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000, COLOR = 0x28009000, DEPTH = 0x2800B000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    const std::array<unsigned, 8> attrs{0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    for (unsigned i = 0; i < attrs.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attrs[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    // A full-target triangle at clip z = -3w: window depth -1, in front of the near plane.
    const std::array<std::array<float, 4>, 3> vertices{{{-1, 1, -3, 1}, {3, 1, -3, 1}, {-1, -3, -3, 1}}};
    for (unsigned v = 0; v < vertices.size(); ++v)
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(VERTS + v * 16 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF00);
    cpu->m_memory.write<unsigned>(VS + 0x14, 0xFFFFFFFF);
    cpu->m_memory.write<unsigned>(VS + 0x18, 0xFFFFFFFF);
    const std::array<unsigned, 2> vertex{60u | (1u << 13) | (1u << 15), (0x28u << 23) | (1u << 21) | 0x688u};
    std::vector<unsigned> pixel{2, (8u << 26) | (3u << 18), 0, (0x28u << 23) | (1u << 21) | 0x688u}; // R0 = red, exported
    for (unsigned c = 0; c < 4; ++c) {
        pixel.push_back((c == 0 || c == 3 ? 249u : 248u) | (c == 3 ? 1u << 31 : 0));
        pixel.push_back(16u | (0x19u << 7) | (c << 29));
    }
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(ptr + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP, vertex);
    shader(PS, 0xA4, PSP, pixel);
    surface(COLOR, 0x28040000, 256, 8, 8, 8, 1);
    cpu->m_memory.write<unsigned>(COLOR + 0x74, 0);
    cpu->m_memory.write<unsigned>(COLOR + 0x78, 0);
    cpu->m_memory.write<unsigned>(COLOR + 0x7C, 1);
    surface(DEPTH, 0x28060000, 256, 8, 8, 8, 0);
    cpu->m_memory.write<unsigned>(DEPTH + 0x14, 0x80E);
    gx2Stream().clear();
    for (unsigned c = 1; c <= 4; ++c)
        cpu->m_fpr[c] = 0;
    record("GX2ClearColor", {COLOR});
    record("GX2SetColorBuffer", {COLOR, 0});
    record("GX2SetColorControl", {0xCC, 0, 0, 1});
    record("GX2SetTargetChannelMasks", {15, 0, 0, 0, 0, 0, 0, 0});
    cpu->m_fpr[1] = .25;
    record("GX2ClearDepthStencilEx", {DEPTH, 0, 1});
    record("GX2SetDepthBuffer", {DEPTH});
    record("GX2SetDepthOnlyControl", {1, 1, 3}); // LEQUAL: the clamped depth 0 passes against 0.25
    record("GX2SetRasterizerClipControl", {1, 0});
    cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
    cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
    cpu->m_fpr[5] = 0;
    cpu->m_fpr[6] = 1;
    record("GX2SetViewport", {});
    record("GX2SetFetchShader", {FETCH});
    record("GX2SetVertexShader", {VS});
    record("GX2SetPixelShader", {PS});
    record("GX2SetAttribBuffer", {0, 48, 16, VERTS});
    record("GX2DrawEx", {4, 3, 0, 1});
    record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
    const auto captured = gx2Stream();
    for (bool native: {false, true}) {
        if (native && !std::getenv("WEMU_TEST_VULKAN"))
            continue;
        SCOPED_TRACE(native);
        Gx2Replayer replay;
        auto backend = std::make_shared<VulkanRasterBackend>(true, true);
        if (native)
            replay.setRasterBackend(backend);
        replay.setNativeVerificationInterval(1);
        replay.replay(captured, &cpu->m_memory);
        EXPECT_EQ((std::array{replay.framebuffer()[0], replay.framebuffer()[1], replay.framebuffer()[2], replay.framebuffer()[3]}),
                  (std::array<std::uint8_t, 4>{255, 0, 0, 255}));
        if (native) {
            EXPECT_EQ(backend->completedDraws(), 1u) << backend->lastError();
            EXPECT_EQ(replay.differingNativeDraws(), 0u);
        }
    }
}

TEST_F(Gx2CaptureTest, AttributeFetchesAreBoundedByElementStartNotByteExtent)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000, COLOR = 0x28009000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    // 32_32_32_32 positions with W forced to 1, read from a 12-byte stride: the last vertex's
    // fourth float lies past the declared 36-byte buffer, as in MK8's course geometry.
    const std::array<unsigned, 8> attrs{0, 0, 0, 0x813, 0, 0, 0x00010205, 3};
    for (unsigned i = 0; i < attrs.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attrs[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    const std::array<std::array<float, 3>, 3> vertices{{{-1, 1, 0}, {3, 1, 0}, {-1, -3, 0}}};
    for (unsigned v = 0; v < vertices.size(); ++v)
        for (unsigned c = 0; c < 3; ++c)
            cpu->m_memory.write<unsigned>(VERTS + v * 12 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    cpu->m_memory.write<unsigned>(VERTS + 36, std::bit_cast<unsigned>(123.f)); // never selected
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF00);
    cpu->m_memory.write<unsigned>(VS + 0x14, 0xFFFFFFFF);
    cpu->m_memory.write<unsigned>(VS + 0x18, 0xFFFFFFFF);
    const std::array<unsigned, 2> vertex{60u | (1u << 13) | (1u << 15), (0x28u << 23) | (1u << 21) | 0x688u};
    // Export constant red: MOV R0, (1, 0, 0, 1).
    std::vector<unsigned> pixel{2, (8u << 26) | (3u << 18), 0, (0x28u << 23) | (1u << 21) | 0x688u};
    for (unsigned c = 0; c < 4; ++c) {
        pixel.push_back((c == 0 || c == 3 ? 249u : 248u) | (c == 3 ? 1u << 31 : 0));
        pixel.push_back(16u | (0x19u << 7) | (c << 29));
    }
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(ptr + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP, vertex);
    shader(PS, 0xA4, PSP, pixel);
    surface(COLOR, 0x28040000, 256, 8, 8, 8, 1);
    for (unsigned c = 1; c <= 4; ++c)
        cpu->m_fpr[c] = 0;
    record("GX2ClearColor", {COLOR});
    record("GX2SetColorBuffer", {COLOR, 0});
    record("GX2SetColorControl", {0xCC, 0, 0, 1});
    record("GX2SetTargetChannelMasks", {15, 0, 0, 0, 0, 0, 0, 0});
    cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
    cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
    cpu->m_fpr[5] = 0;
    cpu->m_fpr[6] = 1;
    record("GX2SetViewport", {});
    record("GX2SetFetchShader", {FETCH});
    record("GX2SetVertexShader", {VS});
    record("GX2SetPixelShader", {PS});
    record("GX2SetAttribBuffer", {0, 36, 12, VERTS});
    record("GX2DrawEx", {4, 3, 0, 1});
    record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
    const auto captured = gx2Stream();
    for (bool native: {false, true}) {
        if (native && !std::getenv("WEMU_TEST_VULKAN"))
            continue;
        SCOPED_TRACE(native);
        Gx2Replayer replay;
        auto backend = std::make_shared<VulkanRasterBackend>(true, true);
        if (native)
            replay.setRasterBackend(backend);
        replay.replay(captured, &cpu->m_memory);
        EXPECT_EQ((std::array{replay.framebuffer()[0], replay.framebuffer()[1], replay.framebuffer()[2], replay.framebuffer()[3]}),
                  (std::array<std::uint8_t, 4>{255, 0, 0, 255}));
    }
}

TEST_F(Gx2CaptureTest, PolygonRegisterCapturePreservesStackArgumentsAndRoundTrips)
{
    constexpr unsigned REG = 0x28001000, STACK = 0x28002000, OUT = 0x28003000;
    cpu->m_gpr[1] = STACK;
    const std::array<unsigned, 10> args{REG, 1, 0, 1, 1, 2, 1, 1, 0, 1};
    for (unsigned index = 0; index < args.size(); ++index)
        if (index < 8)
            cpu->m_gpr[index + 3] = args[index];
        else
            cpu->m_memory.write<unsigned>(STACK + 8 + (index - 8) * 4, args[index]);
    call("GX2InitPolygonControlReg");
    const auto word = 2u | 4u | (1u << 3) | (2u << 5) | (1u << 8) | (1u << 11) | (1u << 13);
    ASSERT_EQ(cpu->m_memory.read<unsigned>(REG), word);
    cpu->m_gpr[3] = REG;
    call("GX2SetPolygonControlReg");
    cpu->m_memory.write<unsigned>(REG, 0);
    ASSERT_EQ(Core::Gfx::gx2Stream().commands().back().type, Core::Gfx::Gx2Cmd::SetPolygonControl);
    EXPECT_EQ(Core::Gfx::gx2Stream().commands().back().gpr[0], word);
    cpu->m_memory.write<unsigned>(REG, word);
    cpu->m_gpr[3] = REG;
    for (unsigned index = 0; index < 9; ++index)
        if (index + 1 < 8)
            cpu->m_gpr[index + 4] = OUT + index * 4;
        else
            cpu->m_memory.write<unsigned>(STACK + 8 + (index + 1 - 8) * 4, OUT + index * 4);
    call("GX2GetPolygonControlReg");
    for (unsigned index = 0; index < 9; ++index)
        EXPECT_EQ(cpu->m_memory.read<unsigned>(OUT + index * 4), args[index + 1]);
    cpu->m_gpr[3] = 0;
    cpu->m_gpr[4] = 1;
    cpu->m_gpr[5] = 0;
    call("GX2SetCullOnlyControl");
    EXPECT_EQ(Core::Gfx::gx2Stream().commands().back().gpr[0], 1u);
    cpu->m_gpr[3] = 0;
    cpu->m_gpr[4] = 1;
    cpu->m_gpr[5] = 1;
    call("GX2SetRasterizerClipControlEx");
    const auto &clip = Core::Gfx::gx2Stream().commands().back();
    EXPECT_EQ(clip.type, Core::Gfx::Gx2Cmd::SetRasterizerClipControl);
    EXPECT_EQ((std::array{clip.gpr[0], clip.gpr[1], clip.gpr[2]}), (std::array{0u, 1u, 1u}));
}

TEST_F(Gx2CaptureTest, PolygonOffsetRegistersStoreScaledFieldsAndSnapshotValues)
{
    constexpr unsigned reg = 0x28080000, output = 0x28080100;
    const std::array<float, 5> values{7.5f, .125f, -3.25f, -.25f, .0625f};
    const std::array<unsigned, 5> fields{1, 0, 3, 2, 4};
    cpu->m_gpr[3] = reg;
    for (unsigned i = 0; i < values.size(); ++i)
        cpu->m_fpr[i + 1] = values[i];
    call("GX2InitPolygonOffsetReg");
    EXPECT_TRUE(Core::Gfx::gx2Stream().empty());
    for (unsigned i = 0; i < values.size(); ++i)
        EXPECT_FLOAT_EQ(std::bit_cast<float>(cpu->m_memory.read<unsigned>(reg + fields[i] * 4)), values[i] * ((i == 1 || i == 3) ? 16.f : 1.f));
    cpu->m_gpr[3] = reg;
    call("GX2SetPolygonOffsetReg");
    for (unsigned i = 0; i < values.size(); ++i)
        EXPECT_DOUBLE_EQ(Core::Gfx::gx2Stream().commands().back().fpr[i], values[i]);
    cpu->m_gpr[3] = reg;
    for (unsigned i = 0; i < values.size(); ++i)
        cpu->m_gpr[i + 4] = output + i * 4;
    call("GX2GetPolygonOffsetReg");
    for (unsigned i = 0; i < values.size(); ++i)
        EXPECT_FLOAT_EQ(std::bit_cast<float>(cpu->m_memory.read<unsigned>(output + i * 4)), values[i]);
    cpu->m_memory.write<unsigned>(reg, 0);
    for (unsigned i = 0; i < values.size(); ++i)
        EXPECT_DOUBLE_EQ(Core::Gfx::gx2Stream().commands().back().fpr[i], values[i]);
    call("GX2SetPolygonOffset");
    for (unsigned i = 0; i < values.size(); ++i)
        EXPECT_DOUBLE_EQ(Core::Gfx::gx2Stream().commands().back().fpr[i], values[i]);
}

TEST_F(Gx2CaptureTest, SignedBlockTexturesKeepNegativeValuesFilteringAndChangedBytes)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28001000, PS = 0x28002000, COLOR = 0x28003000, TEX = 0x28004000;
    constexpr unsigned VSP = 0x28010000, PSP = 0x28011000, VERTS = 0x28012000, IMAGE = 0x28040000, BLOCKS = 0x28080000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const auto shader = [&](unsigned header, unsigned offset, unsigned pointer, const std::vector<unsigned> &words) {
        for (unsigned i = 0; i < 0x200; i += 4)
            cpu->m_memory.write<unsigned>(header + i, 0);
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP,
           {60u | (1u << 13) | (1u << 15), (Latte::CF_EXP << 23) | 0x688u, (2u << 13) | (2u << 15),
            (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u});
    cpu->m_memory.write<unsigned>(VS + 0x40, 2);
    cpu->m_memory.write<unsigned>(VS + 0x44, 0);
    cpu->m_memory.write<unsigned>(VS + 0x48, 1);
    // Remap signed samples to visible UNORM. Prematurely clamping negative
    // texels would change both the endpoint and mixed-footprint expectations.
    std::vector<unsigned> pixel{3,        Latte::CF_TEX << 23,
                                5,        (8u << 26) | (4u << 18),
                                0,        (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u,
                                0x10,     0x30000000u | (0x688u << 9),
                                1u << 23, 0};
    for (unsigned channel = 0; channel < 4; ++channel) {
        pixel.push_back((channel << 10) | (Latte::SRC_HALF << 13) | (channel == 3 ? 0x80000000u : 0u));
        pixel.push_back(Latte::SRC_LITERAL | (Latte::OP3_MULADD << 13) | (channel << 29));
    }
    pixel.insert(pixel.end(), {std::bit_cast<unsigned>(.375f), 0});
    shader(PS, 0xA4, PSP, pixel);
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    const std::array<std::array<float, 4>, 6> corners{{{-1, 1, 0, 0}, {1, 1, 1, 0}, {-1, -1, 0, 1}, {1, 1, 1, 0}, {1, -1, 1, 1}, {-1, -1, 0, 1}}};
    for (unsigned i = 0; i < corners.size(); ++i) {
        const auto &v = corners[i];
        const std::array<float, 8> data{v[0], v[1], 0, 1, v[2], v[3], 0, 1};
        for (unsigned c = 0; c < data.size(); ++c)
            cpu->m_memory.write<unsigned>(VERTS + i * 32 + c * 4, std::bit_cast<unsigned>(data[c]));
    }
    for (const unsigned format: {0x234u, 0x235u}) {
        Gx2Replayer reference, native;
        std::shared_ptr<VulkanRasterBackend> backend;
        if (std::getenv("WEMU_TEST_VULKAN")) {
            backend = std::make_shared<VulkanRasterBackend>(true, true);
            native.setRasterBackend(backend);
            native.setNativeVerificationInterval(1);
        }
        const unsigned bytes = format == 0x234 ? 8 : 16;
        surface(COLOR, IMAGE, 8 * 4 * 4, 8, 4, 8, 1);
        surface(TEX, BLOCKS, bytes * 2, 8, 4, 2, 1);
        for (const unsigned header: {COLOR, TEX}) {
            cpu->m_memory.write<unsigned>(header + 0x74, 0);
            cpu->m_memory.write<unsigned>(header + 0x78, 1);
            cpu->m_memory.write<unsigned>(header + 0x7C, 0);
            cpu->m_memory.write<unsigned>(header + 0x80, 1);
        }
        // GX2ColorBuffer has mip/first-slice/count, unlike GX2Texture's
        // mip-first/mip-count/slice-first/slice-count descriptor.
        cpu->m_memory.write<unsigned>(COLOR + 0x78, 0);
        cpu->m_memory.write<unsigned>(COLOR + 0x7C, 1);
        cpu->m_memory.write<unsigned>(TEX + 0x14, format);
        cpu->m_memory.write<unsigned>(TEX + 0x84, 0x00010405);
        for (unsigned pass = 0; pass < 2; ++pass) {
            for (unsigned block = 0; block < 2; ++block) {
                for (unsigned i = 0; i < bytes; ++i)
                    cpu->m_memory.write<std::uint8_t>(BLOCKS + block * bytes + i, 0);
                cpu->m_memory.write<std::uint8_t>(BLOCKS + block * bytes, (block == 0) == bool(pass) ? 63 : 192); // +63 versus -64
                cpu->m_memory.write<std::uint8_t>(BLOCKS + block * bytes + 1, 0);
                if (bytes == 16) {
                    cpu->m_memory.write<std::uint8_t>(BLOCKS + block * bytes + 8, 63);
                    cpu->m_memory.write<std::uint8_t>(BLOCKS + block * bytes + 9, 192);
                }
            }
            for (unsigned i = 0; i < corners.size(); ++i)
                cpu->m_memory.write<unsigned>(VERTS + i * 32 + 16, std::bit_cast<unsigned>(corners[i][2] + (pass ? .0625f : 0.f)));
            gx2Stream().clear();
            record("GX2SetColorBuffer", {COLOR, 0});
            record("GX2SetColorControl", {0xCC, 0, 0, 1});
            cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
            cpu->m_fpr[3] = 8;
            cpu->m_fpr[4] = 4;
            record("GX2SetViewport", {});
            record("GX2SetScissor", {0, 0, 8, 4});
            Gx2Command fetch{Gx2Cmd::SetFetchShader};
            fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
            gx2Stream().push(fetch);
            record("GX2SetVertexShader", {VS});
            record("GX2SetPixelShader", {PS});
            record("GX2SetAttribBuffer", {0, 6 * 32, 32, VERTS});
            record("GX2SetPixelTexture", {TEX, 0});
            Gx2Command sampler{Gx2Cmd::SetPixelSampler};
            sampler.gpr[1] = 0;
            sampler.payload = {pass ? (1u << 9) | (1u << 12) : 0u, 0, 0};
            gx2Stream().push(sampler);
            record("GX2DrawEx", {4, 6, 0, 1});
            record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
            gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
            reference.replay(gx2Stream(), &cpu->m_memory);
            native.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ(reference.framebuffer()[0], pass ? 159 : 31);
            EXPECT_EQ(reference.framebuffer()[1], format == 0x235 ? 159 : 96);
            EXPECT_EQ(reference.framebuffer()[2], 96);
            EXPECT_EQ(reference.framebuffer()[3], 223);
            EXPECT_EQ(reference.framebuffer()[scanOffset(3, 0, 8, 4)], pass ? 95 : 31)
                    << "Linear filtering mixes signed texels before shader remapping";
            EXPECT_EQ(native.framebuffer(), reference.framebuffer());
            if (backend) {
                EXPECT_EQ(backend->completedDraws(), pass + 1) << backend->lastError();
                EXPECT_EQ(native.differingNativeDraws(), 0u);
            }
        }
        // Change only the signed view mapping, leaving source bytes intact.
        // The immutable decoded floats must have a distinct cache identity.
        gx2Stream().clear();
        cpu->m_memory.write<unsigned>(TEX + 0x84, 0x04010005);
        record("GX2SetPixelTexture", {TEX, 0});
        record("GX2DrawEx", {4, 6, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        EXPECT_EQ(reference.framebuffer()[0], 96);
        EXPECT_EQ(reference.framebuffer()[2], 159);
        EXPECT_EQ(native.framebuffer(), reference.framebuffer());
        if (backend) {
            EXPECT_EQ(backend->completedDraws(), 3u);
            EXPECT_EQ(native.differingNativeDraws(), 0u);
        }
    }
}

TEST_F(Gx2CaptureTest, PackedAndBlockDecodeMatchReferenceForTilingPartialBlocksAndChangedBytes)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28001000, PS = 0x28002000, COLOR = 0x28003000, TEX = 0x28004000;
    constexpr unsigned VSP = 0x28010000, PSP = 0x28011000, VERTS = 0x28012000, IMAGE = 0x28040000, BLOCKS = 0x28080000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const auto shader = [&](unsigned header, unsigned offset, unsigned pointer, const std::vector<unsigned> &words) {
        for (unsigned i = 0; i < 0x200; i += 4)
            cpu->m_memory.write<unsigned>(header + i, 0);
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP,
           {60u | (1u << 13) | (1u << 15), (Latte::CF_EXP << 23) | 0x688u, (2u << 13) | (2u << 15),
            (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u});
    cpu->m_memory.write<unsigned>(VS + 0x40, 2);
    cpu->m_memory.write<unsigned>(VS + 0x44, 0);
    cpu->m_memory.write<unsigned>(VS + 0x48, 1);
    const std::vector<unsigned> pixel{2,    Latte::CF_TEX << 23,         0,        (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u,
                                      0x10, 0x30000000u | (0x688u << 9), 1u << 23, 0};
    shader(PS, 0xA4, PSP, pixel);
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    const std::array<std::array<float, 4>, 6> corners{{{-1, 1, 0, 0}, {1, 1, 1, 0}, {-1, -1, 0, 1}, {1, 1, 1, 0}, {1, -1, 1, 1}, {-1, -1, 0, 1}}};
    std::vector<std::array<unsigned, 4>> cases;
    for (const unsigned tile: {1u, 2u, 4u})
        for (const unsigned format: {2u, 8u, 0x31u, 0x32u, 0x33u, 0x34u, 0x35u})
            cases.push_back({tile, format, 7, 5});
    // A near-4K BC1 atlas should stay compressed on the native path, instead
    // of expanding to 64 MiB of RGBA or a still larger float callback upload.
    cases.push_back({4, 0x31, 4092, 4096});
    for (const auto &[tile, format, width, height]: cases) {
        SCOPED_TRACE(tile);
        SCOPED_TRACE(format);
        // Stay away from nearest-sample texel edges: interpolator rounding at
        // an exact 4K boundary can legitimately choose adjacent source texels.
        for (unsigned i = 0; i < corners.size(); ++i) {
            const auto &v = corners[i];
            const std::array<float, 8> data{v[0], v[1], 0, 1, v[2] + .25f / float(width), v[3] + .25f / float(height), 0, 1};
            for (unsigned c = 0; c < data.size(); ++c)
                cpu->m_memory.write<unsigned>(VERTS + i * 32 + c * 4, std::bit_cast<unsigned>(data[c]));
        }
        Gx2Replayer reference, native;
        std::shared_ptr<VulkanRasterBackend> backend;
        if (std::getenv("WEMU_TEST_VULKAN")) {
            backend = std::make_shared<VulkanRasterBackend>(true, true);
            native.setRasterBackend(backend);
            const bool hardwareBlocks = format >= 0x31 && format <= 0x35;
            if (!hardwareBlocks)
                native.setNativeVerificationInterval(1);
        }
        const bool packed = format == 2 || format == 8;
        const unsigned bytes = format == 2 ? 1 : format == 8 ? 2 : format == 0x31 || format == 0x34 ? 8 : 16;
        const auto layout = baseSurfaceLayout(packed ? width : (width + 3) / 4, packed ? height : (height + 3) / 4, 1, bytes, tile, width, height);
        ASSERT_TRUE(layout);
        surface(COLOR, IMAGE, 7 * 5 * 4, 7, 5, 7, 1);
        surface(TEX, BLOCKS, layout->imageSize, width, height, layout->pitch, tile);
        for (const unsigned header: {COLOR, TEX}) {
            cpu->m_memory.write<unsigned>(header + 0x74, 0);
            cpu->m_memory.write<unsigned>(header + 0x78, 1);
            cpu->m_memory.write<unsigned>(header + 0x7C, 0);
            cpu->m_memory.write<unsigned>(header + 0x80, 1);
        }
        // GX2ColorBuffer has mip/first-slice/count, unlike GX2Texture's
        // mip-first/mip-count/slice-first/slice-count descriptor.
        cpu->m_memory.write<unsigned>(COLOR + 0x78, 0);
        cpu->m_memory.write<unsigned>(COLOR + 0x7C, 1);
        cpu->m_memory.write<unsigned>(TEX + 0x14, format);
        cpu->m_memory.write<unsigned>(TEX + 0x84, 0x00010203);
        const bool large = width > 4000;
        for (unsigned pass = 0; pass < (large ? 20u : 3u); ++pass) {
            // Eighteen atlases overflow the strong CPU decode cache while their GPU
            // uploads still own the snapshots. Returning to the first unchanged
            // atlas must recover its owner instead of decoding/uploading again.
            const auto image = BLOCKS + (large && pass < 18 ? pass * 0x01000000u : 0u);
            cpu->m_memory.write<unsigned>(TEX + 0x24, image);
            if (large ? pass != 18 : pass != 1) {
                unsigned random = 0x163AE42u + pass;
                for (unsigned i = 0; i < layout->imageSize; ++i) {
                    random = random * 1664525u + 1013904223u;
                    cpu->m_memory.write<std::uint8_t>(image + i, std::uint8_t(random >> 24));
                }
            }
            gx2Stream().clear();
            record("GX2SetColorBuffer", {COLOR, 0});
            record("GX2SetColorControl", {0xCC, 0, 0, 1});
            cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
            cpu->m_fpr[3] = 7;
            cpu->m_fpr[4] = 5;
            record("GX2SetViewport", {});
            record("GX2SetScissor", {0, 0, 7, 5});
            Gx2Command fetch{Gx2Cmd::SetFetchShader};
            fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
            gx2Stream().push(fetch);
            record("GX2SetVertexShader", {VS});
            record("GX2SetPixelShader", {PS});
            record("GX2SetAttribBuffer", {0, 6 * 32, 32, VERTS});
            record("GX2SetPixelTexture", {TEX, 0});
            Gx2Command sampler{Gx2Cmd::SetPixelSampler};
            sampler.gpr[1] = 0;
            sampler.payload = {0, 0, 0};
            gx2Stream().push(sampler);
            record("GX2DrawEx", {4, 6, 0, 1});
            record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
            gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
            reference.replay(gx2Stream(), &cpu->m_memory);
            native.replay(gx2Stream(), &cpu->m_memory);
            if (format == 2) {
                const auto raw = cpu->m_memory.read<std::uint8_t>(BLOCKS);
                EXPECT_EQ(reference.framebuffer()[0], (raw & 15) * 17);
                EXPECT_EQ(reference.framebuffer()[1], (raw >> 4) * 17);
                EXPECT_EQ(reference.framebuffer()[2], 0);
                EXPECT_EQ(reference.framebuffer()[3], 255);
            }
            if (format == 8) {
                const std::array<std::uint8_t, 2> raw{cpu->m_memory.read<std::uint8_t>(BLOCKS), cpu->m_memory.read<std::uint8_t>(BLOCKS + 1)};
                const auto expected = decodeRgb565(raw.data());
                for (unsigned channel = 0; channel < 4; ++channel)
                    EXPECT_EQ(reference.framebuffer()[channel], expected[channel]);
            }
            if (format == 0x34 || format == 0x35) {
                // BC4/BC5 supply R or RG. Missing color channels are zero and
                // alpha is one before the texture view applies its swizzle.
                EXPECT_EQ(reference.framebuffer()[2], 0);
                EXPECT_EQ(reference.framebuffer()[3], 255);
                if (format == 0x34)
                    EXPECT_EQ(reference.framebuffer()[1], 0);
            }
            if (backend && format >= 0x31 && format <= 0x35) {
                // BC1-5 hardware interpolation is approximate. D3D11 section
                // 19.5.2 bounds it by absolute error + 3% of endpoint distance;
                // NVIDIA's BC1 green interpolation actually exercises this bound.
                // The reference additionally truncates expanded endpoints and
                // interpolants to bytes. Allow those two rounding steps for BC1/2/3
                // RGB, one for BC3/4 alpha, keeping BC1/2 alpha and untouched pixels exact.
                // https://microsoft.github.io/DirectX-Specs/d3d/archive/D3D11_3_FunctionalSpec.htm#19.5.2
                const auto &actual = native.framebuffer(), &expected = reference.framebuffer();
                ASSERT_EQ(actual.size(), expected.size());
                for (unsigned y = 0; y < 5; ++y)
                    for (unsigned x = 0; x < 7; ++x) {
                        std::array<unsigned, 4> tolerance{};
                        if (x < 7 && y < 5) {
                            const auto tx = unsigned((float(x) + .5f) * float(width) / 7.f + .25f) % width;
                            const auto ty = unsigned((float(y) + .5f) * float(height) / 5.f + .25f) % height;
                            const auto block = image + tiledElementOffset(tx / 4, ty / 4, layout->pitch, bytes * 8, tile, 0);
                            if (format <= 0x33) {
                                const auto colorBlock = block + (format == 0x31 ? 0 : 8);
                                const auto a = cpu->m_memory.read<std::uint8_t>(colorBlock) |
                                               (unsigned(cpu->m_memory.read<std::uint8_t>(colorBlock + 1)) << 8);
                                const auto b = cpu->m_memory.read<std::uint8_t>(colorBlock + 2) |
                                               (unsigned(cpu->m_memory.read<std::uint8_t>(colorBlock + 3)) << 8);
                                for (unsigned c = 0; c < 3; ++c) {
                                    const unsigned shift = c == 0 ? 11 : c == 1 ? 5 : 0, mask = c == 1 ? 63 : 31;
                                    const auto distance = std::abs(int(((a >> shift) & mask) * 255 / mask) - int(((b >> shift) & mask) * 255 / mask));
                                    tolerance[c] = unsigned(std::ceil(2.0 + .03 * distance));
                                }
                                if (format == 0x33) {
                                    const auto distance =
                                            std::abs(int(cpu->m_memory.read<std::uint8_t>(block)) - int(cpu->m_memory.read<std::uint8_t>(block + 1)));
                                    tolerance[3] = unsigned(std::ceil(1.0 + .03 * distance));
                                }
                            } else {
                                for (unsigned c = 0; c < (format == 0x35 ? 2u : 1u); ++c) {
                                    const auto channelBlock = block + c * 8;
                                    const auto distance = std::abs(int(cpu->m_memory.read<std::uint8_t>(channelBlock)) -
                                                                   int(cpu->m_memory.read<std::uint8_t>(channelBlock + 1)));
                                    tolerance[c] = unsigned(std::ceil(1.0 + .03 * distance));
                                }
                            }
                        }
                        for (unsigned c = 0; c < 4; ++c) {
                            const auto i = scanOffset(x, y, 7, 5) + c;
                            ASSERT_LE(unsigned(std::abs(int(actual[i]) - int(expected[i]))), tolerance[c]) << x << ',' << y << ',' << c;
                        }
                    }
            } else {
                EXPECT_EQ(native.framebuffer(), reference.framebuffer());
            }
            if (backend) {
                EXPECT_EQ(backend->completedDraws(), pass + 1) << backend->lastError();
                EXPECT_EQ(native.differingNativeDraws(), 0u);
                if (!large)
                    EXPECT_EQ(backend->sharedTextureUploads(), pass == 2 ? 2u : 1u);
                if (large)
                    EXPECT_EQ(backend->sharedTextureUploads(), pass < 18 ? pass + 1u : pass == 18 ? 18u : 19u);
                if (large && pass == 0)
                    EXPECT_EQ(backend->sharedTextureBytes(), std::uint64_t((width + 3) / 4) * ((height + 3) / 4) * bytes * 2);
            }
        }
    }
}

TEST_F(Gx2CaptureTest, TrustedTextureSnapshotsStillSeeGuestStoresAndWritableViews)
{
    using namespace Core::Gfx;
    if (!std::getenv("WEMU_TEST_VULKAN"))
        GTEST_SKIP();
    constexpr unsigned VS = 0x28001000, PS = 0x28002000, COLOR = 0x28003000, TEX = 0x28004000;
    constexpr unsigned VSP = 0x28010000, PSP = 0x28011000, VERTS = 0x28012000, IMAGE = 0x28040000, BLOCKS = 0x28080000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const auto shader = [&](unsigned header, unsigned offset, unsigned pointer, const std::vector<unsigned> &words) {
        for (unsigned i = 0; i < 0x200; i += 4)
            cpu->m_memory.write<unsigned>(header + i, 0);
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP,
           {60u | (1u << 13) | (1u << 15), (Latte::CF_EXP << 23) | 0x688u, (2u << 13) | (2u << 15),
            (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u});
    cpu->m_memory.write<unsigned>(VS + 0x40, 2);
    cpu->m_memory.write<unsigned>(VS + 0x44, 0);
    cpu->m_memory.write<unsigned>(VS + 0x48, 1);
    shader(PS, 0xA4, PSP,
           {2, Latte::CF_TEX << 23, 0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u, 0x10, 0x30000000u | (0x688u << 9), 1u << 23, 0});
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    constexpr unsigned width = 7, height = 5;
    const std::array<std::array<float, 4>, 6> corners{{{-1, 1, 0, 0}, {1, 1, 1, 0}, {-1, -1, 0, 1}, {1, 1, 1, 0}, {1, -1, 1, 1}, {-1, -1, 0, 1}}};
    for (unsigned i = 0; i < corners.size(); ++i) {
        const auto &v = corners[i];
        const std::array<float, 8> data{v[0], v[1], 0, 1, v[2] + .25f / float(width), v[3] + .25f / float(height), 0, 1};
        for (unsigned c = 0; c < data.size(); ++c)
            cpu->m_memory.write<unsigned>(VERTS + i * 32 + c * 4, std::bit_cast<unsigned>(data[c]));
    }
    // A tiled RGB565 texture goes through the decoded-texture cache.
    const auto layout = baseSurfaceLayout(width, height, 1, 2, 4, width, height);
    ASSERT_TRUE(layout);
    surface(COLOR, IMAGE, width * height * 4, width, height, width, 1);
    surface(TEX, BLOCKS, layout->imageSize, width, height, layout->pitch, 4);
    for (const unsigned header: {COLOR, TEX}) {
        cpu->m_memory.write<unsigned>(header + 0x74, 0);
        cpu->m_memory.write<unsigned>(header + 0x78, 1);
        cpu->m_memory.write<unsigned>(header + 0x7C, 0);
        cpu->m_memory.write<unsigned>(header + 0x80, 1);
    }
    cpu->m_memory.write<unsigned>(COLOR + 0x78, 0);
    cpu->m_memory.write<unsigned>(COLOR + 0x7C, 1);
    cpu->m_memory.write<unsigned>(TEX + 0x14, 8);
    cpu->m_memory.write<unsigned>(TEX + 0x84, 0x00010203);
    cpu->m_memory.write<unsigned>(TEX + 0x24, BLOCKS);
    const auto fill = [&](unsigned seed) {
        for (unsigned i = 0; i < layout->imageSize; ++i) {
            seed = seed * 1664525u + 1013904223u;
            cpu->m_memory.write<std::uint8_t>(BLOCKS + i, std::uint8_t(seed >> 24));
        }
    };
    fill(0x51u);
    Gx2Replayer reference, native;
    const auto backend = std::make_shared<VulkanRasterBackend>(true, true);
    native.setRasterBackend(backend);
    native.setNativeVerificationInterval(0);
    for (unsigned frame = 0; frame < 12; ++frame) {
        SCOPED_TRACE(frame);
        // Unchanged frames let the snapshot become trusted; then a store and a writable view
        // must each still reach the next draw.
        if (frame == 6)
            fill(0x77u);
        if (frame == 10)
            std::memset(cpu->m_memory.hostPtr(BLOCKS, layout->imageSize), 0x5A, layout->imageSize);
        gx2Stream().clear();
        record("GX2SetColorBuffer", {COLOR, 0});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
        cpu->m_fpr[3] = width;
        cpu->m_fpr[4] = height;
        record("GX2SetViewport", {});
        record("GX2SetScissor", {0, 0, width, height});
        Gx2Command fetch{Gx2Cmd::SetFetchShader};
        fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
        gx2Stream().push(fetch);
        record("GX2SetVertexShader", {VS});
        record("GX2SetPixelShader", {PS});
        record("GX2SetAttribBuffer", {0, 6 * 32, 32, VERTS});
        record("GX2SetPixelTexture", {TEX, 0});
        Gx2Command sampler{Gx2Cmd::SetPixelSampler};
        sampler.payload = {0, 0, 0};
        gx2Stream().push(sampler);
        record("GX2DrawEx", {4, 6, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        reference.replay(gx2Stream(), &cpu->m_memory);
        native.replay(gx2Stream(), &cpu->m_memory);
        ASSERT_EQ(backend->completedDraws(), frame + 1) << backend->lastError();
        EXPECT_EQ(native.framebuffer(), reference.framebuffer());
    }
}

TEST_F(Gx2CaptureTest, ImplicitCompressedMipsReuseUploadsAndSeeGuestWrites)
{
    using namespace Core::Gfx;
    if (!std::getenv("WEMU_TEST_VULKAN"))
        GTEST_SKIP();
    constexpr unsigned VS = 0x28001000, PS = 0x28002000, COLOR = 0x28003000, TEX = 0x28004000;
    constexpr unsigned VSP = 0x28010000, PSP = 0x28011000, VERTS = 0x28012000, IMAGE = 0x28040000, BLOCKS = 0x28080000, MIPS = 0x28090000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned r = 3;
        for (auto arg: args)
            cpu->m_gpr[r++] = arg;
        call(name);
    };
    const auto shader = [&](unsigned header, unsigned offset, unsigned pointer, const std::vector<unsigned> &words) {
        for (unsigned i = 0; i < 0x200; i += 4)
            cpu->m_memory.write<unsigned>(header + i, 0);
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, pointer);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(pointer + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP,
           {60u | (1u << 13) | (1u << 15), (Latte::CF_EXP << 23) | 0x688u, (2u << 13) | (2u << 15),
            (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u});
    cpu->m_memory.write<unsigned>(VS + 0x40, 2);
    cpu->m_memory.write<unsigned>(VS + 0x44, 0);
    cpu->m_memory.write<unsigned>(VS + 0x48, 1);
    shader(PS, 0xA4, PSP,
           {2, Latte::CF_TEX << 23, 0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u, 0x10, 0x30000000u | (0x688u << 9), 1u << 23, 0});
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    constexpr unsigned width = 7, height = 5;
    const std::array<std::array<float, 4>, 6> corners{{{-1, 1, 0, 0}, {1, 1, 1, 0}, {-1, -1, 0, 1}, {1, 1, 1, 0}, {1, -1, 1, 1}, {-1, -1, 0, 1}}};
    for (unsigned i = 0; i < corners.size(); ++i) {
        const auto &v = corners[i];
        const std::array<float, 8> data{v[0], v[1], 0, 1, v[2], v[3], 0, 1};
        for (unsigned c = 0; c < data.size(); ++c)
            cpu->m_memory.write<unsigned>(VERTS + i * 32 + c * 4, std::bit_cast<unsigned>(data[c]));
    }
    surface(COLOR, IMAGE, width * height * 4, width, height, width, 1);
    surface(TEX, BLOCKS, 0, 16, 16, 0, 4);
    cpu->m_memory.write<unsigned>(TEX + 0x10, 5);
    cpu->m_memory.write<unsigned>(TEX + 0x14, 0x34);
    cpu->m_gpr[3] = TEX;
    call("GX2CalcSurfaceSizeAndAlignment");
    cpu->m_memory.write<unsigned>(TEX + 0x2C, MIPS);
    for (const unsigned header: {COLOR, TEX}) {
        cpu->m_memory.write<unsigned>(header + 0x74, 0);
        cpu->m_memory.write<unsigned>(header + 0x78, header == TEX ? 5 : 0);
        cpu->m_memory.write<unsigned>(header + 0x7C, header == TEX ? 0 : 1);
        cpu->m_memory.write<unsigned>(header + 0x80, 1);
    }
    cpu->m_memory.write<unsigned>(TEX + 0x84, 0x00010203);
    std::array<unsigned, 5> pointers{}, sizes{};
    for (unsigned level = 0; level < 5; ++level) {
        const auto layout = latteSurfaceLayout(16, 16, 1, 0x34, 1, 4, level);
        ASSERT_TRUE(layout);
        pointers[level] = level == 0 ? BLOCKS : MIPS + (level == 1 ? 0 : cpu->m_memory.read<unsigned>(TEX + 0x40 + (level - 1) * 4));
        sizes[level] = layout->imageSize;
    }
    const auto fill = [&](unsigned level, std::uint8_t red) {
        for (unsigned i = 0; i < sizes[level]; ++i)
            cpu->m_memory.write<std::uint8_t>(pointers[level] + i, i % 8 == 0 ? red : 0);
    };
    for (unsigned level = 0; level < 5; ++level)
        fill(level, std::uint8_t(16 + level * 16));
    Gx2Replayer native;
    const auto backend = std::make_shared<VulkanRasterBackend>(true, true);
    native.setRasterBackend(backend);
    native.setNativeVerificationInterval(0);
    for (unsigned frame = 0; frame < 24; ++frame) {
        SCOPED_TRACE(frame);
        // Unchanged frames let the snapshot become trusted; then a store and a writable view
        // must each still reach the next draw.
        if (frame == 6)
            fill(2, 112);
        if (frame == 10) {
            auto *bytes = cpu->m_memory.hostPtr(pointers[2], sizes[2]);
            ASSERT_NE(bytes, nullptr);
            for (unsigned i = 0; i < sizes[2]; ++i)
                bytes[i] = i % 8 == 0 ? 208 : 0;
        }
        if (frame == 20)
            cpu->m_memory.write<unsigned>(TEX + 0x84, 0x00000405); // R,R,0,1 from the same compressed snapshot
        if (frame == 22)
            cpu->m_memory.write<unsigned>(TEX + 0x84, 0x00010203);
        gx2Stream().clear();
        record("GX2SetColorBuffer", {COLOR, 0});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
        cpu->m_fpr[3] = width;
        cpu->m_fpr[4] = height;
        record("GX2SetViewport", {});
        record("GX2SetScissor", {0, 0, width, height});
        Gx2Command fetch{Gx2Cmd::SetFetchShader};
        fetch.payload = {0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3};
        gx2Stream().push(fetch);
        record("GX2SetVertexShader", {VS});
        record("GX2SetPixelShader", {PS});
        record("GX2SetAttribBuffer", {0, 6 * 32, 32, VERTS});
        record("GX2SetPixelTexture", {TEX, 0});
        Gx2Command sampler{Gx2Cmd::SetPixelSampler};
        sampler.payload = {1u << 17, 256u << 10, 0};
        gx2Stream().push(sampler);
        record("GX2DrawEx", {4, 6, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
        gx2Stream().push(Gx2Command{Gx2Cmd::SwapScanBuffers});
        native.replay(gx2Stream(), &cpu->m_memory);
        ASSERT_EQ(backend->completedDraws(), frame + 1) << backend->lastError();
        // The 16x16 source covers 7x5 pixels: its footprint selects level 2.
        const auto red = frame < 6 ? 48 : frame < 10 ? 112 : 208;
        EXPECT_EQ(native.framebuffer()[0], red);
        EXPECT_EQ(native.framebuffer()[1], frame == 20 || frame == 21 ? red : 0);
        EXPECT_EQ(native.framebuffer()[2], 0);
        EXPECT_EQ(native.framebuffer()[3], 255);
        EXPECT_EQ(backend->sharedTextureUploads(), frame < 6 ? 1u : frame < 10 ? 2u : frame < 20 ? 3u : 4u);
    }
}

TEST_F(Gx2CaptureTest, MovieImageDrawUsesViewportTransformUvScissorAndOrderedTarget)
{
    using namespace Core::Gfx;
    constexpr unsigned COLOR = 0x28003000, IMAGE = 0x28040000;
    surface(COLOR, IMAGE, 8 * 8 * 4, 8, 8, 8, 1);
    Gx2CommandStream stream;
    Gx2Command color{Gx2Cmd::SetColorBuffer};
    color.gpr[0] = COLOR;
    stream.push(color);
    Gx2Command clear{Gx2Cmd::ClearColor};
    clear.gpr[0] = COLOR;
    clear.fpr = {0, 0, 1, 1};
    stream.push(clear);
    Gx2Command viewport{Gx2Cmd::SetViewport};
    viewport.fpr = {0, 0, 8, 8, 0, 1};
    stream.push(viewport);
    Gx2Command scissor{Gx2Cmd::SetScissor};
    scissor.gpr = {3, 1, 4, 6};
    stream.push(scissor);
    Gx2Command image{Gx2Cmd::DrawImage};
    image.gpr = {2, 2};
    image.payload.resize(36);
    for (unsigned i = 0; i < 4; ++i) {
        image.payload[i * 5] = std::bit_cast<unsigned>(i < 2 ? .5f : 1.f);
        image.payload[16 + i * 5] = std::bit_cast<unsigned>(1.f);
    }
    // Collapse UVs to the bottom-right texel: the UV transform is independent
    // of the clip transform and must survive call-time capture.
    image.payload[16] = image.payload[21] = 0;
    image.payload[19] = image.payload[23] = std::bit_cast<unsigned>(1.f);
    const std::array<std::uint8_t, 16> pixels{255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 200, 50, 25, 255};
    std::memcpy(image.payload.data() + 32, pixels.data(), pixels.size());
    stream.push(image);
    Gx2Command copy{Gx2Cmd::CopyColorBufferToScanBuffer};
    copy.gpr = {COLOR, 1};
    stream.push(copy);
    stream.push(Gx2Command{Gx2Cmd::SwapScanBuffers});
    Gx2Replayer reference, native;
    std::shared_ptr<VulkanRasterBackend> backend;
    if (std::getenv("WEMU_TEST_VULKAN")) {
        backend = std::make_shared<VulkanRasterBackend>(true, true);
        native.setRasterBackend(backend);
    }
    reference.replay(stream, &cpu->m_memory);
    native.replay(stream, &cpu->m_memory);
    EXPECT_EQ(native.framebuffer(), reference.framebuffer());
    const auto &frame = reference.framebuffer();
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x) {
            const bool covered = x >= 3 && x < 6 && y >= 2 && y < 6;
            const auto offset = scanOffset(x, y, 8, 8);
            EXPECT_EQ(frame[offset], covered ? 200 : 0) << x << ',' << y;
            EXPECT_EQ(frame[offset + 1], covered ? 50 : 0);
            EXPECT_EQ(frame[offset + 2], covered ? 25 : 255);
            EXPECT_EQ(frame[offset + 3], 255);
        }
    if (backend)
        EXPECT_EQ(backend->completedDraws(), 1u) << backend->lastError();
}

TEST_F(Gx2CaptureTest, PackedColorExportsFollowTheShaderColorMask)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000;
    constexpr unsigned COLOR = 0x28009000, SKIPPED = 0x2800A000, SECOND = 0x2800B000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    const std::array<unsigned, 8> attrs{0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    for (unsigned i = 0; i < attrs.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attrs[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    const std::array<std::array<float, 4>, 3> vertices{{{-1, 1, 0, 1}, {3, 1, 0, 1}, {-1, -3, 0, 1}}};
    for (unsigned v = 0; v < vertices.size(); ++v)
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(VERTS + v * 16 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF00);
    cpu->m_memory.write<unsigned>(VS + 0x14, 0xFFFFFFFF);
    cpu->m_memory.write<unsigned>(VS + 0x18, 0xFFFFFFFF);
    const std::array<unsigned, 2> vertex{60u | (1u << 13) | (1u << 15), (0x28u << 23) | (1u << 21) | 0x688u};
    std::vector<unsigned> pixel{2, (8u << 26) | (7u << 18), 0, (0x28u << 23) | (1u << 21) | (1u << 17) | 0x688u};
    for (unsigned reg = 0; reg < 2; ++reg)
        for (unsigned c = 0; c < 4; ++c) {
            pixel.push_back((c == reg || c == 3 ? 249u : 248u) | (c == 3 ? 1u << 31 : 0));
            pixel.push_back(16u | (0x19u << 7) | (reg << 21) | (c << 29));
        }
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(ptr + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP, vertex);
    shader(PS, 0xA4, PSP, pixel);
    // CB_SHADER_MASK F00F: the second export belongs to target 3, and target 1 is not written even
    // though its channels are enabled.
    cpu->m_memory.write<unsigned>(PS + 0x94, 0xF00F);
    unsigned image = 0x28040000;
    for (const auto header: {COLOR, SKIPPED, SECOND}) {
        surface(header, image, 256, 8, 8, 8, 1);
        image += 0x1000;
        cpu->m_memory.write<unsigned>(header + 0x74, 0);
        cpu->m_memory.write<unsigned>(header + 0x78, 0);
        cpu->m_memory.write<unsigned>(header + 0x7C, 1);
        cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 1;
        record("GX2ClearColor", {header});
    }
    record("GX2SetColorBuffer", {COLOR, 0});
    record("GX2SetColorBuffer", {SKIPPED, 1});
    record("GX2SetColorBuffer", {SECOND, 3});
    record("GX2SetColorControl", {0xCC, 0, 0, 1});
    record("GX2SetTargetChannelMasks", {15, 15, 0, 15, 0, 0, 0, 0});
    cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
    cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
    record("GX2SetViewport", {});
    record("GX2SetFetchShader", {FETCH});
    record("GX2SetVertexShader", {VS});
    record("GX2SetPixelShader", {PS});
    record("GX2SetAttribBuffer", {0, 48, 16, VERTS});
    record("GX2DrawEx", {4, 3, 0, 1});
    record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
    const auto captured = gx2Stream();
    for (bool native: {false, true}) {
        if (native && !std::getenv("WEMU_TEST_VULKAN"))
            continue;
        Gx2Replayer replay;
        auto backend = std::make_shared<VulkanRasterBackend>(true, true);
        if (native)
            replay.setRasterBackend(backend);
        replay.setNativeVerificationInterval(1);
        replay.replay(captured, &cpu->m_memory);
        EXPECT_EQ((std::array{replay.framebuffer()[0], replay.framebuffer()[1], replay.framebuffer()[2], replay.framebuffer()[3]}),
                  (std::array<std::uint8_t, 4>{255, 0, 0, 255}));
        if (native) {
            EXPECT_EQ(backend->completedDraws(), 2u) << backend->lastError();
            EXPECT_EQ(replay.differingNativeDraws(), 0u);
        }
        for (const auto &[target, expected]: {std::pair{SKIPPED, std::array<std::uint8_t, 4>{0, 0, 255, 255}},
                                              std::pair{SECOND, std::array<std::uint8_t, 4>{0, 255, 0, 255}}}) {
            gx2Stream().clear();
            record("GX2CopyColorBufferToScanBuffer", {target, 1});
            replay.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ((std::array{replay.framebuffer()[0], replay.framebuffer()[1], replay.framebuffer()[2], replay.framebuffer()[3]}), expected);
        }
    }
}

TEST_F(Gx2CaptureTest, LinearTargetsReachTheMemoryTheCpuReads)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000;
    constexpr unsigned LINEAR = 0x28009000, HEIGHTS = 0x2800A000, TILED = 0x2800B000, CLEARED = 0x2800C000;
    constexpr unsigned WIDTH = 8, HEIGHT = 4, PITCH = 64, BYTES = PITCH * HEIGHT * 4;
    const auto image = [](unsigned header) { return 0x28040000 + (header - LINEAR); };
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    const std::array<unsigned, 8> attrs{0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    for (unsigned i = 0; i < attrs.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attrs[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    const std::array<std::array<float, 4>, 3> vertices{{{-1, 1, 0, 1}, {3, 1, 0, 1}, {-1, -3, 0, 1}}};
    for (unsigned v = 0; v < vertices.size(); ++v)
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(VERTS + v * 16 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    for (unsigned i = 0x10; i < 0x1C; i += 4)
        cpu->m_memory.write<unsigned>(VS + i, i == 0x10 ? 0xFFFFFF00 : 0xFFFFFFFF);
    const std::array<unsigned, 2> vertex{60u | (1u << 13) | (1u << 15), (0x28u << 23) | (1u << 21) | 0x688u};
    // Every pixel is (1, 0, 0, 1).
    std::vector<unsigned> pixel{2, (8u << 26) | (3u << 18), 0, (0x28u << 23) | (1u << 21) | 0x688u};
    for (unsigned c = 0; c < 4; ++c) {
        pixel.push_back((c == 0 || c == 3 ? 249u : 248u) | (c == 3 ? 1u << 31 : 0));
        pixel.push_back(16u | (0x19u << 7) | (c << 29));
    }
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(ptr + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP, vertex);
    shader(PS, 0xA4, PSP, pixel);
    for (const auto header: {LINEAR, HEIGHTS, TILED, CLEARED})
        surface(header, image(header), BYTES, WIDTH, HEIGHT, PITCH, header == TILED ? 2 : 1);
    cpu->m_memory.write<unsigned>(HEIGHTS + 0x14, 5); // R16_UNORM
    record("GX2SetColorControl", {0xCC, 0, 0, 1});
    cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
    cpu->m_fpr[3] = WIDTH;
    cpu->m_fpr[4] = HEIGHT;
    record("GX2SetViewport", {});
    record("GX2SetFetchShader", {FETCH});
    record("GX2SetVertexShader", {VS});
    record("GX2SetPixelShader", {PS});
    record("GX2SetAttribBuffer", {0, 48, 16, VERTS});
    for (const auto header: {LINEAR, HEIGHTS, TILED}) {
        record("GX2SetColorBuffer", {header, 0});
        record("GX2DrawEx", {4, 3, 0, 1});
    }
    cpu->m_fpr[1] = cpu->m_fpr[3] = 0;
    cpu->m_fpr[2] = cpu->m_fpr[4] = 1;
    record("GX2ClearColor", {CLEARED});
    const auto captured = gx2Stream();
    const Gx2CommandStream idle;
    for (bool native: {false, true}) {
        if (native && !std::getenv("WEMU_TEST_VULKAN"))
            continue;
        SCOPED_TRACE(native);
        for (const auto header: {LINEAR, HEIGHTS, TILED, CLEARED})
            for (unsigned i = 0; i < BYTES; i += 4)
                cpu->m_memory.write<unsigned>(image(header) + i, 0x5A5A5A5A);
        Gx2Replayer replay;
        if (native)
            replay.setRasterBackend(std::make_shared<VulkanRasterBackend>(true, true));
        replay.syncLinearTargets(captured, cpu->m_memory);
        replay.replay(captured, &cpu->m_memory);
        // The CPU stores into the cleared target after submitting the frame: its bytes are newer.
        cpu->m_memory.write<unsigned>(image(CLEARED) + 4, 0x12345678);
        replay.syncLinearTargets(idle, cpu->m_memory);
        EXPECT_EQ(cpu->m_memory.read<unsigned>(image(LINEAR)), 0x5A5A5A5Au) << "The GPU may still be drawing this frame";
        replay.replay(idle, &cpu->m_memory);
        replay.syncLinearTargets(idle, cpu->m_memory);
        for (unsigned y = 0; y < HEIGHT; ++y)
            for (unsigned x = 0; x < PITCH; ++x) {
                SCOPED_TRACE(std::format("{},{}", x, y));
                const auto at = (y * PITCH + x) * 4;
                EXPECT_EQ(cpu->m_memory.read<unsigned>(image(LINEAR) + at), x < WIDTH ? 0xFF0000FFu : 0x5A5A5A5Au);
                EXPECT_EQ(cpu->m_memory.read<unsigned>(image(TILED) + at), 0x5A5A5A5Au) << "Tiled targets are not laid out for the CPU";
                EXPECT_EQ(cpu->m_memory.read<unsigned>(image(CLEARED) + at), at == 4 ? 0x12345678u : 0x5A5A5A5Au);
                EXPECT_EQ(cpu->m_memory.read<std::uint16_t>(image(HEIGHTS) + (y * PITCH + x) * 2), x < WIDTH ? 0xFFFF : 0x5A5A);
            }
        // Nothing drawn since: a later store stays.
        cpu->m_memory.write<unsigned>(image(LINEAR), 0x12345678);
        for (unsigned frame = 0; frame < 3; ++frame) {
            replay.replay(idle, &cpu->m_memory);
            replay.syncLinearTargets(idle, cpu->m_memory);
        }
        EXPECT_EQ(cpu->m_memory.read<unsigned>(image(LINEAR)), 0x12345678u);
        // Drawn in every frame, a target keeps reaching memory: earlier copies are no CPU stores.
        cpu->m_memory.write<unsigned>(image(LINEAR), 0x5A5A5A5A);
        for (unsigned frame = 0; frame < 3; ++frame) {
            replay.syncLinearTargets(captured, cpu->m_memory);
            replay.replay(captured, &cpu->m_memory);
        }
        EXPECT_EQ(cpu->m_memory.read<unsigned>(image(LINEAR)), 0xFF0000FFu);
        cpu->m_memory.write<unsigned>(image(LINEAR), 0x5A5A5A5A);
        for (unsigned frame = 0; frame < 3; ++frame) {
            replay.syncLinearTargets(captured, cpu->m_memory);
            replay.replay(captured, &cpu->m_memory);
        }
        EXPECT_EQ(cpu->m_memory.read<unsigned>(image(LINEAR)), 0xFF0000FFu);
    }
}

// BotW draws its water parameters one texel per frame and reads each of them right after the
// GX2DrawDone that follows. Received a frame late, they shifted by one: every lake was foam white.
TEST_F(Gx2CaptureTest, DrawDoneDeliversTheTargetsOnlyTheCpuReads)
{
    constexpr unsigned HEADER = 0x28009000, IMAGE = 0x28040000, BYTES = 64 * 4 * 4, OLD = 0x5A5A5A5A;
    ReleaseGx2HostResources();
    call("GX2SwapScanBuffers");
    const auto target = [](unsigned index) { return IMAGE + index * 0x1000; };
    // Clears a target, flushes it and ends the frame; `red` tells the frames apart.
    const auto frame = [&](unsigned index, double red, auto &&before) {
        const unsigned header = HEADER + index * 0x100;
        surface(header, target(index), BYTES, 8, 4, 64, 1);
        cpu->m_memory.write<unsigned>(target(index), OLD);
        before(header);
        cpu->m_gpr[3] = header;
        cpu->m_fpr[1] = red;
        cpu->m_fpr[2] = cpu->m_fpr[4] = 1;
        cpu->m_fpr[3] = 0;
        call("GX2ClearColor");
        cpu->m_gpr[3] = 0x12;
        cpu->m_gpr[4] = target(index);
        cpu->m_gpr[5] = BYTES;
        call("GX2Invalidate");
        call("GX2SwapScanBuffers");
        call("GX2DrawDone");
        return cpu->m_memory.read<unsigned>(target(index));
    };
    const auto alone = [](unsigned) {};
    EXPECT_EQ(frame(0, 0, alone), 0x00FF00FFu);
    EXPECT_EQ(frame(0, 1, alone), 0xFFFF00FFu);
    // The others arrive without stopping the guest, two swaps later: targets that textures sample,
    const auto sample = [](unsigned header) {
        cpu->m_gpr[3] = header;
        cpu->m_gpr[4] = 0;
        call("GX2SetPixelTexture");
    };
    EXPECT_EQ(frame(1, 0, sample), OLD);
    EXPECT_EQ(frame(1, 1, alone), OLD);
    call("GX2SwapScanBuffers");
    call("GX2SwapScanBuffers");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(target(1)), 0xFFFF00FFu);
    // those the CPU drops from its cache before reading them,
    EXPECT_EQ(frame(2, 0, alone), 0x00FF00FFu);
    NoteGx2CacheInvalidation(target(2), BYTES);
    EXPECT_EQ(frame(2, 1, alone), OLD);
    // and those drawn late in the frame.
    const auto late = [](unsigned) {
        for (unsigned i = 0; i < 1024; ++i)
            call("GX2SetColorControl");
    };
    EXPECT_EQ(frame(3, 0, late), OLD);
    ReleaseGx2HostResources();
}

// MK8's particles declare a vertex texture they never bind: shading their vertices on the CPU made
// the whole draw fall back whenever one crossed the near plane.
TEST_F(Gx2CaptureTest, UnboundVertexTexturesKeepTheVertexStageOnTheGpu)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000, COLOR = 0x28009000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    const std::array<unsigned, 8> attrs{0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    for (unsigned i = 0; i < attrs.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attrs[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    const std::array<std::array<float, 4>, 3> vertices{{{-1, 1, 0, 1}, {3, 1, 0, 1}, {-1, -3, 0, 1}}};
    for (unsigned v = 0; v < vertices.size(); ++v)
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(VERTS + v * 16 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF07);
    cpu->m_memory.write<unsigned>(PS + 0x10, 1);
    cpu->m_memory.write<unsigned>(PS + 0x14, 7);
    // R2 = SAMPLE_LZ of the unbound unit, exported as the color: (texel.x, 1, 0, 1).
    const std::array<unsigned, 12> vertex{4,
                                          Latte::CF_TEX << 23,
                                          60u | (1u << 13) | (1u << 15),
                                          (Latte::CF_EXP << 23) | 0x688u,
                                          (2u << 13) | (2u << 15),
                                          (Latte::CF_EXP_DONE << 23) | (1u << 21) | 0x688u,
                                          0,
                                          0,
                                          0x13u | (1u << 16),
                                          0x30000000u | 2u | (0x688u << 9),
                                          0x688u << 20,
                                          0};
    const std::array<unsigned, 2> pixel{0, (Latte::CF_EXP_DONE << 23) | (1u << 21) | (5u << 9) | (4u << 6) | (5u << 3)};
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(ptr + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP, vertex);
    shader(PS, 0xA4, PSP, pixel);
    surface(COLOR, 0x28040000, 256, 8, 8, 8, 1);
    record("GX2SetColorBuffer", {COLOR, 0});
    record("GX2SetColorControl", {0xCC, 0, 0, 1});
    cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
    cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
    record("GX2SetViewport", {});
    record("GX2SetFetchShader", {FETCH});
    record("GX2SetVertexShader", {VS});
    record("GX2SetPixelShader", {PS});
    record("GX2SetAttribBuffer", {0, 48, 16, VERTS});
    record("GX2DrawEx", {4, 3, 0, 1});
    record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
    struct Probe final : RasterBackend {
            unsigned vertexStages{}, vertexTextures{};
            bool supportsVertexStage() const override { return true; }
            std::optional<RasterResult> render(const RasterDraw &draw) override
            {
                vertexStages += bool(draw.vertexStage.shader);
                vertexTextures += draw.textures.size();
                return std::nullopt;
            }
    };
    auto probe = std::make_shared<Probe>();
    Gx2Replayer replay;
    replay.setRasterBackend(probe);
    replay.replay(gx2Stream(), &cpu->m_memory);
    EXPECT_EQ(probe->vertexStages, 1u);
    EXPECT_EQ(probe->vertexTextures, 1u);
    const auto &reference = replay.framebuffer();
    EXPECT_EQ((std::array{reference[0], reference[1], reference[2], reference[3]}), (std::array<std::uint8_t, 4>{0, 255, 0, 255}));
    if (!std::getenv("WEMU_TEST_VULKAN"))
        return;
    Gx2Replayer native;
    auto backend = std::make_shared<VulkanRasterBackend>(true, true);
    native.setRasterBackend(backend);
    native.setNativeVerificationInterval(1);
    native.replay(gx2Stream(), &cpu->m_memory);
    EXPECT_EQ(backend->completedDraws(), 1u) << backend->lastError();
    EXPECT_EQ(native.differingNativeDraws(), 0u);
    EXPECT_EQ(native.framebuffer(), reference);
}

TEST_F(Gx2CaptureTest, LinearVolumeAndArrayAttachmentsKeepDistinctRenderedSlices)
{
    using namespace Core::Gfx;
    constexpr unsigned VS = 0x28005000, PS = 0x28006000, VSP = 0x28007000, PSP = 0x28008000;
    constexpr unsigned FETCH = 0x28001000, ATTRS = 0x28003000, VERTS = 0x28010000;
    constexpr unsigned COLOR = 0x28009000, SECOND = 0x2800A000;
    const auto record = [&](const char *name, std::initializer_list<unsigned> args) {
        unsigned reg = 3;
        for (const auto arg: args)
            cpu->m_gpr[reg++] = arg;
        call(name);
    };
    const std::array<unsigned, 8> attrs{0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    for (unsigned i = 0; i < attrs.size(); ++i)
        cpu->m_memory.write<unsigned>(ATTRS + i * 4, attrs[i]);
    record("GX2InitFetchShaderEx", {FETCH, 0x28002000, 1, ATTRS, 0, 0});
    const std::array<std::array<float, 4>, 3> vertices{{{-1, 1, 0, 1}, {3, 1, 0, 1}, {-1, -3, 0, 1}}};
    for (unsigned v = 0; v < vertices.size(); ++v)
        for (unsigned c = 0; c < 4; ++c)
            cpu->m_memory.write<unsigned>(VERTS + v * 16 + c * 4, std::bit_cast<unsigned>(vertices[v][c]));
    for (unsigned i = 0; i < 0x200; i += 4) {
        cpu->m_memory.write<unsigned>(VS + i, 0);
        cpu->m_memory.write<unsigned>(PS + i, 0);
    }
    cpu->m_memory.write<unsigned>(VS + 0xC, 1);
    cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF00);
    cpu->m_memory.write<unsigned>(VS + 0x14, 0xFFFFFFFF);
    cpu->m_memory.write<unsigned>(VS + 0x18, 0xFFFFFFFF);
    const std::array<unsigned, 2> vertex{60u | (1u << 13) | (1u << 15), (0x28u << 23) | (1u << 21) | 0x688u};
    std::vector<unsigned> pixel{2, (8u << 26) | (7u << 18), 0, (0x28u << 23) | (1u << 21) | (1u << 17) | 0x688u};
    for (unsigned reg = 0; reg < 2; ++reg)
        for (unsigned c = 0; c < 4; ++c) {
            pixel.push_back((c == reg || c == 3 ? 249u : 248u) | (c == 3 ? 1u << 31 : 0));
            pixel.push_back(16u | (0x19u << 7) | (reg << 21) | (c << 29));
        }
    const auto shader = [&](unsigned header, unsigned offset, unsigned ptr, const auto &words) {
        cpu->m_memory.write<unsigned>(header + offset, words.size() * 4);
        cpu->m_memory.write<unsigned>(header + offset + 4, ptr);
        for (unsigned i = 0; i < words.size(); ++i)
            cpu->m_memory.write<unsigned>(ptr + i * 4, std::byteswap(words[i]));
    };
    shader(VS, 0xD0, VSP, vertex);
    shader(PS, 0xA4, PSP, pixel);
    for (const auto [dimension, format, bytes]:
         {std::array{2u, 0x1Au, 4u}, std::array{5u, 0x1Au, 4u}, std::array{5u, 0x806u, 2u}, std::array{5u, 0x810u, 4u}, std::array{5u, 0x81Eu, 8u}}) {
        SCOPED_TRACE(std::format("dimension={} format={:X}", dimension, format));
        gx2Stream().clear();
        surface(COLOR, 0x28040000, 128 * bytes, 8, 8, 8, 1);
        surface(SECOND, 0x28040000, 128 * bytes, 8, 8, 8, 1);
        for (const auto header: {COLOR, SECOND}) {
            cpu->m_memory.write<unsigned>(header, dimension);
            cpu->m_memory.write<unsigned>(header + 0xC, 2);
            cpu->m_memory.write<unsigned>(header + 0x14, format);
        }
        for (const auto header: {COLOR, SECOND}) {
            cpu->m_memory.write<unsigned>(header + 0x74, 0);
            cpu->m_memory.write<unsigned>(header + 0x78, 0);
            cpu->m_memory.write<unsigned>(header + 0x7C, 1);
        }
        cpu->m_memory.write<unsigned>(SECOND + 0x78, 1);
        record("GX2SetColorBuffer", {COLOR, 0});
        record("GX2SetColorBuffer", {SECOND, 1});
        record("GX2SetColorControl", {0xCC, 0, 0, 1});
        record("GX2SetTargetChannelMasks", {15, 15, 0, 0, 0, 0, 0, 0});
        cpu->m_fpr[1] = cpu->m_fpr[2] = 0;
        cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
        record("GX2SetViewport", {});
        record("GX2SetFetchShader", {FETCH});
        record("GX2SetVertexShader", {VS});
        record("GX2SetPixelShader", {PS});
        record("GX2SetAttribBuffer", {0, 48, 16, VERTS});
        record("GX2DrawEx", {4, 3, 0, 1});
        record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
        const auto captured = gx2Stream();
        for (bool native: {false, true}) {
            if (native && !std::getenv("WEMU_TEST_VULKAN"))
                continue;
            Gx2Replayer replay;
            auto backend = std::make_shared<VulkanRasterBackend>(true, true);
            if (native)
                replay.setRasterBackend(backend);
            replay.setNativeVerificationInterval(1);
            replay.replay(captured, &cpu->m_memory);
            EXPECT_EQ((std::array{replay.framebuffer()[0], replay.framebuffer()[1], replay.framebuffer()[2], replay.framebuffer()[3]}),
                      (std::array<std::uint8_t, 4>{255, 0, 0, 255}));
            if (native) {
                EXPECT_EQ(backend->completedDraws(), 2u) << backend->lastError();
                EXPECT_EQ(replay.differingNativeDraws(), 0u);
            }
            gx2Stream().clear();
            record("GX2CopyColorBufferToScanBuffer", {SECOND, 1});
            replay.replay(gx2Stream(), &cpu->m_memory);
            EXPECT_EQ((std::array{replay.framebuffer()[0], replay.framebuffer()[1], replay.framebuffer()[2], replay.framebuffer()[3]}),
                      (std::array<std::uint8_t, 4>{0, std::uint8_t(format == 0x806 ? 0 : 255), 0, 255}));
        }
    }
}

TEST_F(Gx2CaptureTest, CopyLinearVolumeSliceRespectsPitchAndDepth)
{
    constexpr unsigned src = 0x28001000, dst = 0x28002000, in = 0x28010000, out = 0x28020000;
    surface(src, in, 8, 2, 2, 2, 16);
    surface(dst, out, 16, 2, 2, 4, 0);
    for (auto header : {src, dst}) {
        cpu->m_memory.write<unsigned>(header, 2);
        cpu->m_memory.write<unsigned>(header + 12, 2);
        cpu->m_memory.write<unsigned>(header + 20, 1);
    }
    cpu->m_memory.write<unsigned>(in + 4, 0x11223344);
    std::memset(cpu->m_memory.hostPtr(out), 0x55, 16);
    cpu->m_gpr[3] = src;
    cpu->m_gpr[6] = dst;
    cpu->m_gpr[4] = cpu->m_gpr[7] = 0;
    cpu->m_gpr[5] = cpu->m_gpr[8] = 1;
    call("GX2CopySurface");
    EXPECT_EQ(cpu->m_memory.read<unsigned>(out + 4), 0x55555555u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(out + 8), 0x11225555u);
    EXPECT_EQ(cpu->m_memory.read<unsigned>(out + 12), 0x33445555u);
}

// An 8x8 color and depth scene drawn with small hand-assembled shaders.
class Gx2SceneTest : public Gx2CaptureTest {
    protected:
        static constexpr unsigned COLOR = 0x28001000, DEPTH = 0x28002000, VS = 0x28003000, PS = 0x28004000, VS_CODE = 0x28005000,
                                  PS_CODE = 0x28006000, VERTICES = 0x28008000, INDICES = 0x2800A000, INSTANCES = 0x2800B000, UNIFORMS = 0x2800C000;
        static constexpr unsigned EXPORT = Core::Gfx::Latte::CF_EXP << 23, DONE = (Core::Gfx::Latte::CF_EXP_DONE << 23) | (1u << 21);
        std::shared_ptr<Core::Gfx::VulkanRasterBackend> backend;

        void SetUp() override
        {
            Gx2CaptureTest::SetUp();
            if (std::getenv("WEMU_TEST_VULKAN") && Core::Gfx::SpirvCompiler::available())
                backend = std::make_shared<Core::Gfx::VulkanRasterBackend>();
        }
        static void record(const char *name, std::initializer_list<unsigned> args)
        {
            unsigned r = 3;
            for (const auto arg: args)
                cpu->m_gpr[r++] = arg;
            call(name);
        }
        static void code(unsigned address, const std::vector<unsigned> &words)
        {
            for (unsigned i = 0; i < words.size(); ++i)
                cpu->m_memory.write<unsigned>(address + i * 4, std::byteswap(words[i]));
        }
        static void floats(unsigned address, std::initializer_list<float> values)
        {
            for (const auto value: values) {
                cpu->m_memory.write<unsigned>(address, std::bit_cast<unsigned>(value));
                address += 4;
            }
        }
        // One ALU instruction: dst.dstChannel = op(a, b), closing its group.
        static std::array<unsigned, 2> alu(unsigned op, unsigned dst, unsigned channel, unsigned a, unsigned aChannel, unsigned b = 0,
                                           unsigned bChannel = 0)
        {
            return {(1u << 31) | a | (aChannel << 10) | (b << 13) | (bChannel << 23), 16u | (op << 7) | (dst << 21) | (channel << 29)};
        }
        // Runs the ALU instructions, then exports R1 as the position and `parameter` as parameter 0.
        static std::vector<unsigned> vertexProgram(std::initializer_list<std::array<unsigned, 2>> instructions, unsigned parameter)
        {
            std::vector<unsigned> words;
            if (instructions.size())
                words = {3, (8u << 26) | (unsigned(instructions.size() - 1) << 18)};
            words.insert(words.end(), {60u | (1u << 13) | (1u << 15), EXPORT | 0x688u, (2u << 13) | (parameter << 15), DONE | 0x688u});
            for (const auto &instruction: instructions)
                words.insert(words.end(), instruction.begin(), instruction.end());
            return words;
        }
        void header(unsigned address, unsigned offset, unsigned program, unsigned words)
        {
            for (unsigned i = 0; i < 0x200; i += 4)
                cpu->m_memory.write<unsigned>(address + i, 0);
            cpu->m_memory.write<unsigned>(address + offset, words * 4);
            cpu->m_memory.write<unsigned>(address + offset + 4, program);
        }
        void begin(const std::vector<unsigned> &vertex, const std::vector<unsigned> &pixel, unsigned attributes)
        {
            header(VS, 0xD0, VS_CODE, unsigned(vertex.size()));
            header(PS, 0xA4, PS_CODE, unsigned(pixel.size()));
            cpu->m_memory.write<unsigned>(VS + 0x40, attributes);
            for (unsigned i = 0; i < attributes; ++i)
                cpu->m_memory.write<unsigned>(VS + 0x44 + i * 4, i);
            cpu->m_memory.write<unsigned>(VS + 0xC, 1);
            cpu->m_memory.write<unsigned>(VS + 0x10, 0xFFFFFF00);
            cpu->m_memory.write<unsigned>(PS + 0x10, 1);
            code(VS_CODE, vertex);
            code(PS_CODE, pixel);
            surface(COLOR, 0x28040000, 8 * 8 * 4, 8, 8, 8, 1);
            surface(DEPTH, 0x28050000, 8 * 8 * 4, 8, 8, 8, 1);
            cpu->m_memory.write<unsigned>(DEPTH + 0x14, 0x80E);
            target();
        }
        void target()
        {
            Core::Gfx::gx2Stream().clear();
            for (unsigned c = 1; c <= 4; ++c)
                cpu->m_fpr[c] = 0;
            record("GX2ClearColor", {COLOR});
            record("GX2SetColorBuffer", {COLOR, 0});
            record("GX2SetColorControl", {0xCC, 0, 0, 1});
            cpu->m_fpr[1] = cpu->m_fpr[2] = cpu->m_fpr[5] = 0;
            cpu->m_fpr[3] = cpu->m_fpr[4] = 8;
            cpu->m_fpr[6] = 1;
            record("GX2SetViewport", {});
            record("GX2SetScissor", {0, 0, 8, 8});
            record("GX2SetVertexShader", {VS});
            record("GX2SetPixelShader", {PS});
            // With c8 and c9 null, the reference takes a vertex at the exact center of the screen
            // for a lost projection. No program here reads them.
            for (unsigned i = 0; i < 4; ++i)
                cpu->m_memory.write<unsigned>(UNIFORMS + i * 4, std::bit_cast<unsigned>(1.f));
            record("GX2SetVertexUniformReg", {32, 4, UNIFORMS});
        }
        static void fetch(std::initializer_list<std::uint32_t> layout)
        {
            Core::Gfx::Gx2Command command{Core::Gfx::Gx2Cmd::SetFetchShader};
            command.payload = std::vector<std::uint32_t>(layout);
            Core::Gfx::gx2Stream().push(command);
        }
        static void present()
        {
            record("GX2CopyColorBufferToScanBuffer", {COLOR, 1});
            Core::Gfx::gx2Stream().push(Core::Gfx::Gx2Command{Core::Gfx::Gx2Cmd::SwapScanBuffers});
        }
        static std::array<unsigned, 3> pixel(const Core::Gfx::Gx2Replayer &replayer, unsigned x, unsigned y)
        {
            const auto offset = scanOffset(x, y, 8, 8);
            const auto &frame = replayer.framebuffer();
            return {frame[offset], frame[offset + 1], frame[offset + 2]};
        }
        // Replays the recorded frame on the CPU, checks that the GPU draws the same, and returns the CPU's.
        std::unique_ptr<Core::Gfx::Gx2Replayer> replayBoth(unsigned draws)
        {
            using namespace Core::Gfx;
            auto reference = std::make_unique<Gx2Replayer>();
            reference->replay(gx2Stream(), &cpu->m_memory);
            if (backend) {
                const auto before = backend->completedDraws();
                Gx2Replayer native;
                native.setRasterBackend(backend);
                native.setNativeVerificationInterval(0);
                native.replay(gx2Stream(), &cpu->m_memory);
                EXPECT_EQ(backend->completedDraws(), before + draws) << backend->lastError();
                EXPECT_EQ(native.framebuffer(), reference->framebuffer());
            }
            return reference;
        }
};

TEST_F(Gx2SceneTest, InstancedDrawsRepeatTheirPrimitivesWithPerInstanceAttributes)
{
    using namespace Core::Gfx::Latte;
    // Position = corner + instance offset; the color is the instance attribute.
    const auto vertex = vertexProgram({alu(0, 1, 0, 1, 0, 2, 0), alu(0, 1, 1, 1, 1, 2, 1)}, 2);
    for (const bool indexed: {false, true})
        for (const unsigned mode: {4u, 5u, 6u, 0x13u})
            for (const unsigned divisor: {1u, 2u}) {
                SCOPED_TRACE(std::format("indexed={} mode={} divisor={}", indexed, mode, divisor));
                begin(vertex, {0, DONE | 0x688u}, 2);
                fetch({0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 1, 0, 0x813, 1, divisor, 0x00010203, 3});
                // One quadrant, starting at vertex 2 to check the base vertex too.
                const float corners[4][2]{{-1, 1}, {0, 1}, {-1, 0}, {0, 0}};
                const auto order = mode == 4                   ? std::vector<unsigned>{0, 1, 2, 2, 1, 3}
                                   : mode == 5 || mode == 0x13 ? std::vector<unsigned>{0, 1, 3, 2}
                                                               : std::vector<unsigned>{0, 1, 2, 3};
                for (unsigned i = 0; i < order.size(); ++i) {
                    floats(VERTICES + (i + 2) * 16, {corners[order[i]][0], corners[order[i]][1], 0, 1});
                    cpu->m_memory.write<std::uint16_t>(INDICES + i * 2, std::uint16_t(i));
                }
                // The draw starts at instance 3; the first three elements would cover the target.
                for (unsigned i = 0; i < 3; ++i)
                    floats(INSTANCES + i * 16, {0, 0, 0, 1});
                floats(INSTANCES + 3 * 16, {0, 0, .2f, 1, 1, 0, .4f, 1, 0, -1, .6f, 1, 1, -1, .8f, 1});
                record("GX2SetAttribBuffer", {0, 8 * 16, 16, VERTICES});
                record("GX2SetAttribBuffer", {1, 7 * 16, 16, INSTANCES});
                const auto count = unsigned(order.size()), instances = 4 * divisor;
                if (indexed)
                    record("GX2DrawIndexedEx2", {mode, count, 4, INDICES, 2, instances, 3});
                else
                    record("GX2DrawEx2", {mode, count, 2, instances, 3});
                present();
                const auto replayer = replayBoth(1);
                for (unsigned y = 0; y < 8; ++y)
                    for (unsigned x = 0; x < 8; ++x) {
                        const unsigned right = x / 4, quadrant = right + y / 4 * 2;
                        ASSERT_EQ(pixel(*replayer, x, y), (std::array{right * 255, 0u, 51 * (quadrant + 1)})) << x << ',' << y;
                    }
            }
}

TEST_F(Gx2SceneTest, DrawsWithoutABaseInstanceStartAtTheFirstInstance)
{
    begin(vertexProgram({}, 2), {0, DONE | 0x688u}, 2);
    floats(VERTICES, {-1, 1, 0, 1, 3, 1, 0, 1, -1, -3, 0, 1});
    floats(INSTANCES, {.2f, .4f, .6f, 1, 1, 1, 1, 1});
    for (unsigned i = 0; i < 3; ++i)
        cpu->m_memory.write<std::uint16_t>(INDICES + i * 2, std::uint16_t(i));
    for (const bool indexed: {false, true}) {
        SCOPED_TRACE(indexed);
        target();
        fetch({0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 1, 0, 0x813, 1, 1, 0x00010203, 3});
        record("GX2SetAttribBuffer", {0, 48, 16, VERTICES});
        record("GX2SetAttribBuffer", {1, 32, 16, INSTANCES});
        // The registers after the last argument hold whatever the title left there.
        if (indexed)
            record("GX2DrawIndexedEx", {4, 3, 4, INDICES, 0, 1, 1, 1});
        else
            record("GX2DrawEx", {4, 3, 0, 1, 1, 1});
        present();
        EXPECT_EQ(pixel(*replayBoth(1), 4, 4), (std::array{51u, 102u, 153u}));
    }
}

TEST_F(Gx2SceneTest, VertexProgramsReadTheirInstanceIndex)
{
    using namespace Core::Gfx::Latte;
    // R2.x = float(instance index) moves the second instance right and colors it red.
    auto vertex = vertexProgram({alu(OP2_INT_TO_FLT, 2, 0, 0, 3), alu(0, 1, 0, 1, 0, 2, 0)}, 2);
    vertex[5] = DONE | 0xB20u; // (x, 0, 0, 1)
    begin(vertex, {0, DONE | 0x688u}, 1);
    fetch({0, 0, 0, 0x813, 0, 0, 0x00010203, 3});
    floats(VERTICES, {-1, 1, 0, 1, 0, 1, 0, 1, -1, -1, 0, 1, 0, -1, 0, 1});
    record("GX2SetAttribBuffer", {0, 64, 16, VERTICES});
    record("GX2DrawEx", {6, 4, 0, 2});
    present();
    const auto replayer = replayBoth(1);
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x)
            ASSERT_EQ(pixel(*replayer, x, y), (std::array{x < 4 ? 0u : 255u, 0u, 0u})) << x << ',' << y;
}

TEST_F(Gx2SceneTest, ShadersLoadedOverFreedOnesReplaceThem)
{
    using namespace Core::Gfx;
    begin(vertexProgram({}, 1), {0, DONE | 0x688u}, 1);
    const auto draw = [&] {
        target();
        fetch({0, 0, 0, 0x813, 0, 0, 0x00010203, 3});
        floats(VERTICES, {-1, 1, 0, 1, 3, 1, 0, 1, -1, -3, 0, 1});
        record("GX2SetAttribBuffer", {0, 48, 16, VERTICES});
        record("GX2DrawEx", {4, 3, 0, 1});
        present();
    };
    Gx2Replayer replayer;
    replayer.setRasterBackend(backend);
    draw();
    replayer.replay(gx2Stream(), &cpu->m_memory);
    // The color is the position: blue holds Z, which is 0.
    EXPECT_EQ(pixel(replayer, 7, 0)[2], 0u);
    // Same structures and addresses, new bytecode: blue reads W instead, then red does as well.
    code(PS_CODE, {0, DONE | 0x6C8u});
    draw();
    replayer.replay(gx2Stream(), &cpu->m_memory);
    EXPECT_EQ(pixel(replayer, 7, 0)[2], 255u);
    EXPECT_EQ(pixel(replayer, 0, 7)[0], 0u);
    auto vertex = vertexProgram({}, 1);
    vertex[3] = DONE | 0x68Bu; // X takes W
    code(VS_CODE, vertex);
    draw();
    replayer.replay(gx2Stream(), &cpu->m_memory);
    EXPECT_EQ(pixel(replayer, 0, 7)[0], 255u);
}

TEST_F(Gx2SceneTest, FetchShadersLoadedOverFreedOnesReplaceTheirLayout)
{
    using namespace Core::Gfx;
    constexpr unsigned FETCH = 0x28020000, PROGRAM = 0x28021000, STREAMS = 0x28022000;
    // Semantic 0 from buffer 0: four 16-bit floats, or two 32-bit floats.
    const auto microcode = [](unsigned dataFormat, unsigned endian) {
        return std::vector<unsigned>{2,
                                     (1u << 31) | (Latte::CF_VTX << 23),
                                     0,
                                     (1u << 31) | (Latte::CF_RETURN << 23),
                                     1u | (160u << 8),
                                     (1u << 12) | (2u << 15) | (3u << 18) | (dataFormat << 22),
                                     endian << 16,
                                     0};
    };
    const auto format = [&] {
        gx2Stream().clear();
        record("GX2SetFetchShader", {FETCH});
        const auto &payload = gx2Stream().commands().back().payload;
        return payload.size() == 8 ? payload[3] & 0xFF : ~0u;
    };
    header(FETCH, 8, 0, 8);
    cpu->m_memory.write<unsigned>(FETCH + 0xC, PROGRAM);
    code(PROGRAM, microcode(0x20, 1));
    EXPECT_EQ(format(), 0x0Fu);
    EXPECT_EQ(format(), 0x0Fu);
    code(PROGRAM, microcode(0x1E, 2));
    EXPECT_EQ(format(), 0x0Du);
    // A shader built by the library over a loaded one, and the reverse.
    const std::array<std::uint32_t, 8> stream{0, 0, 0, 0x813, 0, 0, 0x00010203, 3};
    for (unsigned i = 0; i < stream.size(); ++i)
        cpu->m_memory.write<unsigned>(STREAMS + i * 4, stream[i]);
    record("GX2InitFetchShaderEx", {FETCH, PROGRAM, 1, STREAMS, 0, 0});
    EXPECT_EQ(format(), 0x13u);
    code(PROGRAM, microcode(0x1E, 2));
    EXPECT_EQ(format(), 0x0Du);
}

TEST_F(Gx2SceneTest, ThickVolumesAreSampledCopiedAndDrawnSliceBySlice)
{
    using namespace Core::Gfx;
    constexpr unsigned LINEAR = 0x28020000, VOLUME = 0x28021000, SAMPLER = 0x28022000, SLICE = 0x28023000, LINEAR_IMAGE = 0x28100000,
                       IMAGE = 0x28200000;
    // Samples resource 0 at the interpolated color.
    const std::vector<unsigned> sample{
            2, 1u << 23, 0, DONE | 0x688u, 0x10u, (1u << 12) | (2u << 15) | (3u << 18) | (0xFu << 28), (1u << 23) | (2u << 26) | (3u << 29), 0};
    for (const unsigned size: {8u, 32u}) { // micro and macro tiles
        SCOPED_TRACE(size);
        begin(vertexProgram({}, 2), sample, 2);
        const auto volume = [&](unsigned address, unsigned tile, unsigned image) {
            surface(address, image, 0, size, size, 0, tile);
            cpu->m_memory.write<unsigned>(address, 2);
            cpu->m_memory.write<unsigned>(address + 0xC, 8);
            record("GX2CalcSurfaceSizeAndAlignment", {address});
            cpu->m_memory.write<unsigned>(address + 0x74, 0);
            cpu->m_memory.write<unsigned>(address + 0x78, 0);
            cpu->m_memory.write<unsigned>(address + 0x7C, 1);
            cpu->m_memory.write<unsigned>(address + 0x80, 8);
            cpu->m_memory.write<unsigned>(address + 0x84, 0x00010203);
        };
        volume(LINEAR, 16, LINEAR_IMAGE);
        volume(VOLUME, 0, IMAGE);
        EXPECT_EQ(cpu->m_memory.read<unsigned>(VOLUME + 0x30), size == 8 ? 3u : 7u);
        const auto texel = [&](unsigned x, unsigned y, unsigned z) { return std::array{x * 7 + 1, y * 5 + 2, z * 20 + 3}; };
        for (unsigned z = 0; z < 8; ++z)
            for (unsigned y = 0; y < size; ++y)
                for (unsigned x = 0; x < size; ++x) {
                    const auto c = texel(x, y, z);
                    cpu->m_memory.write<unsigned>(LINEAR_IMAGE + ((z * size + y) * size + x) * 4, c[0] << 24 | c[1] << 16 | c[2] << 8 | 255);
                }
        for (unsigned z = 0; z < 8; ++z)
            record("GX2CopySurface", {LINEAR, 0, z, VOLUME, 0, z});
        for (unsigned i = 0; i < 12; i += 4)
            cpu->m_memory.write<unsigned>(SAMPLER + i, 0);
        const auto draw = [&](unsigned z) {
            // Off the texel edges, where the CPU and the GPU may round differently.
            const auto w = (float(z) + .5f) / 8, near = 1.f / 64, far = 2 + near;
            floats(VERTICES, {-1, 1, 0, 1, near, near, w, 1, 3, 1, 0, 1, far, near, w, 1, -1, -3, 0, 1, near, far, w, 1});
            fetch({0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3});
            record("GX2SetAttribBuffer", {0, 96, 32, VERTICES});
            record("GX2SetPixelTexture", {VOLUME, 0});
            record("GX2SetPixelSampler", {SAMPLER, 0});
            record("GX2DrawEx", {4, 3, 0, 1});
            present();
        };
        for (const unsigned z: {0u, 1u, 3u, 6u}) {
            SCOPED_TRACE(z);
            target();
            draw(z);
            const auto replayer = replayBoth(1);
            for (unsigned y = 0; y < 8; ++y)
                for (unsigned x = 0; x < 8; ++x)
                    ASSERT_EQ(pixel(*replayer, x, y), texel((2 * x + 1) * size / 16, (2 * y + 1) * size / 16, z)) << x << ',' << y;
        }
        // Slices are also color attachments.
        for (unsigned word = 0; word < 0x9C; word += 4)
            cpu->m_memory.write<unsigned>(SLICE + word, word < 0x74 ? cpu->m_memory.read<unsigned>(VOLUME + word) : 0);
        cpu->m_memory.write<unsigned>(SLICE + 0x7C, 1);
        target();
        for (const unsigned z: {5u, 6u}) {
            cpu->m_memory.write<unsigned>(SLICE + 0x78, z);
            cpu->m_fpr[1] = z == 5;
            cpu->m_fpr[2] = z == 6;
            cpu->m_fpr[3] = 0;
            cpu->m_fpr[4] = 1;
            record("GX2ClearColor", {SLICE});
        }
        draw(6);
        EXPECT_EQ(pixel(*replayBoth(1), 3, 3), (std::array{0u, 255u, 0u}));
    }
}

TEST_F(Gx2SceneTest, VolumeMipLevelsSurviveACopyThroughThickTiles)
{
    constexpr unsigned STAGING = 0x28020000, VOLUME = 0x28021000, BACK = 0x28022000;
    for (const auto &[format, block, bytes]: {std::array{1u, 1u, 1u}, std::array{0x34u, 4u, 8u}}) {
        SCOPED_TRACE(format);
        const auto volume = [&](unsigned address, unsigned tile, unsigned image) {
            surface(address, 0, 0, 32, 32, 0, tile);
            cpu->m_memory.write<unsigned>(address, 2);
            cpu->m_memory.write<unsigned>(address + 0xC, 32);
            cpu->m_memory.write<unsigned>(address + 0x10, 6);
            cpu->m_memory.write<unsigned>(address + 0x14, format);
            record("GX2CalcSurfaceSizeAndAlignment", {address});
            cpu->m_memory.write<unsigned>(address + 0x24, image);
            cpu->m_memory.write<unsigned>(address + 0x2C, image + 0x80000);
        };
        volume(STAGING, 16, 0x28100000);
        volume(VOLUME, 0, 0x28200000);
        volume(BACK, 16, 0x28300000);
        EXPECT_EQ(cpu->m_memory.read<unsigned>(VOLUME + 0x30), 7u);
        ASSERT_EQ(cpu->m_memory.read<unsigned>(VOLUME + 0x10), 6u);
        ASSERT_GT(cpu->m_memory.read<unsigned>(VOLUME + 0x28), 0u);
        const auto image = cpu->m_memory.read<unsigned>(STAGING + 0x20), mips = cpu->m_memory.read<unsigned>(STAGING + 0x28);
        ASSERT_EQ(image, 32 / block * 32 / block * 32 * bytes);
        ASSERT_LE(cpu->m_memory.read<unsigned>(VOLUME + 0x20), 0x80000u);
        for (const auto &[start, size]: {std::array{0u, image}, std::array{0x80000u, mips}})
            for (unsigned i = 0; i < size; ++i) {
                cpu->m_memory.write<std::uint8_t>(0x28100000 + start + i, std::uint8_t((i * 2654435761u + start) >> 24));
                cpu->m_memory.write<std::uint8_t>(0x28300000 + start + i, 0);
            }
        for (unsigned level = 0; level < 6; ++level)
            for (unsigned z = 0; z < 32u >> level; ++z)
                record("GX2CopySurface", {STAGING, level, z, VOLUME, level, z});
        for (unsigned level = 0; level < 6; ++level)
            for (unsigned z = 0; z < 32u >> level; ++z)
                record("GX2CopySurface", {VOLUME, level, z, BACK, level, z});
        for (const auto &[start, size]: {std::array{0u, image}, std::array{0x80000u, mips}})
            for (unsigned i = 0; i < size; ++i)
                ASSERT_EQ(cpu->m_memory.read<std::uint8_t>(0x28300000 + start + i), cpu->m_memory.read<std::uint8_t>(0x28100000 + start + i))
                        << start << '+' << i;
    }
}

TEST_F(Gx2SceneTest, CopiedArraySlicesAreWhereTheGpuReadsThem)
{
    using namespace Core::Gfx;
    // Macro tiled slices rotate their banks: a copy must land where the sampler looks.
    constexpr unsigned LINEAR = 0x28020000, ARRAY = 0x28021000, LINEAR_IMAGE = 0x28100000, IMAGE = 0x28200000;
    for (const auto &[address, tile, image]: {std::array{LINEAR, 16u, LINEAR_IMAGE}, std::array{ARRAY, 4u, IMAGE}}) {
        surface(address, image, 0, 64, 32, 0, tile);
        cpu->m_memory.write<unsigned>(address, 5);
        cpu->m_memory.write<unsigned>(address + 0xC, 3);
        record("GX2CalcSurfaceSizeAndAlignment", {address});
    }
    for (unsigned i = 0; i < 64 * 32 * 3; ++i)
        cpu->m_memory.write<unsigned>(LINEAR_IMAGE + i * 4, i);
    for (unsigned z = 0; z < 3; ++z)
        record("GX2CopySurface", {LINEAR, 0, z, ARRAY, 0, z});
    const auto pitch = cpu->m_memory.read<unsigned>(ARRAY + 0x3C), swizzle = cpu->m_memory.read<unsigned>(ARRAY + 0x34);
    const auto sliceBytes = cpu->m_memory.read<unsigned>(ARRAY + 0x20) / 3;
    for (unsigned i = 0; i < 64 * 32 * 3; ++i)
        ASSERT_EQ(cpu->m_memory.read<unsigned>(IMAGE + slicedElementOffset(i % 64, i / 64 % 32, i / 2048, pitch, sliceBytes, 32, 4, swizzle)), i);
}

TEST_F(Gx2SceneTest, AlphaTestCutsTheDepthOfMaskedColorDraws)
{
    // Color and alpha come from the vertices: alpha is 0 on the left half and 1 on the right.
    begin(vertexProgram({}, 2), {0, DONE | 0x688u}, 2);
    cpu->m_fpr[1] = 1;
    const auto quads = [&](unsigned address, float z, std::initializer_list<float> alphas) {
        for (unsigned side = 0; side < 2; ++side) {
            const auto x = float(side) - 1, alpha = alphas.begin()[side];
            floats(address + side * 128,
                   {x, 1, z, 1, 1, 1, 1, alpha, x + 1, 1, z, 1, 1, 1, 1, alpha, x + 1, -1, z, 1, 1, 1, 1, alpha, x, -1, z, 1, 1, 1, 1, alpha});
        }
    };
    quads(VERTICES, -.5f, {0, 1});
    quads(VERTICES + 256, .5f, {1, 1});
    record("GX2ClearDepthStencilEx", {DEPTH, 0, 1});
    record("GX2SetDepthBuffer", {DEPTH});
    record("GX2SetDepthOnlyControl", {1, 1, 1});
    fetch({0, 0, 0, 0x813, 0, 0, 0x00010203, 3, 1, 0, 16, 0x813, 0, 0, 0x00010203, 3});
    record("GX2SetAttribBuffer", {0, 512, 32, VERTICES});
    // Depth alone, where alpha reaches the reference.
    record("GX2SetTargetChannelMasks", {0, 0, 0, 0, 0, 0, 0, 0});
    record("GX2SetColorControl", {0xCC, 0, 0, 0});
    cpu->m_fpr[1] = .5;
    record("GX2SetAlphaTest", {1, 6});
    record("GX2DrawEx", {0x13, 8, 0, 1});
    // White behind it only shows through the left half.
    record("GX2SetTargetChannelMasks", {15, 0, 0, 0, 0, 0, 0, 0});
    record("GX2SetColorControl", {0xCC, 0, 0, 1});
    record("GX2SetAlphaTest", {0, 7});
    record("GX2DrawEx", {0x13, 8, 8, 1});
    present();
    const auto replayer = replayBoth(2);
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x)
            ASSERT_EQ(pixel(*replayer, x, y)[0], x < 4 ? 255u : 0u) << x << ',' << y;
}
