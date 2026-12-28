#include "AppPreferences.hpp"
#include <QSettings>
#include <QStringList>

namespace {
const QStringList accentColors{"blue", "teal", "green", "amber", "orange", "red", "pink", "purple"};
}

bool AppPreferences::fullscreen() const { return QSettings().value("display/fullscreen", false).toBool(); }

void AppPreferences::setFullscreen(bool fullscreen)
{
    QSettings().setValue("display/fullscreen", fullscreen);
    emit changed();
}

bool AppPreferences::showFps() const { return QSettings().value("display/showFps", false).toBool(); }

void AppPreferences::setShowFps(bool show)
{
    QSettings().setValue("display/showFps", show);
    emit changed();
}

bool AppPreferences::verticalSync() const { return QSettings().value("display/verticalSync", true).toBool(); }

void AppPreferences::setVerticalSync(bool enabled)
{
    QSettings().setValue("display/verticalSync", enabled);
    emit changed();
}

bool AppPreferences::upscaling() const { return QSettings().value("display/upscaling", false).toBool(); }

void AppPreferences::setUpscaling(bool enabled)
{
    QSettings().setValue("display/upscaling", enabled);
    emit changed();
}

bool AppPreferences::frameGeneration() const { return QSettings().value("display/frameGeneration", false).toBool(); }

void AppPreferences::setFrameGeneration(bool enabled)
{
    QSettings().setValue("display/frameGeneration", enabled);
    emit changed();
}

QVariantMap AppPreferences::frameRateLimits() const { return QSettings().value("display/frameRateLimits").toMap(); }

int AppPreferences::frameRateLimit(const QString &rpxPath) const
{
    const int limit = frameRateLimits().value(rpxPath).toInt();
    return limit == 30 || limit == 60 ? limit : 0;
}

void AppPreferences::cycleFrameRateLimit(const QString &rpxPath)
{
    if (rpxPath.isEmpty())
        return;
    auto limits = frameRateLimits();
    switch (frameRateLimit(rpxPath)) {
        case 0: limits.insert(rpxPath, 30); break;
        case 30: limits.insert(rpxPath, 60); break;
        default: limits.remove(rpxPath); break;
    }
    QSettings().setValue("display/frameRateLimits", limits);
    emit changed();
}

QString AppPreferences::themeMode() const
{
    const auto mode = QSettings().value("appearance/mode").toString();
    return mode == QLatin1String("dark") ? mode : QStringLiteral("light");
}

void AppPreferences::setThemeMode(const QString &mode)
{
    if (mode != QLatin1String("light") && mode != QLatin1String("dark")) return;
    QSettings().setValue("appearance/mode", mode);
    emit changed();
}

QString AppPreferences::accentColor() const
{
    const auto color = QSettings().value("appearance/accent").toString();
    return accentColors.contains(color) ? color : QStringLiteral("blue");
}

void AppPreferences::setAccentColor(const QString &color)
{
    if (!accentColors.contains(color)) return;
    QSettings().setValue("appearance/accent", color);
    emit changed();
}

bool AppPreferences::rememberLastGame() const { return QSettings().value("library/rememberLastGame", true).toBool(); }

void AppPreferences::setRememberLastGame(bool remember)
{
    QSettings().setValue("library/rememberLastGame", remember);
    emit changed();
}

QString AppPreferences::lastGame() const { return QSettings().value("library/lastGame").toString(); }

void AppPreferences::setLastGame(const QString &rpxPath)
{
    QSettings().setValue("library/lastGame", rpxPath);
    emit changed();
}

bool AppPreferences::gamePreviews() const { return QSettings().value("library/gamePreviews", true).toBool(); }

void AppPreferences::setGamePreviews(bool enabled)
{
    QSettings().setValue("library/gamePreviews", enabled);
    emit changed();
}
