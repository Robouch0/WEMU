#pragma once
#include <QVector>
#include <QMap>
#include <QTimer>
#include <functional>
#include "ControllerMapping.hpp"
#include "IInputDevice.hpp"
#include "PlayerSeats.hpp"

class InputManager final : public QObject {
    Q_OBJECT

    public:
        explicit InputManager(QObject *parent = nullptr);

        void addDevice(IInputDevice *device);
        void removeDevice(const QString &deviceName);
        [[nodiscard]] IInputDevice* getDevice(const QString &deviceName) const;

        Q_INVOKABLE [[nodiscard]] bool isButtonPressed(const QString &buttonName) const;
        Q_INVOKABLE [[nodiscard]] bool isButtonReleased(const QString &buttonName) const;
        Q_INVOKABLE [[nodiscard]] QStringList connectedDevices() const;
        // Hardware names of the connected controllers, for showing to the player.
        Q_INVOKABLE [[nodiscard]] QStringList controllerNames() const;
        Q_INVOKABLE [[nodiscard]] float getAxis(const QString &axisName) const;
        // Every connected controller (not the keyboard) as GamePad input, through a profile's bindings.
        [[nodiscard]] ControllerMapping::State controllerState(const QMap<QString, QString> &bindings) const;
        // The same, for the controllers `include` accepts by device name.
        [[nodiscard]] ControllerMapping::State controllerState(const QMap<QString, QString> &bindings,
                                                               const std::function<bool(const QString &)> &include) const;
        // Connected controllers in connection order, as PlayerSeats identifies them.
        [[nodiscard]] QVector<PlayerSeats::Controller> controllers() const;

    public slots:
        void stopPolling() { m_updateTimer.stop(); }

    signals:
        void inputUpdated();
        void devicesChanged();
        void axisChanged(QString axisName, float value, QString deviceName);
        void buttonChanged(QString buttonName, bool pressed, QString deviceName);

    private slots:
        void updateAll();
        void pollSDLEvents();

    private:
        QVector<IInputDevice*> m_devices;
        QTimer m_updateTimer;
};
