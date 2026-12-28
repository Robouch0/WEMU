/*
** EPITECH PROJECT, 2026
** core
** File description:
** Test the log of late pictures
*/

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

#include "utils/LagLog.hpp"

using namespace Core;
using namespace std::chrono_literals;

namespace {
    class LagLogTest : public ::testing::Test {
        protected:
            void SetUp() override
            {
                path = std::filesystem::temp_directory_path() / ("wemu-lags-" + std::to_string(::getpid()) + ".txt");
                std::filesystem::remove(path);
            }
            void TearDown() override
            {
                LagLog::start("/nonexistent/lags.txt", ""); // stops the log
                std::filesystem::remove(path);
                std::filesystem::remove(path.string() + ".old");
            }
            [[nodiscard]] std::string text() const
            {
                std::stringstream content;
                content << std::ifstream(path).rdbuf();
                return content.str();
            }
            void show(int pictures, std::chrono::milliseconds each)
            {
                for (int i = 0; i < pictures; ++i)
                    LagLog::picture(now += each);
            }
            std::filesystem::path path;
            LagLog::Clock::time_point now = LagLog::Clock::now();
    };
} // namespace

TEST_F(LagLogTest, WritesOnlyLatePicturesWithTheirCause)
{
    LagLog::start(path, "Some game");
    ASSERT_TRUE(LagLog::active());
    show(100, 16ms);
    LagLog::add(LagLog::Work::Pipeline, now, now + 5ms, "an earlier picture");
    show(1, 20ms); // not late enough
    const auto quiet = text();
    EXPECT_NE(quiet.find("Some game"), std::string::npos);
    EXPECT_EQ(quiet.find("instead of"), std::string::npos);

    // Two threads compile at once: the time counted is the one that passed.
    LagLog::add(LagLog::Work::Pipeline, now + 10ms, now + 60ms, "first pipeline");
    LagLog::add(LagLog::Work::Pipeline, now + 20ms, now + 90ms, "second pipeline");
    LagLog::add(LagLog::Work::PipelineWait, now + 10ms, now + 90ms);
    LagLog::add(LagLog::Work::Gpu, now, now + 100us); // too short to matter
    show(1, 100ms);
    const auto late = text();
    EXPECT_NE(late.find("100 ms instead of 16 | pipelines 80 ms (2), waiting for a pipeline 80 ms | 1 late so far, 0.1 s lost\n"), std::string::npos)
            << late;
    EXPECT_LT(late.find("70 ms  second pipeline"), late.find("50 ms  first pipeline"));
    EXPECT_EQ(late.find("an earlier picture"), std::string::npos);
    EXPECT_EQ(late.find("GPU"), std::string::npos);

    show(10, 16ms);
    EXPECT_EQ(text(), late);
}

TEST_F(LagLogTest, APauseIsNotALateness)
{
    LagLog::start(path, "Some game");
    show(100, 16ms);
    now += 5s;
    LagLog::restart();
    show(100, 16ms);
    EXPECT_EQ(text().find("instead of"), std::string::npos);
}

TEST_F(LagLogTest, KeepsThePreviousSessionsAndBoundsTheFile)
{
    LagLog::start(path, "First session");
    LagLog::start(path, "Second session");
    EXPECT_LT(text().find("First session"), text().find("Second session"));
    struct stat info{};
    ASSERT_EQ(::stat(path.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777, 0600u);

    std::ofstream(path, std::ios::app) << std::string(2 << 20, '.');
    LagLog::start(path, "Third session");
    EXPECT_EQ(text().find("First session"), std::string::npos);
    EXPECT_NE(text().find("Third session"), std::string::npos);
    EXPECT_TRUE(std::filesystem::exists(path.string() + ".old"));
}
