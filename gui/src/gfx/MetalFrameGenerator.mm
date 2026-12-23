#include "FrameGenerator.hpp"
#include <QFile>
#include <array>
#include <initializer_list>
#include <utility>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#include <pthread.h>

namespace {
// Owns a Core Video pixel buffer, and the texture through which the GPU sees it.
struct Surface {
    Surface() = default;
    Surface(const Surface &) = delete;
    Surface &operator=(const Surface &) = delete;
    ~Surface() { CVPixelBufferRelease(buffer); }

    bool create(id<MTLDevice> device, NSDictionary<NSString *, id> *attributes, OSType format, MTLPixelFormat textureFormat)
    {
        NSMutableDictionary *wanted = [attributes mutableCopy];
        wanted[(id)kCVPixelBufferIOSurfacePropertiesKey] = @{};
        wanted[(id)kCVPixelBufferMetalCompatibilityKey] = @YES;
        const auto width = [attributes[(id)kCVPixelBufferWidthKey] unsignedLongValue], height = [attributes[(id)kCVPixelBufferHeightKey] unsignedLongValue];
        if (!width || !height || CVPixelBufferCreate(nullptr, width, height, format, (__bridge CFDictionaryRef)wanted, &buffer) != kCVReturnSuccess)
            return false;
        auto *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:textureFormat width:width height:height mipmapped:NO];
        descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        texture = [device newTextureWithDescriptor:descriptor iosurface:CVPixelBufferGetIOSurface(buffer) plane:0];
        return texture != nil;
    }

    CVPixelBufferRef buffer{};
    id<MTLTexture> texture;
};

class API_AVAILABLE(macos(15.4)) MetalFrameGenerator final : public FrameGenerator {
public:
    ~MetalFrameGenerator() override { [m_estimator endSession]; }

    bool prepare(QSize size)
    {
        m_size = size;
        m_device = MTLCreateSystemDefaultDevice();
        m_queue = [m_device newCommandQueue];
        // Estimated on frames half as wide and high: a quarter of the time, and as good.
        auto *configuration = [[VTOpticalFlowConfiguration alloc] initWithFrameWidth:size.width() / 2
                                                                         frameHeight:size.height() / 2
                                                               qualityPrioritization:VTOpticalFlowConfigurationQualityPrioritizationNormal
                                                                            revision:VTOpticalFlowConfiguration.defaultRevision];
        if (!m_queue || !configuration || ![configuration.frameSupportedPixelFormats containsObject:@(kCVPixelFormatType_64RGBAHalf)])
            return false;
        m_estimator = [VTFrameProcessor new];
        if (![m_estimator startSessionWithConfiguration:configuration error:nil] || !loadShaders())
            return false;
        for (auto &frame : m_frames) {
            frame.full = texture(size, MTLPixelFormatRGBA8Unorm);
            if (!frame.full || !frame.small.create(m_device, configuration.sourcePixelBufferAttributes, kCVPixelFormatType_64RGBAHalf, MTLPixelFormatRGBA16Float))
                return false;
        }
        for (auto *flow : {&m_forward, &m_backward})
            if (!flow->create(m_device, configuration.destinationPixelBufferAttributes, kCVPixelFormatType_TwoComponent16Half, MTLPixelFormatRG16Float))
                return false;
        const QSize blocks((size.width() + 3) / 4, (size.height() + 3) / 4);
        m_motions = texture(blocks, MTLPixelFormatRG16Float);
        m_settled = texture(blocks, MTLPixelFormatRG16Float);
        m_still = texture(size, MTLPixelFormatR8Uint);
        m_image = texture(size, MTLPixelFormatRGBA8Unorm);
        m_unexplained = [m_device newBufferWithLength:sizeof(uint32_t) options:MTLResourceStorageModeShared];
        if (!m_motions || !m_settled || !m_still || !m_image || !m_unexplained)
            return false;
        // The first passes take several times longer: not while a game is waiting.
        QImage blank(size, QImage::Format_RGBX8888);
        blank.fill(Qt::black);
        for (int i = 0; i < 4; ++i)
            advance(blank);
        restart();
        return true;
    }

    QImage advance(const QImage &frame) override
    {
        @autoreleasepool {
            auto &previous = m_frames[m_next ^ 1], &next = m_frames[m_next];
            m_next ^= 1;
            [next.full replaceRegion:region() mipmapLevel:0 withBytes:frame.constBits() bytesPerRow:NSUInteger(frame.bytesPerLine())];
            id<MTLCommandBuffer> commands = [m_queue commandBuffer];
            run(commands, m_shrink, {next.full, next.small.texture}, next.small.texture);
            const bool follows = std::exchange(m_follows, true);
            if (!follows) {
                [commands commit];
                [commands waitUntilCompleted];
                m_time = 0;
                m_clearStill = true;
                return {};
            }
            const auto at = [](int64_t time, const Surface &surface) {
                return [[VTFrameProcessorFrame alloc] initWithBuffer:surface.buffer presentationTimeStamp:CMTimeMake(time, 60)];
            };
            auto *flow = [[VTFrameProcessorOpticalFlow alloc] initWithForwardFlow:m_forward.buffer backwardFlow:m_backward.buffer];
            auto *parameters = [[VTOpticalFlowParameters alloc] initWithSourceFrame:at(m_time, previous.small)
                                                                          nextFrame:at(m_time + 1, next.small)
                                                                     submissionMode:m_time ? VTOpticalFlowParametersSubmissionModeSequential
                                                                                           : VTOpticalFlowParametersSubmissionModeRandom
                                                             destinationOpticalFlow:flow];
            ++m_time;
            [m_estimator processWithCommandBuffer:commands parameters:parameters];
            if (std::exchange(m_clearStill, false))
                clearStill(commands);
            *static_cast<uint32_t *>(m_unexplained.contents) = 0;
            run(commands, m_choose, {previous.small.texture, next.small.texture, m_forward.texture, m_backward.texture, m_motions}, m_motions);
            run(commands, m_settle, {m_motions, m_settled}, m_settled);
            run(commands, m_watch, {previous.full, next.full, m_still}, m_still);
            run(commands, m_blend, {previous.full, next.full, m_forward.texture, m_backward.texture, m_settled, m_still, m_image}, m_image);
            [commands commit];
            [commands waitUntilCompleted];
            // On average, how far the moved frames are from each other: a cut to another scene, a flash.
            const double unexplained = *static_cast<const uint32_t *>(m_unexplained.contents) / 1000. / double(m_motions.width * m_motions.height);
            if (commands.status != MTLCommandBufferStatusCompleted || unexplained > mostUnexplained)
                return {};
            // Images no longer on show are written again: fresh memory costs more than the copy.
            QImage &image = m_images[m_nextImage++ % m_images.size()];
            if (image.isNull() || !image.isDetached())
                image = QImage(m_size, QImage::Format_RGBX8888);
            [m_image getBytes:image.bits() bytesPerRow:NSUInteger(image.bytesPerLine()) fromRegion:region() mipmapLevel:0];
            return image;
        }
    }

    void restart() override { m_follows = false; }

private:
    static constexpr double mostUnexplained = 0.12;

    struct Frame {
        id<MTLTexture> full;
        Surface small;
    };

    bool loadShaders()
    {
        QFile file(":/shaders/FrameGenerator.metal");
        if (!file.open(QIODevice::ReadOnly))
            return false;
        id<MTLLibrary> library = [m_device newLibraryWithSource:QString::fromUtf8(file.readAll()).toNSString() options:nil error:nil];
        const auto pipeline = [&](NSString *name) {
            id<MTLFunction> function = [library newFunctionWithName:name];
            return function ? [m_device newComputePipelineStateWithFunction:function error:nil] : nil;
        };
        m_shrink = pipeline(@"shrink");
        m_choose = pipeline(@"choose");
        m_settle = pipeline(@"settle");
        m_watch = pipeline(@"watch");
        m_blend = pipeline(@"blend");
        return m_shrink && m_choose && m_settle && m_watch && m_blend;
    }

    MTLRegion region() const { return MTLRegionMake2D(0, 0, NSUInteger(m_size.width()), NSUInteger(m_size.height())); }

    id<MTLTexture> texture(QSize size, MTLPixelFormat format) const
    {
        auto *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                              width:NSUInteger(size.width())
                                                                             height:NSUInteger(size.height())
                                                                          mipmapped:NO];
        descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
        descriptor.storageMode = MTLStorageModeShared;
        return [m_device newTextureWithDescriptor:descriptor];
    }

    // One thread for each texel of `target`.
    void run(id<MTLCommandBuffer> commands, id<MTLComputePipelineState> pipeline, std::initializer_list<id<MTLTexture>> textures, id<MTLTexture> target) const
    {
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        NSUInteger index = 0;
        for (id<MTLTexture> texture : textures)
            [encoder setTexture:texture atIndex:index++];
        [encoder setBuffer:m_unexplained offset:0 atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(target.width, target.height, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [encoder endEncoding];
    }

    void clearStill(id<MTLCommandBuffer> commands) const
    {
        auto *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = m_still;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
    }

    QSize m_size;
    id<MTLDevice> m_device;
    id<MTLCommandQueue> m_queue;
    VTFrameProcessor *m_estimator;
    id<MTLComputePipelineState> m_shrink, m_choose, m_settle, m_watch, m_blend;
    std::array<Frame, 2> m_frames;
    Surface m_forward, m_backward;
    id<MTLTexture> m_motions, m_settled, m_still, m_image;
    id<MTLBuffer> m_unexplained;
    std::array<QImage, 4> m_images;
    unsigned m_next{}, m_nextImage{};
    int64_t m_time{};
    bool m_follows{}, m_clearStill{};
};
} // namespace

bool FrameGenerator::available()
{
    if (@available(macOS 15.4, *)) {
        static const bool supported = [] {
            // Frames are written straight to textures the GPU reads: Apple silicon only.
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            return device.hasUnifiedMemory && VTOpticalFlowConfiguration.supported;
        }();
        return supported;
    }
    return false;
}

std::unique_ptr<FrameGenerator> FrameGenerator::create(QSize size)
{
    if (!available())
        return nullptr;
    if (@available(macOS 15.4, *)) {
        // This thread works against the clock from now on.
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        auto generator = std::make_unique<MetalFrameGenerator>();
        if (generator->prepare(size))
            return generator;
    }
    return nullptr;
}
