#include "TestEnvironment.hpp"
#include <array>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "gfx/PipelineBlobStore.hpp"

namespace {
    // Test contexts must not fill the user's pipeline store: an explicit setting still wins.
    [[maybe_unused]] const bool privatePipelineStore = setenv("WEMU_PIPELINE_CACHE_DIR", "", 0) == 0;

    struct ScratchDirectory {
            std::filesystem::path path;
            ScratchDirectory()
            {
                auto pattern = (std::filesystem::temp_directory_path() / "wemu-pipelines-XXXXXX").string();
                EXPECT_NE(::mkdtemp(pattern.data()), nullptr);
                path = pattern;
            }
            ~ScratchDirectory()
            {
                std::error_code error;
                std::filesystem::remove_all(path, error);
            }
    };

    std::vector<std::byte> blob(std::size_t size, unsigned seed)
    {
        std::vector<std::byte> data(size);
        for (std::size_t i = 0; i < size; ++i)
            data[i] = std::byte((i * 31 + seed) & 255);
        return data;
    }
} // namespace

TEST(PipelineBlobStoreTest, StoresAndReplacesBlobsPerKey)
{
    ScratchDirectory scratch;
    const auto directory = (scratch.path / "nested" / "pipelines").string();
    Core::Gfx::PipelineBlobStore store(directory);
    ASSERT_TRUE(store.enabled());
#ifndef _WIN32
    struct stat info{};
    ASSERT_EQ(::stat(directory.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777, 0700u);
#endif
    EXPECT_TRUE(store.load(1).empty());
    store.store(1, blob(100, 1));
    store.store(2, blob(50, 2));
    EXPECT_EQ(store.load(1), blob(100, 1));
    EXPECT_EQ(store.load(2), blob(50, 2));
    store.store(1, blob(70, 3));
    EXPECT_EQ(store.load(1), blob(70, 3));
    // Another store on the same directory (a later run) reads the same blobs.
    Core::Gfx::PipelineBlobStore later(directory);
    EXPECT_EQ(later.load(2), blob(50, 2));
    EXPECT_EQ(later.storedBytes(), 70u + 50u + 2 * 24u);
    EXPECT_FALSE(Core::Gfx::PipelineBlobStore("").enabled());
}

TEST(PipelineBlobStoreTest, RejectsCorruptBlobsAndSharedDirectories)
{
    ScratchDirectory scratch;
    Core::Gfx::PipelineBlobStore store(scratch.path.string());
    store.store(7, blob(64, 7));
    const auto file = scratch.path / "7000000000000000.bin";
    ASSERT_TRUE(std::filesystem::exists(file));
    std::filesystem::resize_file(file, std::filesystem::file_size(file) - 1);
    EXPECT_TRUE(store.load(7).empty());
#ifndef _WIN32
    ASSERT_EQ(::chmod(scratch.path.c_str(), 0755), 0);
    EXPECT_FALSE(Core::Gfx::PipelineBlobStore(scratch.path.string()).enabled());
#endif
}

TEST(PipelineBlobStoreTest, EvictsTheLeastRecentlyUsedBlobsPastTheCapacity)
{
    ScratchDirectory scratch;
    // Four 1000-byte blobs (1024 with the header) fit; the fifth evicts down to three quarters.
    Core::Gfx::PipelineBlobStore store(scratch.path.string(), 4 * 1024);
    for (unsigned key = 1; key <= 4; ++key) {
        store.store(key, blob(1000, key));
        // Distinct modification times order the blobs by use.
        std::filesystem::last_write_time(scratch.path / (std::to_string(key) + "000000000000000.bin"),
                                         std::filesystem::file_time_type::clock::now() - std::chrono::seconds(10 - key));
    }
    EXPECT_EQ(store.load(1), blob(1000, 1)); // used again: now the most recent
    store.store(5, blob(1000, 5));
    EXPECT_EQ(store.storedBytes(), 3u * 1024u);
    EXPECT_FALSE(store.load(1).empty());
    EXPECT_TRUE(store.load(2).empty());
    EXPECT_TRUE(store.load(3).empty());
    EXPECT_FALSE(store.load(4).empty());
    EXPECT_FALSE(store.load(5).empty());
}

#ifdef __linux__
TEST(PipelineBlobStoreTest, DriverShaderCacheGoesBesideTheStoreUnlessConfigured)
{
    ScratchDirectory scratch;
    const std::array<const char *, 4> names{"WEMU_PIPELINE_CACHE_DIR", "WEMU_PIPELINE_CACHE_MB", "__GL_SHADER_DISK_CACHE_PATH",
                                            "__GL_SHADER_DISK_CACHE_SIZE"};
    std::array<std::optional<std::string>, 4> saved;
    for (std::size_t i = 0; i < names.size(); ++i)
        if (const char *value = std::getenv(names[i]))
            saved[i] = value;
    const auto pipelines = scratch.path / "cache" / "pipelines";
    ::setenv("WEMU_PIPELINE_CACHE_DIR", pipelines.c_str(), 1);
    ::setenv("WEMU_PIPELINE_CACHE_MB", "64", 1);
    ::unsetenv("__GL_SHADER_DISK_CACHE_PATH");
    ::unsetenv("__GL_SHADER_DISK_CACHE_SIZE");
    Core::Gfx::PipelineBlobStore::configureDriverCache();
    const auto driver = (scratch.path / "cache" / "driver").string();
    ASSERT_NE(std::getenv("__GL_SHADER_DISK_CACHE_PATH"), nullptr);
    EXPECT_EQ(std::getenv("__GL_SHADER_DISK_CACHE_PATH"), driver);
    ASSERT_NE(std::getenv("__GL_SHADER_DISK_CACHE_SIZE"), nullptr);
    EXPECT_EQ(std::getenv("__GL_SHADER_DISK_CACHE_SIZE"), std::to_string(std::uint64_t{64} << 20));
#ifndef _WIN32
    struct stat info{};
    ASSERT_EQ(::stat(driver.c_str(), &info), 0); // the driver does not create it
    EXPECT_TRUE(S_ISDIR(info.st_mode));
    EXPECT_EQ(info.st_mode & 0777, 0700u);
#endif
    // An explicit driver cache wins, and a disabled store leaves the driver's default alone.
    ::setenv("__GL_SHADER_DISK_CACHE_PATH", "/elsewhere", 1);
    Core::Gfx::PipelineBlobStore::configureDriverCache();
    EXPECT_STREQ(std::getenv("__GL_SHADER_DISK_CACHE_PATH"), "/elsewhere");
    ::unsetenv("__GL_SHADER_DISK_CACHE_PATH");
    ::setenv("WEMU_PIPELINE_CACHE_DIR", "", 1);
    Core::Gfx::PipelineBlobStore::configureDriverCache();
    EXPECT_EQ(std::getenv("__GL_SHADER_DISK_CACHE_PATH"), nullptr);
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (saved[i])
            ::setenv(names[i], saved[i]->c_str(), 1);
        else
            ::unsetenv(names[i]);
    }
}
#endif
