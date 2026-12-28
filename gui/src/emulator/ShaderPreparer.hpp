#pragma once
#include <QHash>
#include <QObject>
#include <QProcess>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

class EmulatorLauncher;
class TitleScanner;

// Compiles the shaders of a game before it is played: those its sessions used, then those found in
// its files. In a core process of its own
// (see ShaderPreparation in the core). One game at a time, and never while one is being played.
class ShaderPreparer : public QObject {
        Q_OBJECT
        // Changes with any state or progress, for QML bindings to re-read.
        Q_PROPERTY(int revision READ revision NOTIFY changed)
        // Program of the game being prepared, empty when there is none.
        Q_PROPERTY(QString current READ current NOTIFY changed)
        Q_PROPERTY(int done READ done NOTIFY changed)
        // 0 while the game's files are being read.
        Q_PROPERTY(int total READ total NOTIFY changed)
        Q_PROPERTY(bool stopping READ stopping NOTIFY changed)

    public:
        ShaderPreparer(TitleScanner &library, EmulatorLauncher &game, QObject *parent = nullptr);
        ~ShaderPreparer() override;

        [[nodiscard]] int revision() const { return m_revision; }
        [[nodiscard]] QString current() const { return m_current; }
        [[nodiscard]] bool running() const { return !m_current.isEmpty(); }
        [[nodiscard]] int done() const { return m_done; }
        [[nodiscard]] int total() const { return m_total; }
        [[nodiscard]] bool stopping() const { return m_stopping; }

        // kind ("never", "partial", "ready", "outdated", or "" until it is known), known, prepared,
        // failed, and error: the last preparation of this game ended badly.
        Q_INVOKABLE [[nodiscard]] QVariantMap state(const QString &rpxPath) const;
        Q_INVOKABLE void start(const QString &rpxPath);
        // What is already compiled is kept, and the next preparation goes through it quickly.
        Q_INVOKABLE void stop();
        // Reads every game's state again, a moment later.
        void refresh();

        struct State {
                QString kind;
                int known{}, prepared{}, failed{};
                bool error{};
        };
        // One line of the core's answer to --shader-states; an empty kind when it is not one.
        static State parseState(const QByteArray &line);
        // Reads a "progress <done> <total>" line.
        static bool parseProgress(const QByteArray &line, int &done, int &total);

    signals:
        void changed();
        void runningChanged(bool running);

    private:
        void askStates();
        void readProgress();
        void ended(bool failed);
        void touch();

        TitleScanner &m_library;
        EmulatorLauncher &m_game;
        QProcess m_process, m_query;
        QTimer m_refresh, m_kill;
        QStringList m_asked;
        QHash<QString, State> m_states; // by program path
        QString m_current;
        int m_done = 0, m_total = 0, m_revision = 0;
        int m_crashedAt = 0; // m_done when the core last crashed during this preparation
        bool m_stopping = false;
};
