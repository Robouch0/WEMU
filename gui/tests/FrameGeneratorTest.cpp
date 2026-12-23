#include <gtest/gtest.h>

#include <QPainter>
#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "FrameGenerator.hpp"

namespace {
    constexpr QSize size(1280, 720);

    // A patterned ball over a patterned ground that scrolls, under a label that stays in place.
    QImage scene(int ball, int ground)
    {
        QImage image(size, QImage::Format_RGBX8888);
        QPainter painter(&image);
        for (int y = 0; y < size.height(); y += 40)
            for (int x = -80; x < size.width() + 80; x += 40)
                painter.fillRect(x + ground, y, 40, 40, QColor::fromHsv((x * 7 + y * 3 + 7200) % 360, 90, 90 + (x * 13 + y * 17 + 26000) % 90));
        painter.fillRect(ball, 300, 120, 120, Qt::red);
        painter.fillRect(ball + 30, 330, 60, 60, Qt::yellow);
        painter.fillRect(60, 40, 200, 24, Qt::white);
        painter.fillRect(70, 48, 180, 8, Qt::black);
        return image;
    }

    // Mean difference of a color channel, over part of the image.
    double difference(const QImage &a, const QImage &b, QRect part)
    {
        double sum = 0;
        for (int y = part.top(); y <= part.bottom(); ++y)
            for (int x = part.left(); x <= part.right(); ++x) {
                const auto p = a.pixelColor(x, y), q = b.pixelColor(x, y);
                sum += std::abs(p.red() - q.red()) + std::abs(p.green() - q.green()) + std::abs(p.blue() - q.blue());
            }
        return sum / (3. * part.width() * part.height());
    }

    class FrameGeneratorTest : public testing::Test {
        protected:
            void SetUp() override
            {
                if (!FrameGenerator::available())
                    GTEST_SKIP() << "No motion estimation on this machine";
                generator = FrameGenerator::create(size);
                ASSERT_TRUE(generator);
            }
            std::unique_ptr<FrameGenerator> generator;
    };
} // namespace

TEST_F(FrameGeneratorTest, ShowsMovingThingsHalfwayAndTheInterfaceInPlace)
{
    EXPECT_TRUE(generator->advance(scene(400, 0)).isNull());
    for (int step = 1; step <= 5; ++step) {
        const auto image = generator->advance(scene(400 + step * 24, step * 8));
        ASSERT_EQ(image.size(), size);
        ASSERT_EQ(image.format(), QImage::Format_RGBX8888);
        const auto expected = scene(400 + step * 24 - 12, step * 8 - 4);
        const auto ball = QRect(400 + step * 24 - 12, 300, 120, 120);
        EXPECT_LT(difference(image, expected, ball), 6) << step;
        EXPECT_LT(difference(image, expected, {100, 480, 1000, 200}), 6) << step;
        EXPECT_LT(difference(image, expected, {60, 40, 200, 24}), 6) << step;
    }
}

TEST_F(FrameGeneratorTest, MakesNothingAcrossACutOrARestart)
{
    generator->advance(scene(400, 0));
    EXPECT_FALSE(generator->advance(scene(410, 4)).isNull());
    QImage other(size, QImage::Format_RGBX8888);
    other.fill(Qt::white);
    EXPECT_TRUE(generator->advance(other).isNull());
    EXPECT_FALSE(generator->advance(other).isNull());
    generator->restart();
    EXPECT_TRUE(generator->advance(other).isNull());
}

TEST_F(FrameGeneratorTest, LeavesImagesStillOnShowUntouched)
{
    generator->advance(scene(400, 0));
    std::vector<QImage> shown, copies;
    for (int step = 1; step <= 8; ++step) {
        shown.push_back(generator->advance(scene(400 + step * 10, 0)));
        copies.push_back(shown.back().copy());
    }
    EXPECT_EQ(shown, copies);
}
