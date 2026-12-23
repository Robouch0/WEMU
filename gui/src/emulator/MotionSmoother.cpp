#include "MotionSmoother.hpp"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#include "FrameGenerator.hpp"

namespace {
    // Milliseconds. Slower than this is a loading screen or a pause, not motion.
    constexpr double slowestFrame = 100;
    // Milliseconds without generated images once the machine or the display cannot keep up with them,
    // longer each time it happens again soon.
    constexpr double shortestRest = 5000, longestRest = 80000, soon = 30000;
    // One late image in five, lasting, is too many.
    constexpr int lateCost = 4, tooLate = 40;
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

double MotionSmoother::now() const { return double(m_clock.nsecsElapsed()) / 1e6; }

// Median over the last frames, which a few slow ones do not change, or 0 until there are enough.
double MotionSmoother::frameTime() const
{
    if (m_arrivals.size() < 5)
        return 0;
    std::vector<double> times;
    for (std::size_t i = 1; i < m_arrivals.size(); ++i)
        times.push_back(m_arrivals[i] - m_arrivals[i - 1]);
    const auto middle = times.begin() + std::ptrdiff_t(times.size() / 2);
    std::ranges::nth_element(times, middle);
    return *middle;
}

bool MotionSmoother::push(const QImage &frame, double refreshRate)
{
    const double time = now();
    if (!m_arrivals.empty() && time - m_arrivals.back() > slowestFrame) {
        m_arrivals.clear();
        m_following = false;
    }
    m_arrivals.push_back(time);
    if (m_arrivals.size() > 10)
        m_arrivals.pop_front();
    if (frame.size() != m_requestedSize)
        prepare(frame.size());
    // A little under two refreshes a frame still fits: the frame time varies.
    if (frame.size() != m_generatorSize || time < m_resume || frameTime() * refreshRate / 1000 < 1.8) {
        dropImages();
        return false;
    }
    if (m_generating.isNull())
        generate(frame);
    else {
        if (!m_next.isNull())
            late();
        m_next = frame;
    }
    return true;
}

void MotionSmoother::prepare(QSize size)
{
    m_requestedSize = size;
    m_generatorSize = {};
    QMetaObject::invokeMethod(m_worker, [this, size] {
        if (m_worker->prepare(size))
            QMetaObject::invokeMethod(
                    this,
                    [this, size] {
                        if (size == m_requestedSize)
                            m_generatorSize = size;
                    },
                    Qt::QueuedConnection);
    });
}

void MotionSmoother::generate(const QImage &frame)
{
    m_generating = frame;
    QMetaObject::invokeMethod(m_worker, [this, frame, follows = std::exchange(m_following, true), session = m_session] {
        const auto image = m_worker->advance(frame, follows);
        QMetaObject::invokeMethod(
                this,
                [this, image, session] {
                    if (session == m_session)
                        generated(image);
                },
                Qt::QueuedConnection);
    });
}

void MotionSmoother::generated(const QImage &image)
{
    // Images still waiting are from the frame before: showing them now would only delay these ones.
    if (m_images.empty())
        m_lateness = std::max(0, m_lateness - 1);
    else {
        m_images.clear();
        late();
    }
    if (!image.isNull())
        m_images.push_back({image});
    // Slightly closer than evenly spaced, so that a late image does not delay all those after it.
    m_images.push_back({std::exchange(m_generating, {}), image.isNull() ? 0 : frameTime() / 2 * 0.9});
    if (!m_next.isNull())
        generate(std::exchange(m_next, {}));
    showNext();
}

void MotionSmoother::late()
{
    m_lateness += lateCost;
    if (m_lateness < tooLate)
        return;
    m_lateness = 0;
    m_rest = m_resume > 0 && now() - m_resume < soon ? std::min(m_rest * 2, longestRest) : shortestRest;
    m_resume = now() + m_rest;
}

void MotionSmoother::showNext()
{
    // One at a time: the display would skip an image replaced before its refresh. A window that
    // stopped refreshing without a word must not hold them forever.
    if (m_images.empty() || (m_showing && now() - m_lastShow < slowestFrame))
        return;
    if (const double wait = m_lastShow + m_images.front().wait - now(); wait >= 0.5) {
        m_timer.start(std::max(1, qRound(wait)));
        return;
    }
    const auto image = std::move(m_images.front().pixels);
    m_images.pop_front();
    m_lastShow = now();
    m_showing = true;
    emit show(image);
}

void MotionSmoother::shown()
{
    m_showing = false;
    showNext();
}

void MotionSmoother::flush()
{
    const auto newest = !m_next.isNull()         ? m_next
                        : !m_generating.isNull() ? m_generating
                        : !m_images.empty()      ? m_images.back().pixels
                                                 : QImage();
    clear();
    if (!newest.isNull())
        emit show(newest);
}

void MotionSmoother::release()
{
    m_requestedSize = m_generatorSize = {};
    QMetaObject::invokeMethod(m_worker, [this] { m_worker->release(); });
}

// The next frame is shown without them, and does not follow the last one generated from.
void MotionSmoother::dropImages()
{
    ++m_session;
    m_timer.stop();
    m_images.clear();
    m_generating = m_next = {};
    m_following = m_showing = false;
}

void MotionSmoother::clear()
{
    dropImages();
    m_arrivals.clear();
    m_lateness = 0;
    m_resume = 0;
}
