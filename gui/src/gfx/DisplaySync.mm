#include "DisplaySync.hpp"
#include <QEvent>
#include <QQuickWindow>
#include <QSurfaceFormat>
#import <AppKit/AppKit.h>
#import <QuartzCore/CAMetalLayer.h>

struct DisplaySync::Layer {
    CAMetalLayer *metal;
};

namespace {
// Qt puts the view's Metal layer inside a container layer, or not, depending on its version.
CAMetalLayer *metalLayer(CALayer *layer)
{
    if ([layer isKindOfClass:CAMetalLayer.class])
        return static_cast<CAMetalLayer *>(layer);
    for (CALayer *inner in layer.sublayers)
        if (CAMetalLayer *found = metalLayer(inner))
            return found;
    return nil;
}
} // namespace

DisplaySync::DisplaySync(QQuickWindow &window) : m_window(window)
{
    CAMetalLayer *layer = metalLayer(((__bridge NSView *)reinterpret_cast<void *>(window.winId())).layer);
    if (!layer)
        return; // another graphics API, or the software renderer
    m_layer = std::make_unique<Layer>(layer);
    // On the render thread, before it asks for the frame's drawable. Qt turns the setting off when it
    // creates or resizes a swap chain that had no swap interval, and never back on.
    connect(
            &window, &QQuickWindow::beforeFrameBegin, this,
            [this] {
                const bool enabled = m_enabled;
                if (m_layer->metal.displaySyncEnabled != enabled)
                    m_layer->metal.displaySyncEnabled = enabled;
            },
            Qt::DirectConnection);
    window.installEventFilter(this);
}

DisplaySync::~DisplaySync() = default;

void DisplaySync::setDefault(bool)
{
    // Without a swap interval, Qt starts a frame this many milliseconds after it is asked for: 5 unless told.
    if (!qEnvironmentVariableIsSet("QT_QPA_UPDATE_IDLE_TIME"))
        qputenv("QT_QPA_UPDATE_IDLE_TIME", "0");
}

void DisplaySync::setEnabled(bool enabled)
{
    if (!m_layer)
        return;
    m_enabled = enabled;
    m_window.requestUpdate();
}

// Qt starts a frame at the display's next refresh, unless the window has no swap interval. That may only
// change as an update arrives: one still waiting for the display would never come, and block the next ones.
bool DisplaySync::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::UpdateRequest && object == &m_window) {
        auto format = m_window.requestedFormat();
        if (const int interval = m_enabled ? 1 : 0; format.swapInterval() != interval) {
            format.setSwapInterval(interval);
            m_window.setFormat(format);
        }
    }
    return QObject::eventFilter(object, event);
}
