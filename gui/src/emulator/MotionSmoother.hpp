#pragma once

#include <QElapsedTimer>
#include <QImage>
#include <QObject>
#include <QThread>
#include <QTimer>
#include <deque>

// Shows a generated image between two game frames (FrameGenerator), at twice the game's frame rate.
// Each frame then shows half a frame later than it would, plus the time to generate that image.
// The game never waits for it: images that would be late are dropped.
class MotionSmoother : public QObject {
        Q_OBJECT
    public:
        explicit MotionSmoother(QObject *parent = nullptr);
        ~MotionSmoother() override;
        // The game's next frame. `refreshRate` is the display's, in hertz. Returns whether the frame will
        // come through show; otherwise there is no room or no time for more images, and the caller shows it.
        bool push(const QImage &frame, double refreshRate);
        // The image last given by show is on the display.
        void shown();
        // Shows the newest frame at once and forgets the rest.
        void flush();
        // Forgets everything: the game has stopped.
        void clear();
        // Gives back the memory images are generated with. The next frame asks for it again.
        void release();
    signals:
        // The next image to show.
        void show(const QImage &image);

    private:
        struct Image {
                QImage pixels;
                double wait{}; // least time after the image before it, in milliseconds
        };
        double now() const;
        double frameTime() const;
        void prepare(QSize size);
        void generate(const QImage &frame);
        void generated(const QImage &image);
        void late();
        void showNext();
        void dropImages();

        class Worker;
        QThread m_thread;
        Worker *m_worker;
        QSize m_generatorSize, m_requestedSize;
        bool m_following{}, m_showing{};
        unsigned m_session{};
        QElapsedTimer m_clock;
        std::deque<double> m_arrivals; // milliseconds
        QImage m_generating, m_next; // the frame being worked on, and the newest one after it
        std::deque<Image> m_images;
        double m_lastShow{}, m_resume{}, m_rest{};
        int m_lateness{};
        QTimer m_timer;
};
