/*
** EPITECH PROJECT, 2026
** core
** File description:
** MetalPipelines -- compiles a pair of shaders once for every state it is drawn with
*/

#include "gfx/MetalPipelines.hpp"

#import <Metal/Metal.h>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#import <objc/runtime.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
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

        bool g_preparing{};
        int g_file{-1};
        id g_compiler; // an MTL4Compiler: it works on several pairs at once
        std::mutex g_mutex; // of the two below
        std::unordered_map<std::uint64_t, std::shared_ptr<Pair>> g_pairs;
        std::unordered_set<std::uint64_t> g_noted;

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

        // What the compiled pair depends on. Zero when this file cannot compile it.
        std::uint64_t pairName(MTLRenderPipelineDescriptor *asked)
        {
            std::vector<std::uint64_t> words;
            for (const id<MTLFunction> &function: {asked.vertexFunction, asked.fragmentFunction}) {
                const id library = function ? objc_getAssociatedObject(function, &g_libraryKey) : nil;
                NSNumber *source = library ? objc_getAssociatedObject(library, &g_sourceKey) : nil;
                if (!source)
                    return 0;
                words.push_back(source.unsignedLongLongValue);
            }
            words.insert(words.end(), {asked.rasterSampleCount, asked.alphaToCoverageEnabled, asked.alphaToOneEnabled, asked.rasterizationEnabled,
                                       asked.inputPrimitiveTopology, asked.maxVertexAmplificationCount, asked.supportIndirectCommandBuffers});
            for (unsigned i = 0; i < 8; ++i)
                words.push_back(asked.colorAttachments[i].pixelFormat != MTLPixelFormatInvalid);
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

        API_AVAILABLE(macos(26.0))
        id<MTLRenderPipelineState> compile(MTLRenderPipelineDescriptor *asked)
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
            for (unsigned i = 0; i < 8; ++i)
                if (asked.colorAttachments[i].pixelFormat != MTLPixelFormatInvalid) {
                    pair.colorAttachments[i].pixelFormat = MTLPixelFormatUnspecialized;
                    pair.colorAttachments[i].writeMask = MTLColorWriteMaskUnspecialized;
                    pair.colorAttachments[i].blendingState = MTL4BlendStateUnspecialized;
                }
            NSError *error = nil;
            const id<MTL4Compiler> compiler = g_compiler;
            const id<MTLRenderPipelineState> state = [compiler newRenderPipelineStateWithDescriptor:pair compilerTaskOptions:nil error:&error];
            if (!state)
                Utils::Log::error("[METAL] pair of shaders refused: {}", reason(error));
            return state;
        }

        API_AVAILABLE(macos(26.0))
        id<MTLRenderPipelineState> specialize(id<MTLRenderPipelineState> pair, MTLRenderPipelineDescriptor *asked)
        {
            const auto descriptor = static_cast<MTL4RenderPipelineDescriptor *>([pair newRenderPipelineDescriptorForSpecialization]);
            for (unsigned i = 0; i < 8; ++i) {
                MTLRenderPipelineColorAttachmentDescriptor *from = asked.colorAttachments[i];
                if (from.pixelFormat == MTLPixelFormatInvalid)
                    continue;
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

        // Whether the pair is to be compiled for every state, or was by a preparation.
        bool prepared(std::uint64_t name)
        {
            const std::lock_guard lock(g_mutex);
            return name && (g_preparing || g_noted.contains(name));
        }

        API_AVAILABLE(macos(26.0))
        id<MTLRenderPipelineState> pipeline(std::uint64_t name, MTLRenderPipelineDescriptor *asked)
        {
            std::shared_ptr<Pair> pair;
            {
                const std::lock_guard lock(g_mutex);
                auto &known = g_pairs[name];
                if (!known)
                    known = std::make_shared<Pair>();
                pair = known;
            }
            std::call_once(pair->once, [&] {
                pair->state = compile(asked);
                if (!pair->state || !g_preparing)
                    return;
                const std::lock_guard lock(g_mutex);
                if (g_noted.insert(name).second && ::write(g_file, &name, sizeof(name)) != sizeof(name))
                    Utils::Log::error("[METAL] pair of shaders not noted");
            });
            const auto state = pair->state ? specialize(pair->state, asked) : nil;
            if (g_preparing) { // thousands of pairs, each used once or twice: macOS keeps them on disk
                const std::lock_guard lock(g_mutex);
                g_pairs.erase(name);
            }
            return state;
        }

        void newPipeline(id self, SEL command, MTLRenderPipelineDescriptor *asked, PipelineHandler handler)
        {
            if (@available(macOS 26.0, *)) {
                const auto name = pairName(asked);
                if (prepared(name)) {
                    // MoltenVK holds locks during this call, one for the whole device and the one its
                    // handler takes, then waits for the handler: `asked` does not change meanwhile.
                    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                      if (const id<MTLRenderPipelineState> state = pipeline(name, asked))
                          handler(state, nil);
                      else
                          g_newPipeline(self, command, asked, handler);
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
            g_compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:nil];
            if (!g_compiler)
                return;
            g_file = ::open((directory + "/pairs").c_str(), O_RDWR | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (g_file < 0)
                return;
            for (std::uint64_t name; ::read(g_file, &name, sizeof(name)) == sizeof(name);)
                g_noted.insert(name);
            const Class type = object_getClass(device);
            const auto library = class_getInstanceMethod(type, @selector(newLibraryWithSource:options:completionHandler:));
            const auto render = class_getInstanceMethod(type, @selector(newRenderPipelineStateWithDescriptor:completionHandler:));
            if (!library || !render)
                return;
            g_preparing = preparing;
            // The previous methods are in place before the new ones can be called.
            g_newLibrary = reinterpret_cast<NewLibrary>(method_getImplementation(library));
            g_newPipeline = reinterpret_cast<NewPipeline>(method_getImplementation(render));
            method_setImplementation(library, reinterpret_cast<IMP>(newLibrary));
            method_setImplementation(render, reinterpret_cast<IMP>(newPipeline));
            g_enabled = true;
        }
    }
} // namespace Core::Gfx::MetalPipelines

#else

void Core::Gfx::MetalPipelines::enable(const std::string &, bool) {}

#endif
