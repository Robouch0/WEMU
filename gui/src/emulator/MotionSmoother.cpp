#include "MotionSmoother.hpp"

#include <algorithm>
#include <memory>
#include <utility>

#include "FrameGenerator.hpp"

namespace {
    // Milliseconds. Slower than this is a loading screen or a pause, not motion.
    constexpr double slowestFrame = 100;
} // namespace

class MotionSmoother::Worker : public QObject {
    public:
        // Returns whether frames of this size can be smoothed. Slow.
        bool prepare(QSize size)
        {
            m_generator.reset();
            m_generator = FrameGenerator::create(size);
            return m_generator != nullptr;
        }
        QImage advance(const QImage &frame, bool follows)
        {
            if (!follows)
                m_generator->restart();
            return m_generator->advance(frame);
        }
        void release() { m_generator.reset(); }

    private:
        std::unique_ptr<FrameGenerator> m_generator;
};

MotionSmoother::MotionSmoother(QObject *parent) : QObject(parent), m_worker(new Worker)
{
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread.start();
    m_clock.start();
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    connect(&m_timer, &QTimer::timeout, this, &MotionSmoother::showNext);
}

MotionSmoother::~MotionSmoother()
{
    m_thread.quit();
    m_thread.wait();
}

// Average over the last frames, or 0 until two have arrived.
double MotionSmoother::frameTime() const
{
    return m_arrivals.size() < 2 ? 0 : (m_arrivals.back() - m_arrivals.front()) / double(m_arrivals.size() - 1);
}

void MotionSmoother::push(const QImage &frame, quint64 sequence, double refreshRate)
{
    const double now = double(m_clock.nsecsElapsed()) / 1e6;
    if (!m_arrivals.empty() && now - m_arrivals.back() > slowestFrame) {
        m_arrivals.clear();
        m_following = false;
    }
    m_arrivals.push_back(now);
    if (m_arrivals.size() > 9)
        m_arrivals.pop_front();
    // A little under two refreshes a frame still fits: the frame time varies.
    if (frameTime() * refreshRate / 1000 < 1.8) {
        m_following = false;
        m_images.push_back({frame, sequence});
        showNext();
        return;
    }
    if (frame.size() != m_requestedSize) {
        m_requestedSize = frame.size();
        m_generatorSize = {};
        QMetaObject::invokeMethod(m_worker, [this, size = frame.size()] {
            if (m_worker->prepare(size))
                QMetaObject::invokeMethod(this, [this, size] { generatorReady(size); }, Qt::QueuedConnection);
        });
    }
    if (frame.size() != m_generatorSize) {
        m_images.push_back({frame, sequence});
        showNext();
        return;
    }
    m_generating.push_back({frame, sequence});
    QMetaObject::invokeMethod(m_worker, [this, frame, follows = std::exchange(m_following, true), session = m_session] {
        const auto image = m_worker->advance(frame, follows);
        QMetaObject::invokeMethod(this, [this, image, session] { generated(image, session); }, Qt::QueuedConnection);
    });
}

void MotionSmoother::generatorReady(QSize size)
{
    if (size == m_requestedSize)
        m_generatorSize = size;
}

void MotionSmoother::generated(const QImage &image, unsigned session)
{
    if (session != m_session)
        return;
    auto frame = std::move(m_generating.front());
    m_generating.pop_front();
    if (!image.isNull()) {
        // Slightly closer than evenly spaced, so that a late image does not delay all those after it.
        frame.wait = frameTime() / 2 * 0.9;
        m_images.push_back({image, std::exchange(frame.sequence, 0), frame.wait});
    }
    m_images.push_back(std::move(frame));
    showNext();
}

void MotionSmoother::showNext()
{
    // One at a time: the display would skip an image replaced before its refresh.
    if (m_showing || m_images.empty())
        return;
    const double now = double(m_clock.nsecsElapsed()) / 1e6;
    if (const double wait = m_lastShow + m_images.front().wait - now; wait >= 0.5) {
        m_timer.start(std::max(1, qRound(wait)));
        return;
    }
    const auto image = std::move(m_images.front());
    m_images.pop_front();
    m_lastShow = now;
    m_showing = true;
    emit show(image.pixels, image.sequence);
}

void MotionSmoother::shown()
{
    m_showing = false;
    showNext();
}

void MotionSmoother::flush()
{
    Image newest;
    for (auto *images: {&m_images, &m_generating})
        for (auto &image: *images)
            newest = {image.pixels, std::max(newest.sequence, image.sequence), 0};
    clear();
    if (!newest.pixels.isNull())
        emit show(newest.pixels, newest.sequence);
}

void MotionSmoother::release()
{
    m_requestedSize = m_generatorSize = {};
    QMetaObject::invokeMethod(m_worker, [this] { m_worker->release(); });
}

void MotionSmoother::clear()
{
    ++m_session;
    m_timer.stop();
    m_images.clear();
    m_generating.clear();
    m_arrivals.clear();
    m_following = m_showing = false;
}
