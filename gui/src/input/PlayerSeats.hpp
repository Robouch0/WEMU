#pragma once
#include <QHash>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVector>

// Who plays which Wii U player. Player 1 holds the GamePad (the phone app, the keyboard and at
// most one controller share it); players 2 to 5 are Pro Controllers. Seats are sticky: a
// controller keeps its seat until it leaves or is moved, a disconnected one gets it back when it
// returns, and remaining players never shift. Choices are kept between launches.
class PlayerSeats final : public QObject {
        Q_OBJECT
        Q_PROPERTY(QVariantList seats READ seats NOTIFY changed)
        Q_PROPERTY(QVariantList devices READ devices NOTIFY changed)
        Q_PROPERTY(bool autoSeat READ autoSeat WRITE setAutoSeat NOTIFY changed)
        Q_PROPERTY(int seatCount READ seatCount CONSTANT)

    public:
        static constexpr int kSeats = 5;
        // A connected controller: `id` names it for this run, `key` across runs (its model GUID,
        // plus an index among identical models).
        struct Controller {
                QString id, key, name;
        };

        explicit PlayerSeats(QObject *parent = nullptr);

        [[nodiscard]] QVariantList seats() const;
        [[nodiscard]] QVariantList devices() const;
        [[nodiscard]] bool autoSeat() const { return m_autoSeat; }
        void setAutoSeat(bool enabled);
        [[nodiscard]] int seatCount() const { return kSeats; }

        // 0 when the controller has no seat: it then drives the menus only.
        Q_INVOKABLE [[nodiscard]] int seatOf(const QString &id) const;
        // The controller in a seat, or an empty string.
        Q_INVOKABLE [[nodiscard]] QString controllerAt(int seat) const;
        // Takes the first open seat; false when every seat is taken.
        Q_INVOKABLE bool join(const QString &id);
        // Moves a controller to a seat, swapping with whoever holds it; 0 leaves.
        Q_INVOKABLE void assign(const QString &id, int seat);
        Q_INVOKABLE void leave(const QString &id) { assign(id, 0); }

        // The controllers connected now, in connection order.
        void syncControllers(const QVector<Controller> &connected);
        void setPhone(bool connected, const QString &name);
        // While a game runs nobody is moved automatically: a phone joining shares player 1.
        void setInGame(bool inGame) { m_inGame = inGame; }

    signals:
        void changed();
        // Something worth a toast: a player joined, moved or dropped.
        void announced(const QString &message);

    private:
        struct Device {
                QString id, key, name;
                int seat{};
                // Placed by hand on player 1: stays there when the phone arrives.
                bool pinned{};
        };
        Device *find(const QString &id);
        const Device *find(const QString &id) const;
        [[nodiscard]] bool seatTaken(int seat) const;
        [[nodiscard]] int openSeat() const;
        void place(Device &device, int seat, bool pinned);
        void remember(const Device &device);
        void save() const;
        void load();

        QVector<Device> m_devices;
        // Seat and pin of every controller ever seen, by key; survives disconnections.
        QHash<QString, int> m_remembered;
        bool m_autoSeat{true}, m_phone{}, m_inGame{};
        QString m_phoneName;
};
