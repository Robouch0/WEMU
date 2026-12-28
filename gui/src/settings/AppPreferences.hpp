#pragma once
#include <QObject>
#include <QString>
#include <QVariantMap>

// Saved preferences for WEMU itself rather than for an emulated console.
class AppPreferences : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool fullscreen READ fullscreen WRITE setFullscreen NOTIFY changed)
    Q_PROPERTY(bool showFps READ showFps WRITE setShowFps NOTIFY changed)
    Q_PROPERTY(bool verticalSync READ verticalSync WRITE setVerticalSync NOTIFY changed)
    Q_PROPERTY(bool upscaling READ upscaling WRITE setUpscaling NOTIFY changed)
    Q_PROPERTY(bool frameGeneration READ frameGeneration WRITE setFrameGeneration NOTIFY changed)
    // Frame rate limit chosen for a game, by program path. Games without one are absent.
    Q_PROPERTY(QVariantMap frameRateLimits READ frameRateLimits NOTIFY changed)
    Q_PROPERTY(QString themeMode READ themeMode WRITE setThemeMode NOTIFY changed)
    Q_PROPERTY(QString accentColor READ accentColor WRITE setAccentColor NOTIFY changed)
    Q_PROPERTY(bool rememberLastGame READ rememberLastGame WRITE setRememberLastGame NOTIFY changed)
    Q_PROPERTY(QString lastGame READ lastGame WRITE setLastGame NOTIFY changed)
    Q_PROPERTY(bool gamePreviews READ gamePreviews WRITE setGamePreviews NOTIFY changed)

public:
    using QObject::QObject;

    [[nodiscard]] bool fullscreen() const;
    void setFullscreen(bool fullscreen);
    [[nodiscard]] bool showFps() const;
    void setShowFps(bool show);
    [[nodiscard]] bool verticalSync() const;
    void setVerticalSync(bool enabled);
    // Enlarge the game image with the platform's upscaler (see FrameUpscaler).
    [[nodiscard]] bool upscaling() const;
    void setUpscaling(bool enabled);
    [[nodiscard]] bool frameGeneration() const;
    void setFrameGeneration(bool enabled);
    [[nodiscard]] QVariantMap frameRateLimits() const;
    // FPS, or 0 for a game that keeps its own rate.
    [[nodiscard]] int frameRateLimit(const QString &rpxPath) const;
    // None, 30, 60, then none again.
    Q_INVOKABLE void cycleFrameRateLimit(const QString &rpxPath);
    [[nodiscard]] QString themeMode() const;
    void setThemeMode(const QString &mode);
    [[nodiscard]] QString accentColor() const;
    void setAccentColor(const QString &color);
    [[nodiscard]] bool rememberLastGame() const;
    void setRememberLastGame(bool remember);
    [[nodiscard]] QString lastGame() const;
    void setLastGame(const QString &rpxPath);
    [[nodiscard]] bool gamePreviews() const;
    void setGamePreviews(bool enabled);

signals:
    void changed();
};
