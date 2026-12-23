#pragma once
#include <QImage>
#include <memory>

// Makes the image halfway between two game frames, from the frames alone: the motion between them is
// estimated, then the pixels of both are moved half of it. Used on one thread, which it keeps busy
// for several milliseconds a frame.
class FrameGenerator {
public:
    // Whether this machine can do it.
    static bool available();
    // For frames of one size. Takes seconds the first time. Null when the size is not supported.
    static std::unique_ptr<FrameGenerator> create(QSize size);
    virtual ~FrameGenerator() = default;
    // The image (RGBX8888) between the last frame given and this one, which has the generator's size and
    // the same format. Null after a break, and when the two frames have too little in common.
    virtual QImage advance(const QImage &frame) = 0;
    // The next frame does not follow the last one.
    virtual void restart() = 0;
};

#ifndef __APPLE__
inline bool FrameGenerator::available() { return false; }
inline std::unique_ptr<FrameGenerator> FrameGenerator::create(QSize) { return nullptr; }
#endif
