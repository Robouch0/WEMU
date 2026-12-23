#include <gtest/gtest.h>

#include <QColor>
#include <QCoreApplication>
#include <QThread>
#include <algorithm>
#include <atomic>
#include <utility>

#include "FrameGenerator.hpp"
#include "MotionSmoother.hpp"

namespace {
    std::atomic<unsigned> generationMicroseconds;

    // Images carry their time in frames, in their first pixel: a generated one is halfway.
    constexpr int unit = 2;
    QImage picture(int halves)
    {
        QImage image(16, 9, QImage::Format_RGBX8888);
        image.fill(QColor(halves >> 16 & 255, halves >> 8 & 255, halves & 255));
        return image;
    }
    int halves(const QImage &image) { return int(image.pixel(0, 0) & 0xffffff); }

    class HalfwayGenerator : public FrameGenerator {
        public:
            QImage advance(const QImage &frame) override
            {
                QThread::usleep(generationMicroseconds);
                const int last = std::exchange(m_last, halves(frame));
                return last < 0 ? QImage() : picture((last + m_last) / 2);
            }
            void restart() override { m_last = -1; }

        private:
            int m_last{-1};
    };

    // A game that aims at a frame rate and a display, in real time. As in the application, the game
    // waits for the frames the smoother does not take to be shown.
    class Session {
        public:
            Session(double gameRate, double displayRate) : m_frameTime(1000 / gameRate), m_refreshTime(1000 / displayRate)
            {
                QObject::connect(&smoother, &MotionSmoother::show, [this](const QImage &image) { give(image, false); });
                m_clock.start();
            }
            // The game computes nothing for this long.
            void hitch(double milliseconds) { m_due = now() + milliseconds; }
            void run(double milliseconds)
            {
                frames = accepted = images = 0;
                for (const double end = now() + milliseconds; now() < end; QThread::usleep(200)) {
                    QCoreApplication::processEvents();
                    if (now() >= m_refresh) {
                        m_refresh = std::max(m_refresh + m_refreshTime, now());
                        if (!m_image.isNull())
                            refresh();
                    }
                    if (!m_waiting && now() >= m_due) {
                        m_due = std::max(m_due + m_frameTime, now() - m_frameTime);
                        ++frames;
                        const auto frame = picture(++m_frame * unit);
                        if (smoother.push(frame, 120))
                            ++accepted;
                        else
                            give(frame, true);
                    }
                }
            }
            MotionSmoother smoother;
            int frames{}, accepted{}, images{};
            bool backwards{};

        private:
            double now() const { return double(m_clock.nsecsElapsed()) / 1e6; }
            void give(const QImage &image, bool waiting)
            {
                m_image = image;
                m_waiting = waiting;
            }
            void refresh()
            {
                const int time = halves(std::exchange(m_image, {}));
                backwards |= time <= std::exchange(m_shown, time);
                m_waiting = false;
                ++images;
                smoother.shown();
            }
            const double m_frameTime, m_refreshTime;
            QElapsedTimer m_clock;
            QImage m_image;
            double m_refresh{}, m_due{};
            int m_frame{}, m_shown{};
            bool m_waiting{};
    };
} // namespace

bool FrameGenerator::available() { return true; }
std::unique_ptr<FrameGenerator> FrameGenerator::create(QSize) { return std::make_unique<HalfwayGenerator>(); }

TEST(MotionSmootherTest, HitchesDoNotSlowTheGameDown)
{
    generationMicroseconds = 10500;
    Session session(60, 120);
    session.run(500);
    session.run(1000);
    EXPECT_NEAR(session.frames, 60, 3);
    EXPECT_GT(session.images, 108);
    for (int i = 0; i < 4; ++i) {
        session.hitch(80);
        session.run(130);
    }
    session.run(1000);
    EXPECT_NEAR(session.frames, 60, 3);
    EXPECT_GT(session.images, 100);
    EXPECT_FALSE(session.backwards);
}

TEST(MotionSmootherTest, StopsWhenTheDisplayIsSlowerThanItSays)
{
    generationMicroseconds = 10500;
    Session session(60, 60);
    session.run(1000);
    session.run(1000);
    EXPECT_NEAR(session.frames, 60, 3);
    EXPECT_EQ(session.accepted, 0);
    EXPECT_FALSE(session.backwards);
}

TEST(MotionSmootherTest, StopsWhenImagesTakeTooLongToGenerate)
{
    generationMicroseconds = 25000;
    Session session(60, 120);
    session.run(1500);
    session.run(1000);
    EXPECT_NEAR(session.frames, 60, 3);
    EXPECT_NEAR(session.images, 60, 3);
    EXPECT_EQ(session.accepted, 0);
    EXPECT_FALSE(session.backwards);
}

TEST(MotionSmootherTest, LeavesFastGamesAlone)
{
    generationMicroseconds = 5000;
    Session session(110, 120);
    session.run(1000);
    EXPECT_EQ(session.accepted, 0);
    EXPECT_GT(session.frames, 100);
}

int main(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
