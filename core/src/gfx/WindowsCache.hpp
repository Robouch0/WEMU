#pragma once

#include <windows.h>
#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace Core::Gfx::WindowsCache {
    namespace fs = std::filesystem;

    inline bool prepare(const fs::path &path)
    {
        std::error_code ec;
        fs::create_directories(path, ec);
        const auto attributes = GetFileAttributesW(path.c_str());
        return !ec && attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
               !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
    }

    struct Descriptor {
        HANDLE fd;
        Descriptor(const fs::path &path, bool writing)
            : fd(CreateFileW(path.c_str(), writing ? GENERIC_WRITE : GENERIC_READ | FILE_WRITE_ATTRIBUTES,
                             writing ? 0 : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, writing ? CREATE_NEW : OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)) {}
        Descriptor(const Descriptor &) = delete;
        Descriptor &operator=(const Descriptor &) = delete;
        ~Descriptor() { close(); }
        void close()
        {
            if (fd != INVALID_HANDLE_VALUE)
                CloseHandle(fd);
            fd = INVALID_HANDLE_VALUE;
        }
        bool size(std::uint64_t &bytes) const
        {
            BY_HANDLE_FILE_INFORMATION info{};
            if (!GetFileInformationByHandle(fd, &info) || info.nNumberOfLinks != 1 ||
                (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
                return false;
            bytes = (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
            return true;
        }
        bool publish(bool written, const fs::path &temporary, const fs::path &destination)
        {
            close();
            if (written && MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING))
                return true;
            DeleteFileW(temporary.c_str());
            return false;
        }
    };

    inline bool readAll(HANDLE file, void *data, std::size_t bytes)
    {
        DWORD count{};
        return bytes <= MAXDWORD && ReadFile(file, data, DWORD(bytes), &count, nullptr) && count == bytes;
    }

    inline bool writeAll(HANDLE file, const void *data, std::size_t bytes)
    {
        DWORD count{};
        return bytes <= MAXDWORD && WriteFile(file, data, DWORD(bytes), &count, nullptr) && count == bytes;
    }

    inline std::uint64_t evict(const fs::path &directory, std::uint64_t capacity)
    {
        struct Blob {
            fs::file_time_type used;
            std::uint64_t bytes;
            fs::path path;
        };
        std::vector<Blob> blobs;
        std::uint64_t total{};
        std::error_code ec;
        for (fs::directory_iterator it(directory, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            const auto name = it->path().filename().wstring();
            if (name.size() != 20 || !name.ends_with(L".bin") || name.find_first_not_of(L"0123456789abcdef") != 16)
                continue;
            Descriptor file(it->path(), false);
            std::uint64_t size{};
            if (!file.size(size))
                continue;
            const auto used = it->last_write_time(ec);
            if (ec)
                break;
            blobs.push_back({used, size, it->path()});
            total += size;
        }
        if (total > capacity) {
            std::ranges::sort(blobs, {}, &Blob::used);
            for (const auto &blob : blobs) {
                if (total <= capacity / 4 * 3)
                    break;
                if (DeleteFileW(blob.path.c_str()))
                    total -= blob.bytes;
            }
        }
        return total;
    }
}
