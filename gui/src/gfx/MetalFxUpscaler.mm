#include "FrameUpscaler.hpp"
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QSGTexture>
#include <array>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>

namespace {
constexpr auto pixelFormat = MTLPixelFormatRGBA8Unorm;

class API_AVAILABLE(macos(13.0)) MetalFxUpscaler final : public FrameUpscaler {
public:
    MetalFxUpscaler(QQuickWindow &window, id<MTLDevice> device, id<MTLCommandQueue> queue)
        : m_window(window), m_device(device), m_queue(queue), m_freeInputs(dispatch_semaphore_create(inputCount))
    {
    }

    ~MetalFxUpscaler() override { retireOutput(); }

    QSGTexture *upscale(const QImage &frame, QSize size) override
    {
        if (!prepare(frame.size(), size))
            return nullptr;
        // An input is written again only once the GPU has read it.
        dispatch_semaphore_wait(m_freeInputs, DISPATCH_TIME_FOREVER);
        id<MTLTexture> input = m_inputs[m_nextInput++ % inputCount];
        [input replaceRegion:MTLRegionMake2D(0, 0, NSUInteger(frame.width()), NSUInteger(frame.height()))
                 mipmapLevel:0
                   withBytes:frame.constBits()
                 bytesPerRow:NSUInteger(frame.bytesPerLine())];
        // The scene graph's own frame follows on the same queue, so it reads the finished output.
        id<MTLCommandBuffer> commands = [m_queue commandBuffer];
        m_scaler.colorTexture = input;
        m_scaler.outputTexture = m_output;
        [m_scaler encodeToCommandBuffer:commands];
        dispatch_semaphore_t freeInputs = m_freeInputs;
        [commands addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(freeInputs); }];
        [commands commit];
        return QNativeInterface::QSGMetalTexture::fromNative(m_output, &m_window, size, QQuickWindow::TextureIsOpaque);
    }

private:
    static constexpr int inputCount = 3;

    bool prepare(QSize from, QSize to)
    {
        if (from == m_from && to == m_to)
            return m_scaler != nil;
        retireOutput();
        m_from = from;
        m_to = to;
        m_output = nil;
        auto *descriptor = [MTLFXSpatialScalerDescriptor new];
        descriptor.colorTextureFormat = descriptor.outputTextureFormat = pixelFormat;
        descriptor.inputWidth = NSUInteger(from.width());
        descriptor.inputHeight = NSUInteger(from.height());
        descriptor.outputWidth = NSUInteger(to.width());
        descriptor.outputHeight = NSUInteger(to.height());
        // The console's scan-out is already encoded for a display.
        descriptor.colorProcessingMode = MTLFXSpatialScalerColorProcessingModePerceptual;
        m_scaler = [descriptor newSpatialScalerWithDevice:m_device];
        if (!m_scaler)
            return false;
        for (auto &input : m_inputs)
            input = texture(from, m_scaler.colorTextureUsage, MTLStorageModeShared);
        m_output = texture(to, m_scaler.outputTextureUsage | MTLTextureUsageShaderRead, MTLStorageModePrivate);
        if (!m_inputs[0] || !m_inputs[1] || !m_inputs[2] || !m_output)
            m_scaler = nil;
        return m_scaler != nil;
    }

    id<MTLTexture> texture(QSize size, MTLTextureUsage usage, MTLStorageMode storage) const
    {
        auto *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixelFormat
                                                                              width:NSUInteger(size.width())
                                                                             height:NSUInteger(size.height())
                                                                          mipmapped:NO];
        descriptor.usage = usage;
        descriptor.storageMode = storage;
        return [m_device newTextureWithDescriptor:descriptor];
    }

    // The scene graph's command buffers do not retain the textures they read. This one does, and its
    // write makes it wait for them.
    void retireOutput()
    {
        if (!m_output)
            return;
        id<MTLCommandBuffer> commands = [m_queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:m_inputs[0]
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(1, 1, 1)
                    toTexture:m_output
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        [commands commit];
    }

    QQuickWindow &m_window;
    id<MTLDevice> m_device;
    id<MTLCommandQueue> m_queue;
    id<MTLFXSpatialScaler> m_scaler;
    std::array<id<MTLTexture>, inputCount> m_inputs{};
    id<MTLTexture> m_output;
    dispatch_semaphore_t m_freeInputs;
    unsigned m_nextInput{};
    QSize m_from, m_to;
};
} // namespace

bool FrameUpscaler::available()
{
    if (@available(macOS 13.0, *)) {
        static const bool supported = [] {
            // Frames are written straight to textures the GPU reads: Apple silicon only.
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            return device.hasUnifiedMemory && [MTLFXSpatialScalerDescriptor supportsDevice:device];
        }();
        return supported;
    }
    return false;
}

std::unique_ptr<FrameUpscaler> FrameUpscaler::create(QQuickWindow &window)
{
    const auto *renderer = window.rendererInterface();
    if (!available() || renderer->graphicsApi() != QSGRendererInterface::Metal)
        return nullptr;
    if (@available(macOS 13.0, *)) {
        id<MTLDevice> device = (__bridge id<MTLDevice>)renderer->getResource(&window, QSGRendererInterface::DeviceResource);
        id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)renderer->getResource(&window, QSGRendererInterface::CommandQueueResource);
        if (device && queue)
            return std::make_unique<MetalFxUpscaler>(window, device, queue);
    }
    return nullptr;
}
