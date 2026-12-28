/*
** EPITECH PROJECT, 2026
** core
** File description:
** ShaderPreparation -- compiles a game's known shaders without running it
*/

#include "gfx/ShaderPreparation.hpp"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <sstream>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef __APPLE__
    #include <sys/sysctl.h>
#endif

#include "gfx/PipelineBlobStore.hpp"
#include "gfx/ShaderRecipes.hpp"
#include "gfx/VulkanPortability.hpp"
#include "gfx/VulkanRasterBackend.hpp"

#ifndef WEMU_SHADER_FINGERPRINT
    #define WEMU_SHADER_FINGERPRINT "unknown"
#endif

namespace Core::Gfx::ShaderPreparation {
    namespace {
        volatile std::sig_atomic_t g_stop = 0;

        // Version of the system, whose own shader cache an update empties.
        std::string systemVersion()
        {
#ifdef __APPLE__
            char build[64]{};
            std::size_t size = sizeof(build) - 1;
            if (!::sysctlbyname("kern.osversion", build, &size, nullptr, 0))
                return build;
#endif
            utsname names{};
            return ::uname(&names) ? std::string{} : names.release;
        }

        // Every device and driver build of this machine. The backend picks one of them.
        std::string drivers()
        {
            VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
            std::vector<const char *> extensions;
            Portability::enableEnumeration(info, extensions);
            VkInstance instance{};
            if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS)
                return "none";
            std::uint32_t count = 0;
            vkEnumeratePhysicalDevices(instance, &count, nullptr);
            std::vector<VkPhysicalDevice> devices(count);
            vkEnumeratePhysicalDevices(instance, &count, devices.data());
            devices.resize(count);
            std::string text;
            for (const auto device: devices) {
                VkPhysicalDeviceProperties properties{};
                vkGetPhysicalDeviceProperties(device, &properties);
                text += std::format("{:x}:{:x}:{:x}:{:016x};", properties.vendorID, properties.deviceID, properties.driverVersion,
                                    hashBytes(properties.pipelineCacheUUID, sizeof(properties.pipelineCacheUUID)));
            }
            vkDestroyInstance(instance, nullptr);
            return text;
        }

        // What compiled shaders depend on, besides the recipes.
        const std::string &environment()
        {
            static const std::string text = [] {
                const auto identity = std::string(WEMU_SHADER_FINGERPRINT) + '/' + systemVersion() + '/' + drivers();
                return std::format("{:016x}", hashBytes(identity.data(), identity.size()));
            }();
            return text;
        }

        std::string stateFile(const std::string &executable)
        {
            const auto directory = SpirvCompiler::defaultCacheDirectory();
            return directory.empty() ? std::string{} : directory + "/prepared-" + ShaderRecipes::filename(executable) + ".txt";
        }

        std::string readState(const std::string &path)
        {
            const int file = path.empty() ? -1 : ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (file < 0)
                return {};
            char text[256]{};
            const auto size = ::read(file, text, sizeof(text) - 1);
            ::close(file);
            return size > 0 ? std::string(text, std::size_t(size)) : std::string{};
        }

        void writeState(const std::string &path, const std::string &text)
        {
            if (path.empty())
                return;
            const auto temporary = std::format("{}.tmp-{}", path, ::getpid());
            const int file = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (file < 0)
                return;
            const bool written = ::write(file, text.data(), text.size()) == ssize_t(text.size());
            if (::close(file) || !written || ::rename(temporary.c_str(), path.c_str()))
                ::unlink(temporary.c_str());
        }

        State stateFrom(const ShaderRecipes &recipes, const std::string &executable)
        {
            State state;
            state.known = recipes.pipelines().size();
            state.recipeBytes = recipes.bytes();
            std::istringstream text(readState(stateFile(executable)));
            std::string stamp;
            std::size_t prepared{}, failed{}, total{};
            if (!(text >> stamp >> prepared >> failed >> total) || !state.known)
                return state;
            state.prepared = prepared;
            state.failed = failed;
            // Pipelines noted since then were compiled by the session that met them.
            state.kind = stamp != environment()          ? State::Kind::Outdated
                         : prepared + failed < total ? State::Kind::Partial
                                                     : State::Kind::Ready;
            return state;
        }
    } // namespace

    const char *name(State::Kind kind)
    {
        switch (kind) {
            case State::Kind::Never:
                return "never";
            case State::Kind::Partial:
                return "partial";
            case State::Kind::Ready:
                return "ready";
            case State::Kind::Outdated:
                return "outdated";
        }
        return "never";
    }

    State stateOf(const std::string &executable)
    {
        const ShaderRecipes recipes(SpirvCompiler::defaultCacheDirectory(), executable, false);
        return stateFrom(recipes, executable);
    }

    int prepare(const std::string &executable)
    {
        struct sigaction action{};
        action.sa_handler = [](int) { g_stop = 1; };
        ::sigaction(SIGTERM, &action, nullptr);
        ::sigaction(SIGINT, &action, nullptr);
        const auto parent = ::getppid();
        const auto start = std::chrono::steady_clock::now();
        const ShaderRecipes recipes(SpirvCompiler::defaultCacheDirectory(), executable, false);
        VulkanRasterBackend::Prepared result;
        if (!recipes.pipelines().empty()) {
            // The system's compiler works in other processes: leave it, and the desktop, some cores.
            auto threads = std::max(2u, std::thread::hardware_concurrency() * 3 / 4);
            if (const char *configured = std::getenv("WEMU_PREPARE_THREADS"))
                threads = unsigned(std::strtoul(configured, nullptr, 10));
            VulkanRasterBackend backend;
            std::size_t shown = ~std::size_t{};
            result = backend.prepare(recipes, threads, [&](std::size_t done, std::size_t total) {
                if (done != shown) {
                    std::printf("progress %zu %zu\n", done, total);
                    std::fflush(stdout);
                    shown = done;
                }
                return !g_stop && ::getppid() == parent; // nobody left to show it to
            });
        } // the backend stores its caches here
        const auto prepared = result.done - result.failed;
        if (result.total)
            writeState(stateFile(executable), std::format("{} {} {} {}\n", environment(), prepared, result.failed, result.total));
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        std::printf("result %zu %zu %zu %.1f stored=%zu modules=%zu damaged=%u\n", prepared, result.failed, result.total, elapsed.count(),
                    result.stored, recipes.modules().size(), recipes.damagedRecords());
        std::fflush(stdout);
        return 0;
    }

    int printStates(int count, const char *const *executables)
    {
        for (int i = 0; i < count; ++i) {
            std::error_code error;
            const auto path = std::filesystem::weakly_canonical(executables[i], error);
            const auto state = error ? State{} : stateOf(path.string());
            std::printf("%s %zu %zu %zu %llu\n", name(state.kind), state.known, state.prepared, state.failed,
                        static_cast<unsigned long long>(state.recipeBytes));
        }
        std::fflush(stdout);
        return 0;
    }
} // namespace Core::Gfx::ShaderPreparation
