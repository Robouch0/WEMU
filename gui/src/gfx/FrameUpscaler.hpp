#pragma once
#include <QImage>
#include <QSize>
#include <memory>

class QQuickWindow;
class QSGTexture;

// Enlarges game frames with the platform's GPU upscaler (MetalFX on macOS), which keeps edges
// sharper than the bilinear filtering of the scene graph. Used on the render thread only.
class FrameUpscaler {
public:
    // Whether this machine has one.
    static bool available();
    // Null when the window is not drawn with the graphics API the upscaler needs.
    static std::unique_ptr<FrameUpscaler> create(QQuickWindow &window);
    virtual ~FrameUpscaler() = default;
    // The frame (RGBX8888) enlarged to `size` pixels, or null when the upscaler cannot do it. The
    // caller owns the texture; its pixels stay valid until the next call.
    virtual QSGTexture *upscale(const QImage &frame, QSize size) = 0;
};

#ifndef __APPLE__
inline bool FrameUpscaler::available() { return false; }
inline std::unique_ptr<FrameUpscaler> FrameUpscaler::create(QQuickWindow &) { return nullptr; }
#endif
