/*
** EPITECH PROJECT, 2026
** core
** File description:
** PipelineCacheStore -- VkPipelineCache contents kept across sessions
*/

#include "gfx/PipelineCacheStore.hpp"

#ifdef __APPLE__
    #include <atomic>
    #include <cerrno>
    #include <cstring>
    #include <fcntl.h>
    #include <sys/stat.h>
    #include <unistd.h>
#endif

namespace Core::Gfx::PipelineCacheStore {
#ifdef __APPLE__
    namespace {
        std::string filename = "vk-pipeline.cache";
        bool reuseStored = true;
        constexpr std::uint64_t kMaxBytes = std::uint64_t{256} * 1024 * 1024;

        struct Descriptor {
                int fd{-1};
                ~Descriptor()
                {
                    if (fd >= 0)
                        ::close(fd);
                }
        };
        bool privateOwner(const struct stat &info) { return info.st_uid == ::geteuid() && !(info.st_mode & 0077); }

        // The directory is created and checked by SpirvCompiler; only an existing private one is used.
        int openDirectory(const std::string &directory)
        {
            if (directory.empty())
                return -1;
            Descriptor dir{::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
            struct stat info{};
            if (dir.fd < 0 || ::fstat(dir.fd, &info) || !S_ISDIR(info.st_mode) || !privateOwner(info))
                return -1;
            const int fd = dir.fd;
            dir.fd = -1;
            return fd;
        }

        // VkPipelineCacheHeaderVersionOne: length, version, vendor, device, UUID.
        bool matches(const std::vector<std::uint8_t> &data, const VkPhysicalDeviceProperties &device)
        {
            constexpr std::size_t kHeader = 16 + VK_UUID_SIZE;
            if (data.size() < kHeader)
                return false;
            std::uint32_t fields[4];
            std::memcpy(fields, data.data(), sizeof(fields));
            return fields[0] >= kHeader && fields[0] <= data.size() && fields[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
                   fields[2] == device.vendorID && fields[3] == device.deviceID &&
                   std::memcmp(data.data() + 16, device.pipelineCacheUUID, VK_UUID_SIZE) == 0;
        }
    } // namespace

    void selectExecutable(const std::string &path, bool reuse)
    {
        reuseStored = reuse;
        // MoltenVK compiles every library at cache load, even for unrelated games.
        // Keep SPIR-V shared but partition the driver cache by canonical RPX path.
        std::uint64_t hash = 14695981039346656037ull;
        for (unsigned char byte : path)
            hash = (hash ^ byte) * 1099511628211ull;
        filename = "vk-pipeline-" + std::to_string(hash) + ".cache";
    }

    std::vector<std::uint8_t> load(const std::string &directory, const VkPhysicalDeviceProperties &device)
    {
        Descriptor dir{reuseStored ? openDirectory(directory) : -1};
        if (dir.fd < 0)
            return {};
        Descriptor file{::openat(dir.fd, filename.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
        struct stat info{};
        if (file.fd < 0 || ::fstat(file.fd, &info) || !S_ISREG(info.st_mode) || !privateOwner(info) || info.st_nlink != 1 ||
            std::uint64_t(info.st_size) > kMaxBytes)
            return {};
        std::vector<std::uint8_t> data(std::size_t(info.st_size));
        for (std::size_t done = 0; done < data.size();) {
            const auto n = ::read(file.fd, data.data() + done, data.size() - done);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return {};
            done += std::size_t(n);
        }
        return matches(data, device) ? data : std::vector<std::uint8_t>{};
    }

    void store(const std::string &directory, const VkPhysicalDeviceProperties &device, const std::vector<std::uint8_t> &data)
    {
        if (!matches(data, device) || data.size() > kMaxBytes)
            return;
        Descriptor dir{openDirectory(directory)};
        if (dir.fd < 0)
            return;
        static std::atomic<std::uint64_t> sequence{};
        const auto temporary = ".tmp-pipeline-" + std::to_string(::getpid()) + "-" + std::to_string(sequence++);
        Descriptor file{::openat(dir.fd, temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)};
        if (file.fd < 0)
            return;
        bool written = true;
        for (std::size_t done = 0; written && done < data.size();) {
            const auto n = ::write(file.fd, data.data() + done, data.size() - done);
            if (n < 0 && errno == EINTR)
                continue;
            written = n > 0;
            if (written)
                done += std::size_t(n);
        }
        if (!written || ::renameat(dir.fd, temporary.c_str(), dir.fd, filename.c_str()))
            ::unlinkat(dir.fd, temporary.c_str(), 0);
    }
#else
    std::vector<std::uint8_t> load(const std::string &, const VkPhysicalDeviceProperties &) { return {}; }
    void store(const std::string &, const VkPhysicalDeviceProperties &, const std::vector<std::uint8_t> &) {}
#endif
} // namespace Core::Gfx::PipelineCacheStore
