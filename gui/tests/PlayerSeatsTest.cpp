#include <QCoreApplication>
#include <QSettings>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include "PlayerSeats.hpp"

namespace {
    using Controller = PlayerSeats::Controller;
    const Controller xbox{"Gamepad 0", "guid-xbox#0", "Xbox Controller"};
    const Controller pro{"Gamepad 1", "guid-pro#0", "Pro Controller"};
    const Controller third{"Gamepad 2", "guid-xbox#1", "Xbox Controller"};

    class PlayerSeatsTest : public ::testing::Test {
        protected:
            QTemporaryDir directory;
            void SetUp() override
            {
                QCoreApplication::setOrganizationName("wemu-tests");
                QCoreApplication::setApplicationName("player-seats");
                ASSERT_TRUE(directory.isValid());
                QSettings::setDefaultFormat(QSettings::IniFormat);
                QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
                QSettings().clear();
            }
    };
} // namespace

TEST_F(PlayerSeatsTest, ControllersFillSeatsInConnectionOrderWithoutAPhone)
{
    PlayerSeats seats;
    seats.syncControllers({xbox, pro});
    EXPECT_EQ(seats.seatOf(xbox.id), 1);
    EXPECT_EQ(seats.seatOf(pro.id), 2);
    EXPECT_EQ(seats.controllerAt(2), pro.id);
}

TEST_F(PlayerSeatsTest, APhoneTakesTheGamePadAndMovesAnAutomaticPlayerOne)
{
    PlayerSeats seats;
    seats.syncControllers({xbox});
    seats.setPhone(true, "Phone");
    EXPECT_EQ(seats.seatOf(xbox.id), 2);
    // With the phone holding player 1, new controllers start at player 2.
    seats.syncControllers({xbox, pro});
    EXPECT_EQ(seats.seatOf(pro.id), 3);
}

TEST_F(PlayerSeatsTest, NobodyMovesWhenThePhoneArrivesDuringAGame)
{
    PlayerSeats seats;
    seats.syncControllers({xbox});
    seats.setInGame(true);
    seats.setPhone(true, "Phone");
    EXPECT_EQ(seats.seatOf(xbox.id), 1);
}

TEST_F(PlayerSeatsTest, APlayerOnePlacedByHandSharesTheGamePadWithThePhone)
{
    PlayerSeats seats;
    seats.syncControllers({xbox, pro});
    seats.assign(xbox.id, 3);
    seats.assign(xbox.id, 1);
    seats.setPhone(true, "Phone");
    EXPECT_EQ(seats.seatOf(xbox.id), 1);
}

TEST_F(PlayerSeatsTest, SeatsAreStickyAndComeBackAfterADisconnection)
{
    PlayerSeats seats;
    seats.syncControllers({xbox, pro, third});
    seats.syncControllers({xbox, third});
    // Player 3 does not move up into the open seat.
    EXPECT_EQ(seats.seatOf(third.id), 3);
    EXPECT_TRUE(seats.controllerAt(2).isEmpty());
    seats.syncControllers({xbox, third, pro});
    EXPECT_EQ(seats.seatOf(pro.id), 2);
}

TEST_F(PlayerSeatsTest, SeatsAreRememberedBetweenLaunches)
{
    {
        PlayerSeats seats;
        seats.syncControllers({xbox, pro});
        seats.assign(pro.id, 4);
    }
    PlayerSeats seats;
    seats.syncControllers({pro});
    EXPECT_EQ(seats.seatOf(pro.id), 4);
}

TEST_F(PlayerSeatsTest, AssigningSwapsWithTheSeatsHolderAndZeroLeaves)
{
    PlayerSeats seats;
    seats.syncControllers({xbox, pro});
    seats.assign(xbox.id, 2);
    EXPECT_EQ(seats.seatOf(xbox.id), 2);
    EXPECT_EQ(seats.seatOf(pro.id), 1);
    seats.leave(pro.id);
    EXPECT_EQ(seats.seatOf(pro.id), 0);
    EXPECT_TRUE(seats.controllerAt(1).isEmpty());
}

TEST_F(PlayerSeatsTest, WithoutAutomaticSeatsControllersJoinByHand)
{
    PlayerSeats seats;
    seats.setAutoSeat(false);
    seats.setPhone(true, "Phone");
    seats.syncControllers({xbox});
    EXPECT_EQ(seats.seatOf(xbox.id), 0);
    EXPECT_TRUE(seats.join(xbox.id));
    EXPECT_EQ(seats.seatOf(xbox.id), 2);
    EXPECT_FALSE(seats.join(xbox.id));
    // Turning automatic seats back on seats whoever still waits.
    seats.syncControllers({xbox, pro});
    EXPECT_EQ(seats.seatOf(pro.id), 0);
    seats.setAutoSeat(true);
    EXPECT_EQ(seats.seatOf(pro.id), 3);
}

TEST_F(PlayerSeatsTest, AnnouncementsNameThePlayer)
{
    PlayerSeats seats;
    QStringList messages;
    QObject::connect(&seats, &PlayerSeats::announced, [&](const QString &message) { messages << message; });
    seats.syncControllers({xbox});
    seats.syncControllers({});
    ASSERT_EQ(messages.size(), 2);
    EXPECT_EQ(messages[0], "Xbox Controller joined as Player 1");
    EXPECT_EQ(messages[1], "Player 1 disconnected");
}
