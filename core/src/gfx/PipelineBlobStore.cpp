#include "gfx/PipelineBlobStore.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#include "WindowsCache.hpp"
#else
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#endif
namespace Core::Gfx {
    namespace {
        constexpr char kMagic[8]{'W', 'E', 'M', 'U', 'P', 'P', 'L', '1'};
        // Larger than any single pipeline binary; guards against reading a corrupt size.
        constexpr std::uint64_t kMaxBlobBytes = std::uint64_t{64} * 1024 * 1024;
        constexpr std::uint64_t kHeaderBytes = sizeof(kMagic) + 2 * sizeof(std::uint64_t);
#ifdef _WIN32
        using namespace WindowsCache;
#else
        struct Descriptor {
                int fd;
                ~Descriptor()
                {
                    if (fd >= 0)
                        ::close(fd);
                }
        };
        bool privateOwner(const struct stat &info) { return info.st_uid == ::geteuid() && !(info.st_mode & 0077); }
#endif
        std::string filename(std::uint64_t key)
        {
            constexpr char hex[] = "0123456789abcdef";
            std::string name;
            for (unsigned i = 0; i < 16; ++i, key >>= 4)
                name += hex[key & 15];
            return name + ".bin";
        }
#ifndef _WIN32
        bool readAll(int fd, void *data, std::size_t bytes)
        {
            auto *out = static_cast<char *>(data);
            while (bytes) {
                const auto n = ::read(fd, out, bytes);
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0)
                    return false;
                out += n;
                bytes -= std::size_t(n);
            }
            return true;
        }
        bool writeAll(int fd, const void *data, std::size_t bytes)
        {
            const auto *in = static_cast<const char *>(data);
            while (bytes) {
                const auto n = ::write(fd, in, bytes);
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0)
                    return false;
                in += n;
                bytes -= std::size_t(n);
            }
            return true;
        }
#endif
    } // namespace

    std::uint64_t hashBytes(const void *data, std::size_t size, std::uint64_t seed) noexcept
    {
        const auto *bytes = static_cast<const unsigned char *>(data);
        for (std::size_t i = 0; i < size; ++i)
            seed = (seed ^ bytes[i]) * 0x100000001B3ull;
        return seed;
    }

    PipelineBlobStore::PipelineBlobStore(const std::string &directory, std::uint64_t capacityBytes) : m_capacity(capacityBytes)
    {
        if (directory.empty())
            return;
#ifdef _WIN32
        if (!WindowsCache::prepare(directory))
            return;
        m_cachePath = directory;
        m_directory = 0;
#else
        // Create missing parents (e.g. ~/.cache/wemu); only the leaf must be private.
        for (auto slash = directory.find('/', 1); slash != std::string::npos; slash = directory.find('/', slash + 1))
            ::mkdir(directory.substr(0, slash).c_str(), 0700);
        if (::mkdir(directory.c_str(), 0700) && errno != EEXIST)
            return;
        Descriptor dir{::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
        struct stat info{};
        if (dir.fd < 0 || ::fstat(dir.fd, &info) || !S_ISDIR(info.st_mode) || !privateOwner(info))
            return;
        m_directory = dir.fd;
        dir.fd = -1;
#endif
        m_bytes = ~std::uint64_t{}; // counted by the first eviction pass
        evict();
    }

    PipelineBlobStore::~PipelineBlobStore()
    {
#ifndef _WIN32
        if (m_directory >= 0)
            ::close(m_directory);
#endif
    }

    std::string PipelineBlobStore::defaultDirectory()
    {
        if (const char *configured = std::getenv("WEMU_PIPELINE_CACHE_DIR"))
            return configured;
#ifdef _WIN32
        if (const char *local = std::getenv("LOCALAPPDATA"); local && *local)
            return std::string(local) + "/WEMU/pipelines";
#endif
        if (const char *cache = std::getenv("XDG_CACHE_HOME"); cache && *cache == '/')
            return std::string(cache) + "/wemu/pipelines";
        if (const char *home = std::getenv("HOME"); home && *home == '/')
            return std::string(home) + "/.cache/wemu/pipelines";
        return {};
    }

    std::uint64_t PipelineBlobStore::defaultCapacity()
    {
        if (const char *configured = std::getenv("WEMU_PIPELINE_CACHE_MB")) {
            char *end{};
            const auto megabytes = std::strtoull(configured, &end, 10);
            if (end != configured && !*end)
                return megabytes * 1024 * 1024;
        }
        return std::uint64_t{4096} * 1024 * 1024;
    }

    void PipelineBlobStore::configureDriverCache()
    {
#ifdef __linux__
        // NVIDIA's driver keeps its own shader cache, shared by all of the user's programs. Once they
        // fill it, the driver writes every pipeline it creates again, about 3 ms even when the stored
        // binary is reused, so dozens of pipelines appearing together stalled a frame. A private
        // driver cache keeps its entries, which also let the driver reuse compiled shaders across
        // pipeline states. The driver reads these variables when the process creates its first
        // Vulkan instance and does not create the directory; explicit settings win.
        const auto directory = defaultDirectory();
        const auto parent = directory.rfind('/');
        if (directory.empty() || parent == 0 || parent == std::string::npos || std::getenv("__GL_SHADER_DISK_CACHE_PATH"))
            return;
        const auto driver = directory.substr(0, parent) + "/driver";
        for (auto slash = driver.find('/', 1); slash != std::string::npos; slash = driver.find('/', slash + 1))
            ::mkdir(driver.substr(0, slash).c_str(), 0700);
        if (::mkdir(driver.c_str(), 0700) && errno != EEXIST)
            return;
        struct stat info{};
        if (::lstat(driver.c_str(), &info) || !S_ISDIR(info.st_mode) || !privateOwner(info))
            return;
        ::setenv("__GL_SHADER_DISK_CACHE_PATH", driver.c_str(), 0);
        ::setenv("__GL_SHADER_DISK_CACHE_SIZE", std::to_string(defaultCapacity()).c_str(), 0);
#endif
    }

    std::uint64_t PipelineBlobStore::storedBytes() const
    {
        std::lock_guard lock(m_mutex);
        return m_bytes;
    }

    void PipelineBlobStore::evict() const
    {
        std::lock_guard lock(m_mutex);
        if (m_directory < 0 || m_bytes <= m_capacity)
            return;
#ifdef _WIN32
        m_bytes = WindowsCache::evict(m_cachePath, m_capacity);
#else
        // A private duplicate: closedir closes the descriptor it reads.
        const int listing = ::openat(m_directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        DIR *entries = listing >= 0 ? ::fdopendir(listing) : nullptr;
        if (!entries) {
            if (listing >= 0)
                ::close(listing);
            return;
        }
        struct Blob {
                timespec used;
                std::uint64_t bytes;
                std::string name;
        };
        std::vector<Blob> blobs;
        std::uint64_t total{};
        while (const auto *entry = ::readdir(entries)) {
            const std::string_view name(entry->d_name);
            struct stat info{};
            if (name.size() != 20 || !name.ends_with(".bin") || ::fstatat(m_directory, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) ||
                !S_ISREG(info.st_mode))
                continue;
#ifdef __APPLE__
            const auto used = info.st_mtimespec;
#else
            const auto used = info.st_mtim;
#endif
            blobs.push_back({used, std::uint64_t(info.st_size), entry->d_name});
            total += std::uint64_t(info.st_size);
        }
        ::closedir(entries);
        if (total > m_capacity) {
            std::ranges::sort(blobs, [](const Blob &a, const Blob &b) {
                return a.used.tv_sec != b.used.tv_sec ? a.used.tv_sec < b.used.tv_sec : a.used.tv_nsec < b.used.tv_nsec;
            });
            const auto target = m_capacity / 4 * 3;
            for (const auto &blob: blobs) {
                if (total <= target)
                    break;
                if (!::unlinkat(m_directory, blob.name.c_str(), 0))
                    total -= blob.bytes;
            }
        }
        m_bytes = total;
#endif
    }

    std::vector<std::byte> PipelineBlobStore::load(std::uint64_t key) const
    {
        if (m_directory < 0)
            return {};
#ifdef _WIN32
        Descriptor file(fs::path(m_cachePath) / filename(key), false);
        std::uint64_t fileBytes{};
        if (!file.size(fileBytes))
            return {};
#else
        Descriptor file{::openat(m_directory, filename(key).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
        struct stat info{};
        if (file.fd < 0 || ::fstat(file.fd, &info) || !S_ISREG(info.st_mode) || !privateOwner(info) || info.st_nlink != 1)
            return {};
        const auto fileBytes = std::uint64_t(info.st_size);
#endif
        char magic[sizeof(kMagic)]{};
        std::uint64_t storedKey{}, size{};
        if (!readAll(file.fd, magic, sizeof(magic)) || std::memcmp(magic, kMagic, sizeof(magic)) != 0 ||
            !readAll(file.fd, &storedKey, sizeof(storedKey)) || storedKey != key || !readAll(file.fd, &size, sizeof(size)) || size == 0 ||
            size > kMaxBlobBytes || fileBytes != kHeaderBytes + size)
            return {};
        std::vector<std::byte> data(size);
        if (!readAll(file.fd, data.data(), data.size()))
            return {};
#ifdef _WIN32
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        SetFileTime(file.fd, nullptr, nullptr, &now);
#else
        ::futimens(file.fd, nullptr); // recently used: evicted last
#endif
        return data;
    }

    void PipelineBlobStore::store(std::uint64_t key, std::span<const std::byte> data) const
    {
        if (m_directory < 0 || data.empty() || data.size() > kMaxBlobBytes)
            return;
        static std::atomic<std::uint64_t> sequence{};
#ifdef _WIN32
        const auto temporary = fs::path(m_cachePath) / (".tmp-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(sequence++));
        Descriptor file(temporary, true);
        if (file.fd == INVALID_HANDLE_VALUE)
            return;
#else
        const auto temporary = ".tmp-" + std::to_string(::getpid()) + "-" + std::to_string(sequence++);
        Descriptor file{::openat(m_directory, temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)};
        if (file.fd < 0)
            return;
#endif
        const std::uint64_t size = data.size();
        const bool written = writeAll(file.fd, kMagic, sizeof(kMagic)) && writeAll(file.fd, &key, sizeof(key)) &&
                             writeAll(file.fd, &size, sizeof(size)) && writeAll(file.fd, data.data(), data.size());
#ifdef _WIN32
        if (!file.publish(written, temporary, fs::path(m_cachePath) / filename(key)))
            return;
#else
        if (!written || ::renameat(m_directory, temporary.c_str(), m_directory, filename(key).c_str())) {
            ::unlinkat(m_directory, temporary.c_str(), 0);
            return;
        }
#endif
        {
            std::lock_guard lock(m_mutex);
            m_bytes += kHeaderBytes + size; // a replaced blob is counted twice until the next count
        }
        evict();
    }
} // namespace Core::Gfx
