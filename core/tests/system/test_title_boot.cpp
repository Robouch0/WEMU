/*
** EPITECH PROJECT, 2026
** core
** File description:
** test_title_boot -- end-to-end boot of the homebrew titles shipped in games/
*/

// Integration test of the full flow, the way core/src/main.cpp runs a title: the RPX
// file goes through the loader, the module is handed to the interpreter, the title's
// OS calls are answered by the HLE layer, and its frames reach the host presenter.
// No unit test covers that chain; this one runs on every pull request.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "binary/Loader.hpp"
#include "cpu/interpreter/Interpreter.hpp"
#include "cpu/memory/Memory.hpp"
#include "gfx/HostPresenter.hpp"
#include "gfx/Renderer.hpp"
#include "hle/AsyncCallbacks.hpp"
#include "hle/Coreinit.hpp"
#include "hle/CoreinitExtra.hpp"
#include "hle/Fs.hpp"
#include "hle/Gx2.hpp"
#include "hle/H264.hpp"
#include "hle/Libc.hpp"
#include "hle/StdlibHooks.hpp"
#include "hle/Whb.hpp"

namespace {
    // Host window that records what the title presents and closes after `framesWanted` frames.
    class RecordingPresenter final : public Core::Gfx::HostPresenter {
        public:
            explicit RecordingPresenter(std::uint64_t framesWanted) : m_framesWanted(framesWanted) {}

            bool connected() const override { return true; }
            std::vector<Command> poll(std::chrono::milliseconds) override
            {
                if (frames >= m_framesWanted)
                    return {{Action::Stop, 0}};
                return {};
            }
            bool present(std::span<const std::uint8_t> rgba, std::uint32_t w, std::uint32_t h, const Statistics &) override
            {
                ++frames;
                width = w;
                height = h;
                // Drawn means at least two colours: a cleared or never-written screen has one.
                bool drawn = false;
                for (std::size_t i = 4; i + 3 < rgba.size() && !drawn; i += 4)
                    drawn = !std::equal(rgba.begin() + static_cast<std::ptrdiff_t>(i), rgba.begin() + static_cast<std::ptrdiff_t>(i + 3),
                                        rgba.begin());
                framesWithContent += drawn ? 1 : 0;
                return true;
            }
            void paused(bool, const Statistics &) override {}

            std::uint64_t frames{}, framesWithContent{};
            std::uint32_t width{}, height{};

        private:
            std::uint64_t m_framesWanted;
    };

    struct BootResult {
            bool failed{};
            std::uint64_t frames{}, framesWithContent{};
            std::uint32_t width{}, height{};
    };

    // Same hand-off as core/src/main.cpp, with a recording presenter instead of a window.
    BootResult bootTitle(const std::filesystem::path &rpx, std::uint64_t frames)
    {
        Core::Loader loader(rpx.string());
        Core::Binary binary = std::move(loader).takeBinary();

        RegisterCoreinitFunctions();
        RegisterH264Functions();
        RegisterLibcFunctions();
        RegisterWhbFunctions();
        RegisterGx2Functions();
        RegisterFsFunctions();
        SetFsContentRoot((rpx.parent_path().parent_path() / "content").string());

        Core::Interpreter interpreter(std::move(binary));
        auto presenter = std::make_unique<RecordingPresenter>(frames);
        auto *recorder = presenter.get();
        Renderer renderer(std::move(presenter));
        interpreter.m_renderer = &renderer;
        Core::installStdlibHooks(interpreter, interpreter.m_binary);
        InstallMVPlayerHooks(interpreter);

        interpreter.m_gpr[1] = 0xC0FFFFF0u;
        interpreter.m_gpr[2] = interpreter.m_binary.sda2Base;
        interpreter.m_gpr[13] = interpreter.m_binary.sdaBase;
        const auto programName = rpx.filename().string();
        const auto argv = interpreter.m_memory.heapAllocate(8 + programName.size() + 1, 4);
        interpreter.m_memory.write<std::uint32_t>(argv, argv + 8);
        interpreter.m_memory.write<std::uint32_t>(argv + 4, 0);
        for (std::size_t i = 0; i <= programName.size(); ++i)
            interpreter.m_memory.write<std::uint8_t>(argv + 8 + static_cast<std::uint32_t>(i), i < programName.size() ? programName[i] : 0);
        interpreter.m_gpr[3] = 1u;
        interpreter.m_gpr[4] = argv;
        interpreter.m_lr = Core::RETURN_SENTINEL - Core::Memory::MemoryMap::ApplicationCode;
        interpreter.m_memory.write<std::uint32_t>(0xC0FFFFF0u, 0);

        interpreter.run();
        BootResult result{interpreter.failed(), recorder->frames, recorder->framesWithContent, recorder->width, recorder->height};
        interpreter.m_renderer = nullptr;
        ReleaseGx2HostResources();
        Core::Async::Reset();
        return result;
    }
} // namespace

class TitleBootTest : public ::testing::TestWithParam<std::string> {};

TEST_P(TitleBootTest, HomebrewTitleBootsAndPresentsDrawnFrames)
{
    const std::filesystem::path rpx = std::filesystem::path(WEMU_SOURCE_ROOT) / "games" / GetParam() / "code" / (GetParam() + ".rpx");
    ASSERT_TRUE(std::filesystem::exists(rpx)) << rpx;

    constexpr std::uint64_t framesWanted = 30;
    const auto result = bootTitle(rpx, framesWanted);

    EXPECT_FALSE(result.failed) << "the title faulted before presenting " << framesWanted << " frames";
    EXPECT_GE(result.frames, framesWanted) << "the title stopped presenting";
    EXPECT_GT(result.width, 0u);
    EXPECT_GT(result.height, 0u);
    EXPECT_GT(result.framesWithContent, 0u) << "every frame was blank: nothing the title drew reached the screen";
}

INSTANTIATE_TEST_SUITE_P(Homebrew, TitleBootTest, ::testing::Values("pong", "tetris", "pacman", "mario"),
                         [](const auto &info) { return info.param; });
