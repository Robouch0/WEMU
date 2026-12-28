/*
** EPITECH PROJECT, 2026
** core
** File description:
** MetalShaderCache -- gives each game its own store of the shaders macOS compiled
*/

#include "gfx/MetalShaderCache.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <cstdlib>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "gfx/PipelineBlobStore.hpp"
#include "gfx/SpirvCompiler.hpp"

namespace Core::Gfx::MetalShaderCache {
    namespace {
        bool privateDirectory(const std::string &path)
        {
            struct stat info{};
            return !::lstat(path.c_str(), &info) && S_ISDIR(info.st_mode) && info.st_uid == ::geteuid() && !(info.st_mode & 0077);
        }

        std::string systemBuild()
        {
            char build[64]{};
            std::size_t size = sizeof(build) - 1;
            return ::sysctlbyname("kern.osversion", build, &size, nullptr, 0) ? std::string{} : build;
        }

        std::string g_directory;
    } // namespace

    bool select(const std::string &executable)
    {
        if (const char *setting = std::getenv("WEMU_METAL_CACHE"); setting && *setting == '0')
            return true;
        // Creates the directory when it is missing, and leaves one that is not private alone.
        const auto directory = SpirvCompiler::defaultCacheDirectory();
        const SpirvCompiler creator(directory);
        if (directory.empty() || !privateDirectory(directory))
            return true;
        // Not in the public headers, but exported by every macOS that MoltenVK runs on. Without it,
        // the shared files are used as before.
        void *metal = ::dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);
        const auto setPath = metal ? reinterpret_cast<void (*)(CFStringRef)>(::dlsym(metal, "MTLSetShaderCachePath")) : nullptr;
        if (!setPath)
            return true;
        const auto folder = directory + "/metal-" + std::to_string(hashBytes(executable.data(), executable.size()));
        const auto marker = folder + "/system";
        std::string build;
        if (privateDirectory(folder))
            std::getline(std::ifstream(marker), build);
        const bool kept = !build.empty() && build == systemBuild();
        if (!kept) {
            std::error_code error;
            std::filesystem::remove_all(folder, error);
            if (::mkdir(folder.c_str(), 0700))
                return true;
            std::ofstream(marker) << systemBuild() << '\n';
        }
        // The size of each of its two files, in bytes. macOS 27 stops at 1.05 GiB whatever is asked, and
        // keeps nothing more once there.
        ::setenv("MTL_SHADER_CACHE_SIZE", "1610612736", 0);
        if (const auto path = ::CFStringCreateWithCString(nullptr, folder.c_str(), kCFStringEncodingUTF8)) {
            setPath(path);
            ::CFRelease(path);
            g_directory = folder;
        }
        return kept;
    }

    const std::string &directory() { return g_directory; }
} // namespace Core::Gfx::MetalShaderCache
