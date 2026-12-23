#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QObject>
#include <QThread>
#include <QTimer>
#include <deque>

// Shows a generated image between two game frames (FrameGenerator), at twice the game's frame rate.
// Each frame then shows half a frame later than it would, plus the time to generate that image.
class MotionSmoother : public QObject {
        Q_OBJECT
    public:
        explicit MotionSmoother(QObject *parent = nullptr);
        ~MotionSmoother() override;
        // The game's next frame. `refreshRate` is the display's, in hertz: it must have room for the images.
        void push(const QImage &frame, quint64 sequence, double refreshRate);
        // The image last given by show is on the display.
        void shown();
        // Shows the newest frame at once and forgets the rest.
        void flush();
        // Forgets everything: the game has stopped.
        void clear();
        // Gives back the memory images are generated with. The next frame asks for it again.
        void release();
    signals:
        // The next image to show. A frame's sequence comes with the first image made from it, then 0.
        void show(const QImage &image, quint64 sequence);

    private:
        struct Image {
                QImage pixels;
                quint64 sequence{};
                double wait{}; // least time after the image before it, in milliseconds
        };
        void generatorReady(QSize size);
        void generated(const QImage &image, unsigned session);
        void showNext();
        double frameTime() const;

        class Worker;
        QThread m_thread;
        Worker *m_worker;
        QSize m_generatorSize, m_requestedSize;
        bool m_following{}, m_showing{};
        unsigned m_session{};
        QElapsedTimer m_clock;
        std::deque<double> m_arrivals; // milliseconds
        std::deque<Image> m_generating, m_images;
        double m_lastShow{};
        QTimer m_timer;
};
