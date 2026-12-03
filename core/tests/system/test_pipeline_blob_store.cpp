#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <gtest/gtest.h>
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
    struct stat info{};
    ASSERT_EQ(::stat(directory.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777, 0700u);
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
    ASSERT_EQ(::chmod(scratch.path.c_str(), 0755), 0);
    EXPECT_FALSE(Core::Gfx::PipelineBlobStore(scratch.path.string()).enabled());
}

TEST(PipelineBlobStoreTest, EvictsTheLeastRecentlyUsedBlobsPastTheCapacity)
{
    ScratchDirectory scratch;
    // Four 1000-byte blobs (1024 with the header) fit; the fifth evicts down to three quarters.
    Core::Gfx::PipelineBlobStore store(scratch.path.string(), 4 * 1024);
    for (unsigned key = 1; key <= 4; ++key) {
        store.store(key, blob(1000, key));
        // Distinct modification times order the blobs by use.
        const timespec times[2]{{0, UTIME_OMIT}, {std::time_t(1000 + key), 0}};
        ASSERT_EQ(::utimensat(AT_FDCWD, (scratch.path / (std::to_string(key) + "000000000000000.bin")).c_str(), times, 0), 0);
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
