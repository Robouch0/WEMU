#include <gtest/gtest.h>
#include <limits>

#include "SessionFrame.hpp"
#include "frontend/QtSessionProtocol.hpp"

TEST(SessionProtocolTest, SplitAndCoalescedPacketsPreserveMessageBoundaries)
{
    QByteArray body;
    QDataStream stream(&body, QIODevice::WriteOnly);
    WemuSession::configure(stream);
    stream << quint32(WemuSession::Type::Hello) << WemuSession::version;
    const auto packet = WemuSession::packet(body);
    for (qsizetype split = 0; split < packet.size(); ++split) {
        auto buffer = packet.first(split);
        QByteArray decoded;
        EXPECT_FALSE(WemuSession::take(buffer, decoded));
        buffer += packet.sliced(split);
        buffer += packet;
        EXPECT_TRUE(WemuSession::take(buffer, decoded));
        EXPECT_EQ(decoded, body);
        EXPECT_TRUE(WemuSession::take(buffer, decoded));
        EXPECT_EQ(decoded, body);
        EXPECT_TRUE(buffer.isEmpty());
    }
}

TEST(SessionProtocolTest, InvalidLengthsAreRejectedBeforeAllocatingPayloads)
{
    for (quint32 length: {0u, 3u, WemuSession::maximumMessage + 1, 0xFFFFFFFFu}) {
        QByteArray buffer(4, '\0'), decoded;
        qToLittleEndian(length, buffer.data());
        EXPECT_THROW(WemuSession::take(buffer, decoded), std::runtime_error);
        EXPECT_TRUE(decoded.isEmpty());
    }
    EXPECT_THROW(WemuSession::packet(QByteArray(3, '\0')), std::runtime_error);
}

TEST(SessionProtocolTest, SeparatePixelPayloadUsesIdenticalWireFormat)
{
    QByteArray metadata;
    QDataStream stream(&metadata, QIODevice::WriteOnly);
    WemuSession::configure(stream);
    stream << quint32(WemuSession::Type::Frame) << quint64(17) << quint32(2) << quint32(1) << 30.0 << 15.0 << quint64(18) << quint64(9) << quint32(2);
    const QByteArray pixels("\x01\x02\x03\xff\x04\x05\x06\xff", 8);
    const auto bytes = WemuSession::packetHeader(metadata, pixels.size()) + pixels;
    EXPECT_EQ(bytes, WemuSession::packet(metadata + pixels));
    for (qsizetype split = 0; split < bytes.size(); ++split) {
        auto buffer = bytes.first(split);
        QByteArray decoded;
        EXPECT_FALSE(WemuSession::take(buffer, decoded));
        buffer += bytes.sliced(split);
        ASSERT_TRUE(WemuSession::take(buffer, decoded));
        EXPECT_EQ(decoded, metadata + pixels);
        EXPECT_TRUE(buffer.isEmpty());
    }
    EXPECT_THROW(WemuSession::packetHeader(metadata, -1), std::runtime_error);
    EXPECT_THROW(WemuSession::packetHeader(metadata, WemuSession::maximumMessage), std::runtime_error);
}

TEST(SessionProtocolTest, FrameStorageSurvivesPacketReuseAndWritableCopiesDetach)
{
    QByteArray packet(52, '\0');
    const QByteArray pixels("\x01\x02\x03\xff\x04\x05\x06\xff", 8);
    packet += pixels;
    const auto *source = reinterpret_cast<const uchar *>(packet.constData() + 52);
    auto image = WemuSession::frameImage(std::move(packet), 52, 2, 1);
    ASSERT_FALSE(image.isNull());
    EXPECT_EQ(image.constBits(), source); // No pixel allocation or copy.
    auto renderThreadImage = image;
    image = {};
    packet = QByteArray(1024, 'x');
    EXPECT_EQ(QByteArray(reinterpret_cast<const char *>(renderThreadImage.constBits()), 8), pixels);
    auto writable = renderThreadImage;
    writable.bits()[0] = 42;
    EXPECT_EQ(renderThreadImage.constBits()[0], 1);
    EXPECT_NE(writable.constBits(), source);
    renderThreadImage = {};
    EXPECT_EQ(writable.constBits()[0], 42);
    EXPECT_THROW(WemuSession::frameImage(QByteArray(8, '\0'), 0, 0, 1), std::runtime_error);
    EXPECT_THROW(WemuSession::frameImage(QByteArray(8, '\0'), -1, 2, 1), std::runtime_error);
    EXPECT_THROW(WemuSession::frameImage(QByteArray(8, '\0'), 9, 2, 1), std::runtime_error);
    EXPECT_THROW(WemuSession::frameImage(QByteArray(7, '\0'), 0, 2, 1), std::runtime_error);
}

TEST(SessionProtocolTest, ScanoutPaddingIsOpaqueEvenWhenTheGuestClearsItToZero)
{
    const QByteArray packet("\x11\x22\x33\x00\x44\x55\x66\x40", 8);
    auto image = WemuSession::frameImage(packet, 0, 2, 1);
    EXPECT_EQ(image.constBits()[0], 0x11);
    EXPECT_EQ(image.constBits()[3], 255);
    EXPECT_EQ(image.constBits()[7], 255);
    EXPECT_EQ(static_cast<unsigned char>(packet[3]), 0); // shared wire packet stays immutable
    EXPECT_EQ(image.pixelColor(0, 0).alpha(), 255);
}

TEST(SessionProtocolTest, GamepadStateRoundTripsAndClampsUntrustedValues)
{
    Core::Gfx::GamepadState state;
    state.leftStick = {0.5f, -0.25f};
    state.rightStick = {3.0f, std::numeric_limits<float>::quiet_NaN()};
    state.touched = true;
    state.touchX = 900;
    state.touchY = 120;
    state.accel = {0.0f, -1.0f, 20.0f};
    state.gyro = {0.25f, 0.0f, -0.5f};
    QByteArray body;
    {
        QDataStream out(&body, QIODevice::WriteOnly);
        WemuSession::configure(out);
        WemuSession::writeGamepad(out, state);
    }
    QDataStream in(body);
    WemuSession::configure(in);
    const auto read = WemuSession::readGamepad(in);
    EXPECT_EQ(in.status(), QDataStream::Ok);
    EXPECT_TRUE(in.atEnd());
    EXPECT_FLOAT_EQ(read.leftStick[0], 0.5f);
    EXPECT_FLOAT_EQ(read.leftStick[1], -0.25f);
    EXPECT_FLOAT_EQ(read.rightStick[0], 1.0f);
    EXPECT_FLOAT_EQ(read.rightStick[1], 0.0f);
    EXPECT_TRUE(read.touched);
    EXPECT_EQ(read.touchX, 853);
    EXPECT_EQ(read.touchY, 120);
    EXPECT_FLOAT_EQ(read.accel[2], 8.0f);
    EXPECT_FLOAT_EQ(read.gyro[2], -0.5f);
}

TEST(SessionProtocolTest, ControllersRoundTripAndDisconnectedChannelsCarryNoInput)
{
    WemuSession::Controllers controllers;
    controllers[0] = {true, 0x8000u, {0.5f, -1.0f}, {0.0f, 0.25f}};
    controllers[2] = {true, 0x0008u, {4.0f, std::numeric_limits<float>::quiet_NaN()}, {}};
    controllers[3] = {false, 0x8000u, {1.0f, 1.0f}, {}};
    QByteArray body;
    {
        QDataStream out(&body, QIODevice::WriteOnly);
        WemuSession::configure(out);
        WemuSession::writeControllers(out, controllers);
    }
    QDataStream in(body);
    WemuSession::configure(in);
    const auto read = WemuSession::readControllers(in);
    EXPECT_EQ(in.status(), QDataStream::Ok);
    EXPECT_TRUE(in.atEnd());
    EXPECT_EQ(read[0], controllers[0]);
    EXPECT_FALSE(read[1].connected);
    EXPECT_TRUE(read[2].connected);
    EXPECT_FLOAT_EQ(read[2].leftStick[0], 1.0f);
    EXPECT_FLOAT_EQ(read[2].leftStick[1], 0.0f);
    EXPECT_FALSE(read[3].connected);
    EXPECT_EQ(read[3].buttons, 0u);
    EXPECT_FLOAT_EQ(read[3].leftStick[0], 0.0f);
}

#ifdef __APPLE__
    #include "frontend/SharedFrameBuffer.hpp"

TEST(SessionProtocolTest, SharedFrameSlotsCarryPixelsToTheWindow)
{
    WemuSession::SharedFrameWriter writer;
    ASSERT_TRUE(writer.reserve(1280 * 720 * 4));
    ASSERT_GE(writer.slotBytes(), std::size_t{1280 * 720 * 4});
    for (std::uint64_t sequence = 1; sequence <= 2; ++sequence)
        for (std::size_t i = 0; i < 1280 * 720 * 4; i += 4099)
            writer.slot(sequence)[i] = std::uint8_t(i * sequence);
    WemuSession::SharedFrameReader reader;
    for (std::uint64_t sequence = 1; sequence <= 2; ++sequence) {
        const auto *pixels = reader.slot(writer.name(), writer.slotBytes(), std::uint32_t(sequence % WemuSession::sharedFrameSlots));
        ASSERT_NE(pixels, nullptr);
        for (std::size_t i = 0; i < 1280 * 720 * 4; i += 4099)
            EXPECT_EQ(pixels[i], std::uint8_t(i * sequence));
    }
    // The window unlinked the name once mapped; the core's later writes stay visible to it.
    writer.slot(3)[0] = 0x5A;
    EXPECT_EQ(reader.slot(writer.name(), writer.slotBytes(), 1)[0], 0x5A);
    // Foreign names, bad slots and oversized announcements are refused.
    EXPECT_EQ(reader.slot("/other-name", writer.slotBytes(), 0), nullptr);
    EXPECT_EQ(reader.slot(writer.name(), writer.slotBytes(), 2), nullptr);
    EXPECT_EQ(reader.slot(writer.name(), WemuSession::sharedFrameMaxSlotBytes + 1, 0), nullptr);
    // A larger frame moves to a new object.
    const auto first = writer.name();
    ASSERT_TRUE(writer.reserve(writer.slotBytes() + 1));
    EXPECT_NE(writer.name(), first);
    EXPECT_FALSE(writer.reserve(WemuSession::sharedFrameMaxSlotBytes + 1));
}
#endif
