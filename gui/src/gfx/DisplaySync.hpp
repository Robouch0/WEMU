#pragma once
#include <QObject>
#include <atomic>
#include <memory>

class QQuickWindow;

// Whether a window waits for the display's refresh before it shows a frame. Without the wait a
// frame appears sooner, and may tear on displays the system lets applications draw to directly.
// macOS applies a change at once; elsewhere it applies to windows created after setDefault.
class DisplaySync : public QObject {
public:
    explicit DisplaySync(QQuickWindow &window);
    ~DisplaySync() override;
    // Before the first window.
    static void setDefault(bool enabled);
    void setEnabled(bool enabled);

private:
#ifdef __APPLE__
    bool eventFilter(QObject *object, QEvent *event) override;

    struct Layer;
    std::unique_ptr<Layer> m_layer;
    std::atomic<bool> m_enabled{true};
    QQuickWindow &m_window;
#endif
};
