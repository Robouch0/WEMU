#pragma once

#include <QImage>
#include <QMutex>
#include <QElapsedTimer>
#include <QQuickItem>
#include <memory>

class MotionSmoother;

class GameView : public QQuickItem {
        Q_OBJECT
        // Enlarge frames smaller than the view with the platform's upscaler, where there is one.
        Q_PROPERTY(bool upscaling READ upscaling WRITE setUpscaling NOTIFY upscalingChanged)
        Q_PROPERTY(bool upscalingAvailable READ upscalingAvailable CONSTANT)
        // Show generated images between the game's frames, where the platform can make them.
        Q_PROPERTY(bool frameGeneration READ frameGeneration WRITE setFrameGeneration NOTIFY frameGenerationChanged)
        Q_PROPERTY(bool frameGenerationAvailable READ frameGenerationAvailable CONSTANT)
        // Different images shown each second, generated ones included. Negative until measured.
        Q_PROPERTY(double shownFps READ shownFps NOTIFY shownFpsChanged)
    public:
        explicit GameView(QQuickItem *parent = nullptr);
        ~GameView() override;
        bool upscaling() const { return m_upscaling; }
        void setUpscaling(bool enabled);
        static bool upscalingAvailable();
        bool frameGeneration() const { return m_frameGeneration; }
        void setFrameGeneration(bool enabled);
        static bool frameGenerationAvailable();
        double shownFps() const { return m_shownFps; }
        // Off, the game does not wait for its frames to be shown: the view shows the newest one.
        void setFrameLimit(bool enabled);
    public slots:
        void setFrame(const QImage &image, quint64 sequence);
    signals:
        void frameUploaded(quint64 sequence, quint64 revision);
        void framePresented(quint64 sequence);
        void imageShown(); // each image the window shows, a game frame or a generated one
        void upscalingChanged();
        void frameGenerationChanged();
        void shownFpsChanged();

    protected:
        QSGNode *updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) override;
        bool eventFilter(QObject *object, QEvent *event) override;

    private:
        void acknowledge();
        void releaseFrame();
        void showImage(const QImage &image, quint64 sequence);
        void countImage();
        QMutex m_mutex;
        QImage m_frame;
        // m_sequence: the frame to acknowledge once the image shows, 0 when there is none left.
        quint64 m_sequence{}, m_revision{}, m_uploaded{}, m_ready{};
        bool m_upscaling{}, m_frameGeneration{};
        bool m_unseen{}; // the last image given to the window has not been swapped in yet
        std::unique_ptr<MotionSmoother> m_smoother;
        QElapsedTimer m_shownSince;
        unsigned m_shown{};
        double m_shownFps{-1};
        bool m_frameLimit;
};
