#include <QCoreApplication>
#include <QSettings>
#include <QTemporaryDir>
#include <gtest/gtest.h>

#include "AppPreferences.hpp"

TEST(AppPreferencesTest, HasSafeDefaults)
{
    QSettings().clear();
    const AppPreferences preferences;
    EXPECT_FALSE(preferences.fullscreen());
    EXPECT_FALSE(preferences.showFps());
    EXPECT_TRUE(preferences.verticalSync());
    EXPECT_FALSE(preferences.upscaling());
    EXPECT_FALSE(preferences.frameGeneration());
    EXPECT_TRUE(preferences.rememberLastGame());
    EXPECT_TRUE(preferences.lastGame().isEmpty());
    EXPECT_TRUE(preferences.gamePreviews());
}

TEST(AppPreferencesTest, KeepsChangesAcrossInstances)
{
    QSettings().clear();
    {
        AppPreferences preferences;
        preferences.setFullscreen(true);
        preferences.setShowFps(true);
        preferences.setVerticalSync(false);
        preferences.setUpscaling(true);
        preferences.setFrameGeneration(true);
        preferences.setRememberLastGame(false);
        preferences.setLastGame("/games/pong/code/pong.rpx");
        preferences.setGamePreviews(false);
    }
    const AppPreferences reloaded;
    EXPECT_TRUE(reloaded.fullscreen());
    EXPECT_TRUE(reloaded.showFps());
    EXPECT_FALSE(reloaded.verticalSync());
    EXPECT_TRUE(reloaded.upscaling());
    EXPECT_TRUE(reloaded.frameGeneration());
    EXPECT_FALSE(reloaded.rememberLastGame());
    EXPECT_EQ(reloaded.lastGame(), "/games/pong/code/pong.rpx");
    EXPECT_FALSE(reloaded.gamePreviews());
}

TEST(AppPreferencesTest, FrameRateLimitsBelongToOneGame)
{
    QSettings().clear();
    const QString game = "/games/The Game [Update] [0005000e]/code/U-King.rpx", other = "/games/other.rpx";
    AppPreferences preferences;
    EXPECT_EQ(preferences.frameRateLimit(game), 0);
    preferences.cycleFrameRateLimit(game);
    EXPECT_EQ(AppPreferences().frameRateLimit(game), 30);
    EXPECT_EQ(preferences.frameRateLimit(other), 0);
    preferences.cycleFrameRateLimit(game);
    EXPECT_EQ(AppPreferences().frameRateLimit(game), 60);
    preferences.cycleFrameRateLimit(game);
    EXPECT_EQ(preferences.frameRateLimit(game), 0);
    EXPECT_TRUE(preferences.frameRateLimits().isEmpty());
    preferences.cycleFrameRateLimit({}); // no game selected
    EXPECT_TRUE(preferences.frameRateLimits().isEmpty());
    QSettings().setValue("display/frameRateLimits", QVariantMap{{game, 7}}); // edited by hand
    EXPECT_EQ(preferences.frameRateLimit(game), 0);
}

TEST(AppPreferencesTest, ThemeDefaultsToLightBlue)
{
    QSettings().clear();
    const AppPreferences preferences;
    EXPECT_EQ(preferences.themeMode(), "light");
    EXPECT_EQ(preferences.accentColor(), "blue");
}

TEST(AppPreferencesTest, KeepsTheChosenTheme)
{
    QSettings().clear();
    {
        AppPreferences preferences;
        preferences.setThemeMode("dark");
        preferences.setAccentColor("green");
    }
    const AppPreferences reloaded;
    EXPECT_EQ(reloaded.themeMode(), "dark");
    EXPECT_EQ(reloaded.accentColor(), "green");
}

TEST(AppPreferencesTest, AcceptsEveryAccent)
{
    AppPreferences preferences;
    for (const auto *color : {"blue", "teal", "green", "amber", "orange", "red", "pink", "purple"}) {
        preferences.setAccentColor(color);
        EXPECT_EQ(preferences.accentColor(), color);
    }
}

TEST(AppPreferencesTest, IgnoresUnknownThemes)
{
    QSettings().clear();
    AppPreferences preferences;
    preferences.setThemeMode("sepia");
    preferences.setAccentColor("chartreuse");
    EXPECT_EQ(preferences.themeMode(), "light");
    EXPECT_EQ(preferences.accentColor(), "blue");

    QSettings().setValue("appearance/accent", "chartreuse");
    EXPECT_EQ(preferences.accentColor(), "blue");
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir settings;
    QCoreApplication::setOrganizationName("WEMU-tests");
    QCoreApplication::setApplicationName("preferences");
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings.path());
    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
