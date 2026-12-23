#pragma once

#include <QImage>
#include <QMutex>
#include <QQuickItem>

class GameView : public QQuickItem {
        Q_OBJECT
        // Enlarge frames smaller than the view with the platform's upscaler, where there is one.
        Q_PROPERTY(bool upscaling READ upscaling WRITE setUpscaling NOTIFY upscalingChanged)
        Q_PROPERTY(bool upscalingAvailable READ upscalingAvailable CONSTANT)
    public:
        explicit GameView(QQuickItem *parent = nullptr);
        bool upscaling() const { return m_upscaling; }
        void setUpscaling(bool enabled);
        static bool upscalingAvailable();
        // Off, the game does not wait for its frames to be shown: the view shows the newest one.
        void setFrameLimit(bool enabled);
    public slots:
        void setFrame(const QImage &image, quint64 sequence);
    signals:
        void frameUploaded(quint64 sequence, quint64 revision);
        void framePresented(quint64 sequence);
        void upscalingChanged();

    protected:
        QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) override;
        bool eventFilter(QObject *object, QEvent *event) override;

    private:
        void releaseFrame();
        QMutex m_mutex;
        QImage m_frame;
        quint64 m_sequence{}, m_revision{}, m_uploaded{}, m_ready{};
        bool m_upscaling{};
        bool m_frameLimit;
};
