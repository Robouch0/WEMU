/*
** EPITECH PROJECT, 2026
** core
** File description:
** MetalPipelines -- compiles a pair of shaders once for every state it is drawn with
*/

#include "gfx/MetalPipelines.hpp"

#import <Metal/Metal.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>
#include <memory>
#include <mutex>
#import <objc/runtime.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "gfx/PipelineBlobStore.hpp"
#include "utils/Logger.hpp"

namespace Core::Gfx::MetalPipelines {
    namespace {
        bool g_enabled{};
    }
    bool enabled() { return g_enabled; }
} // namespace Core::Gfx::MetalPipelines

#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000

namespace Core::Gfx::MetalPipelines {
    namespace {
        using LibraryHandler = void (^)(id<MTLLibrary>, NSError *);
        using PipelineHandler = void (^)(id<MTLRenderPipelineState>, NSError *);
        typedef void (*NewLibrary)(id, SEL, NSString *, MTLCompileOptions *, LibraryHandler);
        typedef id (*NewFunction)(id, SEL, NSString *) NS_RETURNS_RETAINED;
        typedef void (*NewPipeline)(id, SEL, MTLRenderPipelineDescriptor *, PipelineHandler);

        NewLibrary g_newLibrary{};
        NewFunction g_newFunction{};
        NewPipeline g_newPipeline{};
        std::once_flag g_functionHook;
        // Keys of what is tied to a library (the hash of its source) and to a function (its library).
        char g_sourceKey, g_libraryKey;

        // Two shaders compiled without the state of their color targets.
        struct Pair {
                std::once_flag once;
                id<MTLRenderPipelineState> state;
        };

        // A pair of the list, and the archive that holds it.
        struct Noted {
                std::uint64_t name{}, archive{};
        };
        struct Archive {
                NSURL *place;
                std::once_flag once;
                id archive; // MTL4Archive
        };
        // Pairs compiled by a preparation, to be written together: an archive is written once.
        // Threads take turns to add to one, so several are filled at once.
        constexpr std::size_t kArchivePairs = 1024, kBatches = 8;
        struct Batch {
                id serializer, compiler; // MTL4PipelineDataSetSerializer, MTL4Compiler
                std::size_t started{};
                std::vector<std::uint64_t> names; // compiled
                std::size_t ended{};
                std::unordered_set<std::uint64_t> busy, known; // shaders being compiled, and compiled

                bool free(std::uint64_t vertex, std::uint64_t pixel) const { return !busy.contains(vertex) && !busy.contains(pixel); }
        };

        bool g_preparing{};
        int g_file{-1};
        std::string g_directory;
        id<MTLDevice> g_device;
        id g_compiler; // an MTL4Compiler: it works on several pairs at once
        std::unordered_map<std::uint64_t, std::uint64_t> g_noted; // archives of the pairs prepared before
        std::unordered_map<std::uint64_t, std::shared_ptr<Archive>> g_archives; // and those files
        std::mutex g_mutex; // of what follows
        std::unordered_map<std::uint64_t, std::shared_ptr<Pair>> g_pairs;
        std::uint64_t g_nextArchive{};
        std::array<std::shared_ptr<Batch>, kBatches> g_batches;
        NSArray *g_opened = @[]; // archives that can be read: see build()
        std::condition_variable g_shaderDone;
        id<MTLRenderPipelineState> g_anyPair; // stands for those prepared before

        id newFunction(id self, SEL command, NSString *name) NS_RETURNS_RETAINED;
        id newFunction(id self, SEL command, NSString *name)
        {
            const id created = g_newFunction(self, command, name);
            if (created && objc_getAssociatedObject(self, &g_sourceKey))
                objc_setAssociatedObject(created, &g_libraryKey, self, OBJC_ASSOCIATION_RETAIN);
            return created;
        }

        void newLibrary(id self, SEL command, NSString *source, MTLCompileOptions *options, LibraryHandler handler)
        {
            const std::uint64_t settings[]{std::uint64_t(options.languageVersion), std::uint64_t(options.mathMode),
                                           std::uint64_t(options.mathFloatingPointFunctions), std::uint64_t(options.preserveInvariance),
                                           std::uint64_t(options.optimizationLevel)};
            const char *text = source.UTF8String;
            const auto name = hashBytes(text, std::strlen(text), hashBytes(settings, sizeof(settings)));
            g_newLibrary(self, command, source, options, ^(id<MTLLibrary> library, NSError *error) {
              if (library) {
                  objc_setAssociatedObject(library, &g_sourceKey, @(name), OBJC_ASSOCIATION_RETAIN);
                  std::call_once(g_functionHook, [&] {
                      const auto method = class_getInstanceMethod(object_getClass(library), @selector(newFunctionWithName:));
                      g_newFunction = reinterpret_cast<NewFunction>(method_getImplementation(method));
                      method_setImplementation(method, reinterpret_cast<IMP>(newFunction));
                  });
              }
              handler(library, error);
            });
        }

        const char *reason(NSError *error)
        {
            const char *text = error.localizedDescription.UTF8String;
            return text ? text : "no reason given";
        }

        // The hash of a function's source. Zero when this file did not see it.
        std::uint64_t shaderName(id<MTLFunction> function)
        {
            const id library = function ? objc_getAssociatedObject(function, &g_libraryKey) : nil;
            NSNumber *source = library ? objc_getAssociatedObject(library, &g_sourceKey) : nil;
            return source.unsignedLongLongValue;
        }

        // What the compiled pair depends on. Zero when this file cannot compile it.
        std::uint64_t pairName(MTLRenderPipelineDescriptor *asked)
        {
            std::vector<std::uint64_t> words{shaderName(asked.vertexFunction), shaderName(asked.fragmentFunction)};
            if (!words[0] || !words[1])
                return 0;
            words.insert(words.end(), {asked.rasterSampleCount, asked.alphaToCoverageEnabled, asked.alphaToOneEnabled, asked.rasterizationEnabled,
                                       asked.inputPrimitiveTopology, asked.maxVertexAmplificationCount, asked.supportIndirectCommandBuffers});
            for (unsigned i = 0; i < 31; ++i) {
                MTLVertexAttributeDescriptor *attribute = asked.vertexDescriptor.attributes[i];
                if (attribute.format != MTLVertexFormatInvalid)
                    words.insert(words.end(), {i, attribute.format, attribute.offset, attribute.bufferIndex});
                MTLVertexBufferLayoutDescriptor *layout = asked.vertexDescriptor.layouts[i];
                if (layout.stride)
                    words.insert(words.end(), {100 + i, layout.stride, layout.stepFunction, layout.stepRate});
            }
            return hashBytes(words.data(), words.size() * sizeof(words[0]));
        }

        std::string archiveFile(std::uint64_t number) { return g_directory + "/pairs-" + std::to_string(number) + ".archive"; }
        NSURL *address(const std::string &path) { return [NSURL fileURLWithPath:@(path.c_str())]; }

        // Metal writes a universal file: the code of this GPU, and the one it was made from, a quarter of
        // the file, which only another GPU would need. Leaves the first in `path`, or the whole file when
        // it is not made as expected.
        void keepGpuCode(const std::string &path)
        {
            constexpr std::uint32_t kGpu = 0x01000013; // CPU_TYPE of Apple GPUs
            const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            std::uint32_t words[2 + 5 * 8]{};
            struct stat info{};
            const bool read = file >= 0 && !::fstat(file, &info) && ::pread(file, words, sizeof(words), 0) == sizeof(words);
            const auto word = [&](std::size_t index) { return std::uint64_t(OSSwapBigToHostInt32(words[index])); };
            std::uint64_t offset{}, size{};
            unsigned found{};
            if (read && word(0) == FAT_MAGIC && word(1) <= 8)
                for (std::uint64_t i = 0; i < word(1); ++i)
                    if (word(2 + i * 5) == kGpu) {
                        ++found;
                        offset = word(4 + i * 5);
                        size = word(5 + i * 5);
                    }
            if (found == 1 && size && offset + size <= std::uint64_t(info.st_size)) {
                const auto part = path + ".part";
                const int out = ::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
                std::vector<char> block(1 << 20);
                std::uint64_t copied = 0;
                while (out >= 0 && copied < size) {
                    const auto count = ::pread(file, block.data(), std::min<std::uint64_t>(block.size(), size - copied), off_t(offset + copied));
                    if (count <= 0 || ::write(out, block.data(), std::size_t(count)) != count)
                        break;
                    copied += std::uint64_t(count);
                }
                if (out >= 0 && !::close(out) && copied == size)
                    ::rename(part.c_str(), path.c_str());
                else
                    ::unlink(part.c_str());
            }
            if (file >= 0)
                ::close(file);
        }

        // Archives are ours to write: the files where Metal keeps what it compiles stop at 1 GB, less
        // than the pairs of a large game, and then nothing more is kept.
        API_AVAILABLE(macos(26.0))
        id<MTL4Archive> open(Archive &archive, id<MTLDevice> device)
        {
            std::call_once(archive.once, [&] {
                NSError *error = nil;
                archive.archive = [device newArchiveWithURL:archive.place error:&error];
                if (!archive.archive) {
                    Utils::Log::error("[METAL] {} refused: {}", archive.place.lastPathComponent.UTF8String, reason(error));
                    return;
                }
                const std::lock_guard lock(g_mutex);
                g_opened = [g_opened arrayByAddingObject:archive.archive];
            });
            return archive.archive;
        }

        API_AVAILABLE(macos(26.0))
        id<MTL4Archive> archiveOf(std::uint64_t name)
        {
            const auto noted = g_noted.find(name);
            const auto known = noted == g_noted.end() ? g_archives.end() : g_archives.find(noted->second);
            return known == g_archives.end() ? nil : open(*known->second, g_device);
        }

        API_AVAILABLE(macos(26.0))
        void writeArchive(const Batch &batch)
        {
            if (batch.names.empty())
                return;
            std::uint64_t number;
            {
                const std::lock_guard lock(g_mutex);
                number = g_nextArchive++;
            }
            ::unlink(archiveFile(number).c_str()); // left by a preparation that was cut
            NSError *error = nil;
            const id<MTL4PipelineDataSetSerializer> serializer = batch.serializer;
            if (![serializer serializeAsArchiveAndFlushToURL:address(archiveFile(number)) error:&error]) {
                Utils::Log::error("[METAL] archive {} not written: {}", number, reason(error));
                return;
            }
            keepGpuCode(archiveFile(number));
            std::vector<Noted> words;
            for (const auto name: batch.names)
                words.push_back({name, number});
            Archive written;
            written.place = address(archiveFile(number));
            open(written, g_device);
            const std::lock_guard lock(g_mutex);
            const auto bytes = words.size() * sizeof(Noted);
            if (::write(g_file, words.data(), bytes) != ssize_t(bytes))
                Utils::Log::error("[METAL] pairs of shaders not noted");
        }

        // Compiles a pair in the current batch, and writes the batch when it was the last one.
        // Two threads that compile the same shader both add it to the batch: Metal then frees the code of
        // the first one, even if a third thread is reading it, and crashes. The code of a vertex shader
        // depends on what is used of its outputs, which the source of the pixel shader does not tell. So
        // one thread at a time compiles pairs of a vertex shader in a batch; the others go to another
        // batch. The code of a pixel shader is the same in all its pairs: only the first one is alone.
        API_AVAILABLE(macos(26.0))
        id<MTLRenderPipelineState> archive(std::uint64_t name, std::uint64_t vertex, std::uint64_t pixel,
                                           id<MTLRenderPipelineState> (^compile)(id<MTL4Compiler>))
        {
            std::shared_ptr<Batch> batch;
            {
                std::unique_lock lock(g_mutex);
                g_shaderDone.wait(lock, [&] {
                    for (std::size_t i = 0; i < kBatches; ++i) {
                        auto &current = g_batches[(vertex + i) % kBatches];
                        if (!current || current->started == kArchivePairs) {
                            current = std::make_shared<Batch>();
                            MTL4PipelineDataSetSerializerDescriptor *captured = [MTL4PipelineDataSetSerializerDescriptor new];
                            captured.configuration = MTL4PipelineDataSetSerializerConfigurationCaptureBinaries;
                            current->serializer = [g_device newPipelineDataSetSerializerWithDescriptor:captured];
                            MTL4CompilerDescriptor *descriptor = [MTL4CompilerDescriptor new];
                            descriptor.pipelineDataSetSerializer = current->serializer;
                            current->compiler = [g_device newCompilerWithDescriptor:descriptor error:nil];
                        }
                        if (current->free(vertex, pixel) && (!batch || current->known.contains(vertex))) {
                            batch = current;
                            if (batch->known.contains(vertex))
                                break;
                        }
                    }
                    return bool(batch);
                });
                ++batch->started;
                batch->busy.insert(vertex);
                if (!batch->known.contains(pixel))
                    batch->busy.insert(pixel);
            }
            const id<MTLRenderPipelineState> state = compile(batch->compiler);
            bool last;
            {
                const std::lock_guard lock(g_mutex);
                if (state)
                    batch->names.push_back(name);
                last = ++batch->ended == kArchivePairs;
                for (const auto shader: {vertex, pixel}) {
                    batch->busy.erase(shader);
                    if (state)
                        batch->known.insert(shader);
                }
            }
            g_shaderDone.notify_all();
            if (last)
                writeArchive(*batch);
            return state;
        }

        API_AVAILABLE(macos(26.0))
        id<MTLRenderPipelineState> compile(std::uint64_t name, MTLRenderPipelineDescriptor *asked)
        {
            const auto function = [](id<MTLFunction> from) {
                MTL4LibraryFunctionDescriptor *descriptor = [MTL4LibraryFunctionDescriptor new];
                descriptor.library = objc_getAssociatedObject(from, &g_libraryKey);
                descriptor.name = from.name;
                return descriptor;
            };
            MTL4RenderPipelineDescriptor *pair = [MTL4RenderPipelineDescriptor new];
            pair.vertexFunctionDescriptor = function(asked.vertexFunction);
            pair.fragmentFunctionDescriptor = function(asked.fragmentFunction);
            pair.vertexDescriptor = asked.vertexDescriptor;
            pair.rasterSampleCount = asked.rasterSampleCount;
            pair.alphaToCoverageState = asked.alphaToCoverageEnabled ? MTL4AlphaToCoverageStateEnabled : MTL4AlphaToCoverageStateDisabled;
            pair.alphaToOneState = asked.alphaToOneEnabled ? MTL4AlphaToOneStateEnabled : MTL4AlphaToOneStateDisabled;
            pair.rasterizationEnabled = asked.rasterizationEnabled;
            pair.inputPrimitiveTopology = asked.inputPrimitiveTopology;
            pair.maxVertexAmplificationCount = asked.maxVertexAmplificationCount;
            pair.supportIndirectCommandBuffers = asked.supportIndirectCommandBuffers ? MTL4IndirectCommandBufferSupportStateEnabled
                                                                                     : MTL4IndirectCommandBufferSupportStateDisabled;
            for (unsigned i = 0; i < 8; ++i) {
                pair.colorAttachments[i].pixelFormat = MTLPixelFormatUnspecialized;
                pair.colorAttachments[i].writeMask = MTLColorWriteMaskUnspecialized;
                pair.colorAttachments[i].blendingState = MTL4BlendStateUnspecialized;
            }
            if (const id<MTL4Archive> kept = archiveOf(name))
                if (const id<MTLRenderPipelineState> state = [kept newRenderPipelineStateWithDescriptor:pair error:nil])
                    return state;
            // A shader found in an archive, in a pair with another one, is not compiled again.
            const auto build = ^(id<MTL4Compiler> compiler) {
              MTL4CompilerTaskOptions *options = [MTL4CompilerTaskOptions new];
              {
                  const std::lock_guard lock(g_mutex);
                  options.lookupArchives = g_opened;
              }
              NSError *error = nil;
              const id<MTLRenderPipelineState> state = [compiler newRenderPipelineStateWithDescriptor:pair compilerTaskOptions:options error:&error];
              if (!state)
                  Utils::Log::error("[METAL] pair of shaders refused: {}", reason(error));
              return state;
            };
            return g_preparing ? archive(name, shaderName(asked.vertexFunction), shaderName(asked.fragmentFunction), build) : build(g_compiler);
        }

        API_AVAILABLE(macos(26.0))
        id<MTLRenderPipelineState> specialize(id<MTLRenderPipelineState> pair, MTLRenderPipelineDescriptor *asked)
        {
            const auto descriptor = static_cast<MTL4RenderPipelineDescriptor *>([pair newRenderPipelineDescriptorForSpecialization]);
            for (unsigned i = 0; i < 8; ++i) {
                MTLRenderPipelineColorAttachmentDescriptor *from = asked.colorAttachments[i];
                MTL4RenderPipelineColorAttachmentDescriptor *to = descriptor.colorAttachments[i];
                to.pixelFormat = from.pixelFormat;
                to.writeMask = from.writeMask;
                to.blendingState = from.blendingEnabled ? MTL4BlendStateEnabled : MTL4BlendStateDisabled;
                to.sourceRGBBlendFactor = from.sourceRGBBlendFactor;
                to.destinationRGBBlendFactor = from.destinationRGBBlendFactor;
                to.rgbBlendOperation = from.rgbBlendOperation;
                to.sourceAlphaBlendFactor = from.sourceAlphaBlendFactor;
                to.destinationAlphaBlendFactor = from.destinationAlphaBlendFactor;
                to.alphaBlendOperation = from.alphaBlendOperation;
            }
            NSError *error = nil;
            const id<MTL4Compiler> compiler = g_compiler;
            const id<MTLRenderPipelineState> state = [compiler newRenderPipelineStateBySpecializationWithDescriptor:descriptor
                                                                                                           pipeline:pair
                                                                                                              error:&error];
            if (!state)
                Utils::Log::error("[METAL] state refused: {}", reason(error));
            return state;
        }

        // Whether the pair is to be compiled for every state. In a game that was prepared, a pair not
        // foreseen is too: its shaders are often in the archives, with others.
        bool prepared(std::uint64_t name) { return name && (g_preparing || !g_noted.empty()); }

        API_AVAILABLE(macos(26.0))
        id<MTLRenderPipelineState> pipeline(std::uint64_t name, MTLRenderPipelineDescriptor *asked)
        {
            std::shared_ptr<Pair> pair;
            {
                const std::lock_guard lock(g_mutex);
                if (g_preparing && g_anyPair && g_noted.contains(name))
                    return g_anyPair; // nothing is drawn with it
                auto &known = g_pairs[name];
                if (!known)
                    known = std::make_shared<Pair>();
                pair = known;
            }
            std::call_once(pair->once, [&] {
                pair->state = compile(name, asked);
            });
            if (g_preparing) { // thousands of pairs, each used once or twice: the archives keep them
                const std::lock_guard lock(g_mutex);
                g_pairs.erase(name);
                if (!g_anyPair)
                    g_anyPair = pair->state;
                return pair->state; // nothing is drawn with it: its states are left to the game
            }
            return pair->state ? specialize(pair->state, asked) : nil;
        }

        void newPipeline(id self, SEL command, MTLRenderPipelineDescriptor *asked, PipelineHandler handler)
        {
            if (@available(macOS 26.0, *)) {
                const auto name = pairName(asked);
                if (prepared(name)) {
                    // MoltenVK holds locks during this call, one for the whole device and the one its
                    // handler takes, then waits for the handler: `asked` does not change meanwhile.
                    const auto priority = g_preparing ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INITIATED;
                    dispatch_async(dispatch_get_global_queue(priority, 0), ^{
                      @autoreleasepool {
                          if (const id<MTLRenderPipelineState> state = pipeline(name, asked))
                              handler(state, nil);
                          else
                              g_newPipeline(self, command, asked, handler);
                      }
                    });
                    return;
                }
            }
            g_newPipeline(self, command, asked, handler);
        }
    } // namespace

    void enable(const std::string &directory, bool preparing)
    {
        if (g_enabled || !requested() || directory.empty())
            return;
        if (@available(macOS 26.0, *)) {
            const id<MTLDevice> device = MTLCreateSystemDefaultDevice(); // the object MoltenVK uses too
            if (!device || ![device supportsFamily:MTLGPUFamilyMetal4])
                return;
            g_device = device;
            g_directory = directory;
            g_compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:nil];
            if (!g_compiler)
                return;
            g_file = ::open((directory + "/pairs").c_str(), O_RDWR | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (g_file < 0)
                return;
            struct stat info{};
            if (!::fstat(g_file, &info) && info.st_size % sizeof(Noted)) // cut while it was written
                ::ftruncate(g_file, info.st_size - info.st_size % off_t(sizeof(Noted)));
            for (Noted noted; ::read(g_file, &noted, sizeof(noted)) == sizeof(noted);) {
                const auto [archive, added] = g_archives.try_emplace(noted.archive);
                if (added && !::access(archiveFile(noted.archive).c_str(), R_OK)) {
                    archive->second = std::make_shared<Archive>();
                    archive->second->place = address(archiveFile(noted.archive));
                }
                if (!archive->second) // lost: to be compiled again
                    continue;
                g_noted[noted.name] = noted.archive;
                g_nextArchive = std::max(g_nextArchive, noted.archive + 1);
            }
            const Class type = object_getClass(device);
            const auto library = class_getInstanceMethod(type, @selector(newLibraryWithSource:options:completionHandler:));
            const auto render = class_getInstanceMethod(type, @selector(newRenderPipelineStateWithDescriptor:completionHandler:));
            if (!library || !render)
                return;
            g_preparing = preparing;
            // Opening one takes 30 to 70 ms: the game must not wait for it.
            for (const auto &[number, entry]: g_archives) {
                if (!entry)
                    continue;
                const auto archive = entry; // the game may end first
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                  @autoreleasepool {
                      open(*archive, device);
                  }
                });
            }
            // The previous methods are in place before the new ones can be called.
            g_newLibrary = reinterpret_cast<NewLibrary>(method_getImplementation(library));
            g_newPipeline = reinterpret_cast<NewPipeline>(method_getImplementation(render));
            method_setImplementation(library, reinterpret_cast<IMP>(newLibrary));
            method_setImplementation(render, reinterpret_cast<IMP>(newPipeline));
            g_enabled = true;
        }
    }

    void finish()
    {
        if (!g_enabled)
            return;
        if (@available(macOS 26.0, *))
            for (auto &current: g_batches)
                if (const auto batch = std::exchange(current, nullptr); batch && batch->started < kArchivePairs)
                    writeArchive(*batch);
        g_archives.clear();
        g_opened = @[];
        // Metal leaves its working folders behind.
        std::error_code error;
        for (const auto &entry: std::filesystem::directory_iterator(g_directory, error))
            if (std::error_code ignored; entry.path().filename().string().starts_with("gpuarchiver-"))
                std::filesystem::remove_all(entry.path(), ignored);
    }
} // namespace Core::Gfx::MetalPipelines

#else

void Core::Gfx::MetalPipelines::enable(const std::string &, bool) {}
void Core::Gfx::MetalPipelines::finish() {}

#endif
