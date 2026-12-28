#pragma once
#include <QImage>
#include <QLocalServer>
#include <QLocalSocket>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <QTimer>
#include <deque>

#include "frontend/SharedFrameBuffer.hpp"
#include "gfx/HostPresenter.hpp"

class EmulatorLauncher : public QObject {
        Q_OBJECT
        Q_PROPERTY(bool running READ running NOTIFY runningChanged)
        Q_PROPERTY(QString error READ error NOTIFY errorChanged)
        Q_PROPERTY(QString logPath READ logPath NOTIFY logPathChanged)
        Q_PROPERTY(bool connected READ connected NOTIFY sessionChanged)
        Q_PROPERTY(bool hasFrame READ hasFrame NOTIFY sessionChanged)
        Q_PROPERTY(bool paused READ paused NOTIFY sessionChanged)
        Q_PROPERTY(bool pausePending READ pausePending NOTIFY sessionChanged)
        Q_PROPERTY(bool stopping READ stopping NOTIFY sessionChanged)
        Q_PROPERTY(double presentFps READ presentFps NOTIFY statisticsChanged)
        Q_PROPERTY(double movieFps READ movieFps NOTIFY statisticsChanged)
        Q_PROPERTY(QString gameTitle READ gameTitle NOTIFY sessionChanged)
        Q_PROPERTY(QString gameRpxPath READ gameRpxPath NOTIFY sessionChanged)
        Q_PROPERTY(int audioVolume READ audioVolume WRITE setAudioVolume NOTIFY settingsChanged)
        Q_PROPERTY(int systemLanguage READ systemLanguage WRITE setSystemLanguage NOTIFY settingsChanged)
        Q_PROPERTY(int systemRegion READ systemRegion WRITE setSystemRegion NOTIFY settingsChanged)
    public:
        // A background session (game previews) ignores the keyboard, plays no sound and
        // leaves the menu audio alone.
        enum class Mode { Interactive, Background };
        explicit EmulatorLauncher(QObject *parent = nullptr, Mode mode = Mode::Interactive);
        // Lets background work give way to the game and the menus.
        static void lowerPriority(QProcess &process);
        // The core program, or an empty string when there is none.
        static QString coreBinary();
        ~EmulatorLauncher() override;
        bool running() const { return m_process.state() != QProcess::NotRunning; }
        QString error() const { return m_error; }
        QString logPath() const { return m_logPath; }
        bool connected() const { return m_connected; }
        bool hasFrame() const { return m_hasFrame; }
        bool paused() const { return m_paused; }
        bool pausePending() const { return m_pausePending; }
        bool stopping() const { return m_stopping; }
        double presentFps() const { return m_presentFps; }
        double movieFps() const { return m_movieFps; }
        QString gameTitle() const { return m_title; }
        QString gameRpxPath() const { return m_rpxPath; }
        // Vertical blanks (60 Hz) the guest shows the frame last sent by frameReady for.
        quint32 frameSwapInterval() const { return m_swapInterval; }
        int audioVolume() const;
        void setAudioVolume(int value);
        int systemLanguage() const;
        int systemRegion() const;
        void setSystemLanguage(int value);
        void setSystemRegion(int value);
        Q_INVOKABLE void launch(const QString &rpxPath, const QString &title, const QString &contentPath);
        Q_INVOKABLE void stop();
        Q_INVOKABLE void openLog();
        Q_INVOKABLE void togglePause();
        Q_INVOKABLE void resume();
        void acknowledgeFrame(quint64 sequence);
        // Remote GamePad (phone): its buttons merge with the keyboard's; analog state is forwarded
        // as-is. setDrcStreaming asks the core for GamePad-screen frames (drcFrameReady).
        void setRemoteButtons(quint32 buttons);
        void setRemoteGamepad(const Core::Gfx::GamepadState &state);
        // Deliver scripted frame-boundary input before presentation acknowledgement.
        void setScriptedInput(quint32 buttons, const Core::Gfx::GamepadState &state);
        void setDrcStreaming(bool enabled);
        // Whether the game runs at the rate it is made for, or as fast as it can.
        void setFrameLimit(bool enabled);
        // The player's own limit for this game: 60 Hz refreshes a frame lasts at least, 0 for none.
        void setMinimumSwapInterval(quint32 refreshes);
        // Host controllers, already mapped to VPAD bits and sticks by the active input profile: merged
        // with the keyboard and the phone. Buttons held when launching or pausing wait for a release.
        void setControllerInput(quint32 buttons, const std::array<float, 2> &leftStick, const std::array<float, 2> &rightStick);
        // Players 2 to 5 (Pro Controllers), VPAD bits like the GamePad. Seated channels stay
        // connected while paused; their input waits, like the GamePad's, for held buttons to rise.
        using PlayerControllers = std::array<Core::Gfx::ControllerState, Core::Gfx::maxControllers>;
        void setPlayerControllers(const PlayerControllers &controllers);
    signals:
        void runningChanged();
        void stateChanged(bool running);
        void errorChanged();
        void logPathChanged();
        void sessionChanged();
        void statisticsChanged();
        void settingsChanged();
        void frameReady(const QImage &image, quint64 sequence);
        void drcFrameReady(const QImage &image);

    protected:
        bool eventFilter(QObject *object, QEvent *event) override;

    private:
        void readChannel();
        void sendCommand(quint32 action, quint32 value = 0);
        void clearChannel();
        void sendButtons();
        void sendGamepad();
        void sendPlayers();
        void dispatchFrame();
        int sessionVolume() const { return m_mode == Mode::Background ? 0 : audioVolume(); }
        Mode m_mode;
        QProcess m_process;
        QTimer m_stopTimer;
        QString m_error, m_logPath;
        bool m_stopping = false;
        QLocalServer m_server;
        QLocalSocket *m_socket{};
        QByteArray m_incoming;
#ifdef __APPLE__
        WemuSession::SharedFrameReader m_sharedFrames; // TV frames from the core, see SharedFrameBuffer.hpp
#endif
        bool m_connected{}, m_hasFrame{}, m_paused{}, m_pausePending{};
        double m_presentFps{-1}, m_movieFps{-1};
        quint64 m_awaitingFrame{}, m_lastFrame{};
        quint32 m_swapInterval{1};
        struct PendingFrame {
                QImage image;
                quint64 sequence{};
                double presentFps{}, movieFps{};
                quint32 swapInterval{1};
        };
        std::deque<PendingFrame> m_frames;
        quint32 m_buttons{}, m_remoteButtons{}, m_controllerButtons{}, m_suppressedControllerButtons{};
        Core::Gfx::GamepadState m_remoteGamepad;
        std::array<float, 2> m_controllerLeftStick{}, m_controllerRightStick{};
        std::array<float, 2> m_keyboardLeftStick{};
        PlayerControllers m_players{}, m_sentPlayers{};
        std::array<quint32, Core::Gfx::maxControllers> m_suppressedPlayerButtons{};
        bool m_gamepadDirty{}, m_drcStreaming{}, m_frameLimit{true};
        quint32 m_minimumSwapInterval{};
        QTimer m_gamepadTimer;
        QSet<int> m_heldKeys, m_suppressedKeys;
        QString m_title, m_rpxPath;
        void setError(const QString &error);
};
