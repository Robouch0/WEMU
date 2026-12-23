#include "GameView.hpp"

#include <QMutexLocker>
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <utility>

namespace {
// WEMU_UNTHROTTLED=1 measures the core, not the display.
bool unthrottled()
{
    static const bool value = qEnvironmentVariableIntValue("WEMU_UNTHROTTLED") == 1;
    return value;
}
} // namespace

GameView::GameView(QQuickItem *parent) : QQuickItem(parent)
{
    setFlag(ItemHasContents, true);
    connect(
            this, &GameView::frameUploaded, this,
            [this](quint64 sequence, quint64 revision) {
                // These callbacks and all revision/sequence writes run on the GUI thread.
                if (!unthrottled() && revision == m_revision && sequence == m_sequence)
                    m_ready = sequence;
            },
            Qt::QueuedConnection);
    connect(this, &QQuickItem::windowChanged, this, [this](QQuickWindow *window) {
        if (!window)
            return;
        connect(
                window, &QQuickWindow::frameSwapped, this,
                [this] {
                    if (m_ready) {
                        const auto sequence = std::exchange(m_ready, 0);
                        emit framePresented(sequence);
                    }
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
    m_ready = 0;
    if (m_sequence)
        emit framePresented(m_sequence);
}

bool GameView::eventFilter(QObject *object, QEvent *event)
{
    if (event->type() == QEvent::Expose && object == window() && !window()->isExposed())
        releaseFrame();
    return QQuickItem::eventFilter(object, event);
}

void GameView::setFrame(const QImage &image, quint64 sequence)
{
    {
        QMutexLocker lock(&m_mutex);
        m_frame = image;
        m_sequence = sequence;
        ++m_revision;
    }
    if (!sequence)
        m_ready = 0;
    update();
    // Unthrottled: acknowledge on receipt (the image is already a private copy) so the
    // window's refresh rate does not pace the core. Each refresh shows the newest frame.
    if (unthrottled() && sequence) {
        m_ready = 0;
        QMetaObject::invokeMethod(this, [this, sequence] { emit framePresented(sequence); }, Qt::QueuedConnection);
        return;
    }
    if (window() && !window()->isExposed() && sequence)
        emit framePresented(sequence);
}

QSGNode *GameView::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *)
{
    auto *node = static_cast<QSGSimpleTextureNode *>(oldNode);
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
        node = new QSGSimpleTextureNode;
        node->setOwnsTexture(true);
        node->setFiltering(QSGTexture::Linear);
    }
    if (revision != m_uploaded || !node->texture()) {
        auto *texture = window()->createTextureFromImage(image, QQuickWindow::TextureIsOpaque);
        if (!texture) {
            delete node;
            return nullptr;
        }
        node->setTexture(texture);
        m_uploaded = revision;
        emit frameUploaded(sequence, revision);
    }
    const auto fit = QSizeF(image.size()).scaled(size(), Qt::KeepAspectRatio);
    node->setRect(QRectF((width() - fit.width()) / 2, (height() - fit.height()) / 2, fit.width(), fit.height()));
    return node;
}
