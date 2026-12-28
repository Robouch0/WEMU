#include <gtest/gtest.h>

#include "gfx/Renderer.hpp"

namespace {
    class TestPresenter final : public Core::Gfx::HostPresenter {
        public:
            bool open{true};
            std::vector<Command> commands, afterPause;
            std::vector<std::uint8_t> lastFrame;
            std::vector<bool> acknowledgements;
            Statistics lastStatistics{};
            unsigned frames{}, timedPolls{};
            bool connected() const override { return open; }
            std::vector<Command> poll(std::chrono::milliseconds wait) override
            {
                if (wait.count()) {
                    ++timedPolls;
                    return std::exchange(afterPause, {});
                }
                return std::exchange(commands, {});
            }
            bool present(std::span<const std::uint8_t> bytes, std::uint32_t, std::uint32_t, const Statistics &statistics) override
            {
                ++frames;
                lastFrame.assign(bytes.begin(), bytes.end());
                lastStatistics = statistics;
                return open;
            }
            void paused(bool paused, const Statistics &statistics) override
            {
                acknowledgements.push_back(paused);
                lastStatistics = statistics;
            }
    };
    using Action = Core::Gfx::HostPresenter::Action;
} // namespace

TEST(HostPresenterTest, RemoteFramesPreserveGuestPixelsWithoutAnSdlWindow)
{
    auto presenter = std::make_unique<TestPresenter>();
    auto *transport = presenter.get();
    Renderer renderer(std::move(presenter));
    const std::vector<std::uint8_t> frame(4 * 4 * 4, 37);
    renderer.flip_tv(frame.data(), 4, 4);
    EXPECT_EQ(transport->lastFrame, frame);
    EXPECT_EQ(transport->frames, 1u);
    EXPECT_EQ(renderer.guest_present_count(), 1u);
}

TEST(HostPresenterTest, FramesCarryTheGuestSwapInterval)
{
    auto presenter = std::make_unique<TestPresenter>();
    auto *transport = presenter.get();
    Renderer renderer(std::move(presenter));
    const std::vector<std::uint8_t> frame(4 * 4 * 4, 37);
    renderer.flip_tv(frame.data(), 4, 4, 2);
    EXPECT_EQ(transport->lastStatistics.swapInterval, 2u);
}

TEST(HostPresenterTest, WithoutAFrameLimitPresentsDoNotWait)
{
    auto presenter = std::make_unique<TestPresenter>();
    auto *transport = presenter.get();
    Renderer renderer(std::move(presenter));
    const std::vector<std::uint8_t> frame(4 * 4 * 4, 37);
    const auto elapsed = [&] {
        const auto started = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < 6; ++i)
            renderer.flip_tv(frame.data(), 4, 4);
        return std::chrono::steady_clock::now() - started;
    };
    // The first present starts the cadence: five refreshes at 60 Hz follow.
    EXPECT_GE(elapsed(), std::chrono::milliseconds(80));
    transport->commands = {{Action::FrameLimit, 0}};
    ASSERT_TRUE(renderer.poll_events());
    EXPECT_LT(elapsed(), std::chrono::milliseconds(40));
    // The player's own limit holds without the guest's.
    transport->commands = {{Action::MinimumSwapInterval, 2}};
    ASSERT_TRUE(renderer.poll_events());
    EXPECT_EQ(renderer.minimumSwapInterval(), 2u);
    EXPECT_GE(elapsed(), std::chrono::milliseconds(160));
    transport->commands = {{Action::FrameLimit, 1}, {Action::MinimumSwapInterval, 0}};
    ASSERT_TRUE(renderer.poll_events());
    EXPECT_GE(elapsed(), std::chrono::milliseconds(80));
}

TEST(HostPresenterTest, SafePauseAcknowledgementPreservesCountersAndStopsInput)
{
    auto presenter = std::make_unique<TestPresenter>();
    auto *transport = presenter.get();
    Renderer renderer(std::move(presenter));
    transport->commands = {{Action::Buttons, 0x8000}};
    ASSERT_TRUE(renderer.poll_events());
    EXPECT_EQ(renderer.get_buttons(), 0x8000u);
    renderer.record_movie_frame();
    transport->commands = {{Action::Pause, 0}};
    transport->afterPause = {{Action::Buttons, 0x0200}, {Action::Resume, 0}};
    ASSERT_TRUE(renderer.poll_events());
    ASSERT_TRUE(renderer.pause_requested());
    bool checkpoint{};
    renderer.service_pause([&] {
        checkpoint = true;
        EXPECT_EQ(renderer.get_buttons(), 0u);
        EXPECT_EQ(renderer.movie_frame_count(), 1u);
        EXPECT_EQ(transport->acknowledgements, std::vector<bool>{true});
    });
    EXPECT_TRUE(checkpoint);
    EXPECT_EQ(transport->acknowledgements, (std::vector<bool>{true, false}));
    EXPECT_EQ(transport->frames, 0u);
    EXPECT_EQ(transport->timedPolls, 1u);
    EXPECT_EQ(renderer.get_buttons(), 0u);
    EXPECT_EQ(renderer.sample_buttons(), 0u);
    EXPECT_EQ(renderer.movie_frame_count(), 1u);
}

TEST(HostPresenterTest, GuestInputSamplesPreserveTransitionOrderAndHeldState)
{
    auto presenter = std::make_unique<TestPresenter>();
    auto *transport = presenter.get();
    Renderer renderer(std::move(presenter));
    transport->commands = {{Action::Buttons, 0x8000}, {Action::Buttons, 0x8200}, {Action::Buttons, 0x0200}, {Action::Buttons, 0}};
    ASSERT_TRUE(renderer.poll_events());
    EXPECT_EQ(renderer.get_buttons(), 0u);
    for (const auto expected: {0x8000u, 0x8200u, 0x0200u, 0u, 0u})
        EXPECT_EQ(renderer.sample_buttons(), expected);
    transport->commands = {{Action::Buttons, 0x0200}, {Action::Buttons, 0x0200}};
    ASSERT_TRUE(renderer.poll_events());
    EXPECT_EQ(renderer.sample_buttons(), 0x0200u);
    EXPECT_EQ(renderer.sample_buttons(), 0x0200u);
    transport->commands = {{Action::Stop, 0}};
    EXPECT_FALSE(renderer.poll_events());
    EXPECT_EQ(renderer.sample_buttons(), 0u);
}

TEST(HostPresenterTest, InputBacklogIsBoundedAndCannotLeaveReleasedButtonsHeld)
{
    auto presenter = std::make_unique<TestPresenter>();
    auto *transport = presenter.get();
    Renderer renderer(std::move(presenter));
    for (unsigned i = 0; i < 80; ++i)
        transport->commands.push_back({Action::Buttons, i % 2 ? 0u : 0x8000u});
    ASSERT_TRUE(renderer.poll_events());
    unsigned presses{};
    for (unsigned i = 0; i < 80; ++i)
        presses += renderer.sample_buttons() != 0;
    EXPECT_EQ(presses, 16u); // Only the latest 32 state transitions are retained.
    EXPECT_EQ(renderer.sample_buttons(), 0u);
}

TEST(HostPresenterTest, StopDuringPauseDoesNotResumeTheGuest)
{
    auto presenter = std::make_unique<TestPresenter>();
    auto *transport = presenter.get();
    Renderer renderer(std::move(presenter));
    transport->commands = {{Action::Pause, 0}};
    transport->afterPause = {{Action::Stop, 0}};
    ASSERT_TRUE(renderer.poll_events());
    renderer.service_pause([] {});
    EXPECT_FALSE(renderer.is_open());
    EXPECT_EQ(transport->acknowledgements, std::vector<bool>{true});
}

TEST(HostPresenterTest, WindowDisconnectStopsTheIsolatedCore)
{
    auto presenter = std::make_unique<TestPresenter>();
    auto *transport = presenter.get();
    Renderer renderer(std::move(presenter));
    transport->open = false;
    EXPECT_FALSE(renderer.poll_events());
    EXPECT_FALSE(renderer.is_open());
}

TEST(HostPresenterTest, DisconnectWhilePresentingDoesNotTouchVulkanWindowResources)
{
    auto presenter = std::make_unique<TestPresenter>();
    auto *transport = presenter.get();
    Renderer renderer(std::move(presenter));
    transport->open = false;
    const std::array<std::uint8_t, 4> frame{};
    renderer.flip_tv(frame.data(), 1, 1);
    EXPECT_FALSE(renderer.is_open());
}
