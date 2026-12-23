#include "GameView.hpp"

#include <QMutexLocker>
#include <QQuickWindow>
#include <QScreen>
#include <QSGSimpleTextureNode>
#include <utility>

#include "FrameGenerator.hpp"
#include "FrameUpscaler.hpp"
#include "MotionSmoother.hpp"

namespace {
struct FrameNode : QSGSimpleTextureNode {
        std::unique_ptr<FrameUpscaler> upscaler;
        QSize enlarged; // pixels of the upscaled texture; empty when it shows the frame itself
};

// WEMU_UNTHROTTLED=1 measures the core, not the display.
bool unthrottled() { return qEnvironmentVariableIntValue("WEMU_UNTHROTTLED") == 1; }
} // namespace

GameView::GameView(QQuickItem *parent) : QQuickItem(parent), m_frameLimit(!unthrottled())
{
    setFlag(ItemHasContents, true);
    connect(
            this, &GameView::frameUploaded, this,
            [this](quint64 sequence, quint64 revision) {
                // These callbacks and all revision/sequence writes run on the GUI thread.
                if (revision != m_revision)
                    return;
                m_unseen = true;
                if (m_frameLimit && sequence && sequence == m_sequence)
                    m_ready = sequence;
            },
            Qt::QueuedConnection);
    connect(this, &GameView::imageShown, this, &GameView::countImage);
    connect(this, &QQuickItem::windowChanged, this, [this](QQuickWindow *window) {
        if (!window)
            return;
        connect(
                window, &QQuickWindow::frameSwapped, this,
                [this] {
                    if (m_ready)
                        acknowledge();
                    if (std::exchange(m_unseen, false))
                        emit imageShown();
                },
                Qt::QueuedConnection);
        connect(window, &QWindow::visibilityChanged, this, [this](QWindow::Visibility visibility) {
            if (visibility == QWindow::Minimized || visibility == QWindow::Hidden)
                releaseFrame();
        });
        window->installEventFilter(this);
    });
}

// A minimized or covered window does not render. Release backpressure without counting UI redraws.
void GameView::releaseFrame()
{
    if (m_smoother)
        m_smoother->flush();
    acknowledge();
}

void GameView::acknowledge()
{
    m_ready = 0;
    quint64 sequence{};
    {
        QMutexLocker lock(&m_mutex);
        sequence = std::exchange(m_sequence, 0);
    }
    if (sequence)
        emit framePresented(sequence);
}

bool GameView::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::Expose && object == window() && !window()->isExposed())
        releaseFrame();
    return QQuickItem::eventFilter(object, event);
}

void GameView::setFrameLimit(bool enabled)
{
    if (unthrottled() || enabled == m_frameLimit)
        return;
    m_frameLimit = enabled;
    if (!m_frameLimit)
        releaseFrame();
}

bool GameView::upscalingAvailable() { return FrameUpscaler::available(); }

void GameView::setUpscaling(bool enabled)
{
    if (enabled == m_upscaling)
        return;
    m_upscaling = enabled;
    update();
    emit upscalingChanged();
}

GameView::~GameView() = default;

bool GameView::frameGenerationAvailable() { return FrameGenerator::available(); }

void GameView::setFrameGeneration(bool enabled)
{
    if (enabled == m_frameGeneration)
        return;
    m_frameGeneration = enabled;
    if (enabled && !m_smoother) {
        m_smoother = std::make_unique<MotionSmoother>();
        connect(m_smoother.get(), &MotionSmoother::show, this, [this](const QImage &image) { showImage(image, 0); });
        connect(this, &GameView::imageShown, m_smoother.get(), &MotionSmoother::shown);
    } else if (!enabled) {
        m_smoother->flush();
        m_smoother->release();
    }
    emit frameGenerationChanged();
}

void GameView::countImage()
{
    ++m_shown;
    if (!m_shownSince.isValid()) {
        m_shown = 0;
        m_shownSince.start();
    } else if (const auto elapsed = m_shownSince.elapsed(); elapsed >= 1000) {
        if (elapsed < 2000) // otherwise the game was paused
            m_shownFps = m_shown * 1000. / double(elapsed);
        m_shown = 0;
        m_shownSince.start();
        emit shownFpsChanged();
    }
}

void GameView::setFrame(const QImage &image, quint64 sequence)
{
    if (m_smoother) {
        if (m_frameGeneration && sequence && window() && window()->isExposed()) {
            if (m_smoother->push(image, window()->screen()->refreshRate())) {
                // The core keeps its own pace: waiting for the images to show would slow the game down.
                QMetaObject::invokeMethod(this, [this, sequence] { emit framePresented(sequence); }, Qt::QueuedConnection);
                return;
            }
        } else
            m_smoother->clear();
    }
    showImage(image, sequence);
}

void GameView::showImage(const QImage &image, quint64 sequence)
{
    {
        QMutexLocker lock(&m_mutex);
        m_frame = image;
        // An image without a sequence leaves the acknowledgement of the frame before it to come.
        if (sequence || image.isNull())
            m_sequence = sequence;
        ++m_revision;
    }
    if (image.isNull())
        m_ready = 0;
    update();
    if (!sequence)
        return;
    // No frame limit: acknowledge on receipt (the image is already a private copy) so the
    // window's refresh rate does not pace the core. Each refresh shows the newest frame.
    if (!m_frameLimit)
        QMetaObject::invokeMethod(this, &GameView::acknowledge, Qt::QueuedConnection);
    else if (window() && !window()->isExposed())
        acknowledge();
}

QSGNode *GameView::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
{
    auto *node = static_cast<FrameNode *>(oldNode);
    QImage image;
    quint64 sequence{}, revision{};
    {
        QMutexLocker lock(&m_mutex);
        image = m_frame;
        sequence = m_sequence;
        revision = m_revision;
    }
    if (image.isNull()) {
        delete node;
        m_uploaded = 0;
        return nullptr;
    }
    if (!node) {
        node = new FrameNode;
        node->setOwnsTexture(true);
        node->setFiltering(QSGTexture::Linear);
    }
    const auto fit = QSizeF(image.size()).scaled(size(), Qt::KeepAspectRatio);
    const auto pixelRatio = window()->effectiveDevicePixelRatio();
    const auto pixels = (fit * pixelRatio).toSize();
    const bool enlarge = m_upscaling && pixels.width() > image.width() && pixels.height() > image.height();
    if (revision != m_uploaded || !node->texture() || node->enlarged != (enlarge ? pixels : QSize{})) {
        QSGTexture *texture{};
        if (enlarge) {
            if (!node->upscaler)
                node->upscaler = FrameUpscaler::create(*window());
            if (node->upscaler)
                texture = node->upscaler->upscale(image, pixels);
        }
        if (!texture)
            texture = window()->createTextureFromImage(image, QQuickWindow::TextureIsOpaque);
        if (!texture) {
            delete node;
            return nullptr;
        }
        node->setTexture(texture);
        node->enlarged = enlarge ? pixels : QSize{};
        if (!enlarge)
            node->upscaler.reset();
        m_uploaded = revision;
        emit frameUploaded(sequence, revision);
    }
    QRectF shown((width() - fit.width()) / 2, (height() - fit.height()) / 2, fit.width(), fit.height());
    if (enlarge) // one texel per screen pixel
        shown = {QPointF((shown.topLeft() * pixelRatio).toPoint()) / pixelRatio, QSizeF(pixels) / pixelRatio};
    node->setRect(shown);
    return node;
}
