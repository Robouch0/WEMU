/*
** EPITECH PROJECT, 2026
** core
** File description:
** ShaderPreparation -- compiles a game's shaders without running it
*/

#include "gfx/ShaderPreparation.hpp"

#include <algorithm>
#include <atomic>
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

#include "gfx/GameShaders.hpp"
#include "gfx/MetalPipelines.hpp"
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
                const auto identity =
                        std::string(WEMU_SHADER_FINGERPRINT) + '/' + systemVersion() + '/' + drivers() + (MetalPipelines::requested() ? "/pairs" : "");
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
            if (!(text >> stamp >> prepared >> failed >> total))
                return state;
            state.known = std::max(state.known, total); // with those of the game's files
            state.prepared = prepared;
            state.failed = failed;
            // Pipelines noted since then were compiled by the session that met them.
            state.kind = stamp != environment()          ? State::Kind::Outdated
                         : prepared + failed < total ? State::Kind::Partial
                                                     : State::Kind::Ready;
            return state;
        }

        // The pipelines sessions noted: their number, and that of damaged records.
        std::pair<std::size_t, unsigned> addPlayed(ShaderRecipes &recipes, const std::string &executable)
        {
            const ShaderRecipes noted(SpirvCompiler::defaultCacheDirectory(), executable, false);
            for (const auto &[name, module]: noted.modules())
                recipes.addModule(module);
            for (const auto &pipeline: noted.pipelines())
                recipes.addPipeline(pipeline);
            return {recipes.pipelines().size(), noted.damagedRecords()};
        }

        // Folders the game reads: its content, over that of the title it updates.
        std::vector<std::filesystem::path> contentFolders(const std::string &executable)
        {
            std::vector<std::filesystem::path> folders{std::filesystem::path(executable).parent_path().parent_path() / "content"};
            const char *layers = std::getenv("WEMU_CONTENT_LAYER");
            std::istringstream list(layers ? layers : "");
            for (std::string folder; std::getline(list, folder, ':');)
                if (std::error_code error; !folder.empty() && !std::filesystem::equivalent(folder, folders.front(), error))
                    folders.emplace_back(folder);
            return folders;
        }

        // Pipelines covering every program of the game's files that no session has met yet, each
        // shader compiled once: with the program the files pair it with when that one is still
        // missing too, else with any. The likeliest shaders of all programs come first. When a pair of
        // shaders can be prepared for every state, all the pairs of the files are.
        void addExpected(ShaderRecipes &recipes, const std::string &executable, unsigned threads)
        {
            const auto shaders = findGameShaders(contentFolders(executable), threads, [](auto, auto) { return !g_stop; });
            std::vector<std::vector<ModuleRecipe>> vertex(shaders.vertex.size()), pixel(shaders.pixel.size());
            std::atomic<std::size_t> next{};
            std::vector<std::thread> workers;
            for (unsigned i = 0; i < std::max(threads, 1u); ++i)
                workers.emplace_back([&] {
                    for (std::size_t index; !g_stop && (index = next.fetch_add(1)) < vertex.size() + pixel.size();)
                        if (index < vertex.size())
                            vertex[index] = expectedVertexShaders(shaders.vertex[index]);
                        else
                            pixel[index - vertex.size()] = expectedPixelShaders(shaders.pixel[index - vertex.size()]);
                });
            for (auto &worker: workers)
                worker.join();
            if (g_stop)
                return;
            // The other stage of a pipeline that is only there for one of its shaders.
            struct Stage {
                    std::uint64_t name{};
                    unsigned attributes{}, targets{};
            };
            const auto name = [&](const ModuleRecipe &recipe) {
                const auto known = recipes.modules().size();
                const auto added = recipes.addModule(recipe);
                return std::pair(added, recipes.modules().size() > known);
            };
            const auto attributes = [&](std::size_t index, const ModuleRecipe &recipe) {
                return shaders.vertex[index].inputs + (recipe.lowering->vertexIndexSlot ? 1 : 0);
            };
            const auto targets = [](const ModuleRecipe &recipe) { return std::max<unsigned>(1, unsigned(recipe.lowering->slots.size())); };
            Stage anyVertex, anyPixel;
            for (std::size_t i = 0; !anyVertex.name && i < vertex.size(); ++i)
                if (!vertex[i].empty())
                    anyVertex = {recipes.addModule(vertex[i].front()), attributes(i, vertex[i].front()), 0};
            for (std::size_t i = 0; !anyPixel.name && i < pixel.size(); ++i)
                if (!pixel[i].empty())
                    anyPixel = {recipes.addModule(pixel[i].front()), 0, targets(pixel[i].front())};
            if (!anyVertex.name || !anyPixel.name)
                return;
            const auto add = [&](const Stage &first, const Stage &second) {
                recipes.addPipeline({first.name, second.name, VulkanRasterBackend::plainState(first.attributes, second.targets)});
            };
            add(anyVertex, anyPixel);
            std::vector<std::vector<std::uint32_t>> partners(pixel.size());
            for (const auto &[first, second]: shaders.pairs)
                partners[second].push_back(first);
            for (std::size_t rank = 0, left = MetalPipelines::enabled(); left; ++rank) {
                left = 0;
                for (const auto &[first, second]: shaders.pairs)
                    if (!vertex[first].empty() && pixel[second].size() > rank) {
                        ++left;
                        const auto &recipe = vertex[first].front();
                        add({name(recipe).first, attributes(first, recipe), 0}, {name(pixel[second][rank]).first, 0, targets(pixel[second][rank])});
                    }
            }
            for (std::size_t rank = 0, left = 1; left; ++rank) {
                left = 0;
                for (std::size_t i = 0; i < pixel.size(); ++i) {
                    if (pixel[i].size() <= rank)
                        continue;
                    ++left;
                    const auto [second, added] = name(pixel[i][rank]);
                    if (!added)
                        continue;
                    Stage partner = anyVertex;
                    for (const auto candidate: partners[i])
                        if (vertex[candidate].size() > rank)
                            if (const auto [first, missing] = name(vertex[candidate][rank]); missing) {
                                partner = {first, attributes(candidate, vertex[candidate][rank]), 0};
                                break;
                            }
                    add(partner, {second, 0, targets(pixel[i][rank])});
                }
                for (std::size_t i = 0; i < vertex.size(); ++i) {
                    if (vertex[i].size() <= rank)
                        continue;
                    ++left;
                    if (const auto [first, added] = name(vertex[i][rank]); added)
                        add({first, attributes(i, vertex[i][rank]), 0}, anyPixel);
                }
            }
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
        // The system's compiler works in other processes: leave it, and the desktop, some cores.
        auto threads = std::max(2u, std::thread::hardware_concurrency() * 3 / 4);
        if (const char *configured = std::getenv("WEMU_PREPARE_THREADS"))
            threads = unsigned(std::strtoul(configured, nullptr, 10));
        ShaderRecipes recipes({}, executable, false);
        const auto [played, damaged] = addPlayed(recipes, executable);
        addExpected(recipes, executable, threads);
        VulkanRasterBackend::Prepared result;
        if (!recipes.pipelines().empty()) {
            VulkanRasterBackend backend;
            std::size_t shown = ~std::size_t{};
            result = backend.prepare(recipes, played, threads, [&](std::size_t done, std::size_t total) {
                if (done != shown) {
                    std::printf("progress %zu %zu\n", done, total);
                    std::fflush(stdout);
                    shown = done;
                }
                return !g_stop && ::getppid() == parent; // nobody left to show it to
            });
        } // the backend stores its caches here
        const auto prepared = result.done - result.failed;
        // Room for a dozen games, and for one earlier build of a few.
        if (result.total && !g_stop)
            SpirvCompiler(SpirvCompiler::defaultCacheDirectory()).trim(std::uint64_t{2} << 30);
        if (result.total)
            writeState(stateFile(executable), std::format("{} {} {} {}\n", environment(), prepared, result.failed, result.total));
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - start;
        std::printf("result %zu %zu %zu %.1f stored=%zu modules=%zu damaged=%u played=%zu\n", prepared, result.failed, result.total,
                    elapsed.count(), result.stored, recipes.modules().size(), damaged, played);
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
