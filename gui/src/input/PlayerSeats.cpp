#include "PlayerSeats.hpp"

#include <QSettings>
#include <algorithm>
#include <QVariantMap>

namespace {
    constexpr int kPinned = 0x100;
}

PlayerSeats::PlayerSeats(QObject *parent) : QObject(parent) { load(); }

void PlayerSeats::load()
{
    QSettings settings;
    m_autoSeat = settings.value("players/autoSeat", true).toBool();
    const auto remembered = settings.value("players/seats").toMap();
    for (auto it = remembered.begin(); it != remembered.end(); ++it)
        m_remembered.insert(it.key(), it.value().toInt());
}

void PlayerSeats::save() const
{
    QVariantMap remembered;
    for (auto it = m_remembered.begin(); it != m_remembered.end(); ++it)
        remembered.insert(it.key(), it.value());
    QSettings settings;
    settings.setValue("players/autoSeat", m_autoSeat);
    settings.setValue("players/seats", remembered);
}

void PlayerSeats::setAutoSeat(bool enabled)
{
    if (enabled == m_autoSeat)
        return;
    m_autoSeat = enabled;
    // Turning it on seats everyone still waiting.
    if (enabled)
        for (auto &device: m_devices)
            if (!device.seat)
                if (const int seat = openSeat())
                    place(device, seat, false);
    save();
    emit changed();
}

PlayerSeats::Device *PlayerSeats::find(const QString &id)
{
    for (auto &device: m_devices)
        if (device.id == id)
            return &device;
    return nullptr;
}

const PlayerSeats::Device *PlayerSeats::find(const QString &id) const { return const_cast<PlayerSeats *>(this)->find(id); }

bool PlayerSeats::seatTaken(int seat) const
{
    for (const auto &device: m_devices)
        if (device.seat == seat)
            return true;
    return false;
}

int PlayerSeats::openSeat() const
{
    // Player 1 goes to a controller only while no phone holds the GamePad.
    for (int seat = m_phone ? 2 : 1; seat <= kSeats; ++seat)
        if (!seatTaken(seat))
            return seat;
    return 0;
}

void PlayerSeats::remember(const Device &device)
{
    m_remembered.insert(device.key, device.seat | (device.pinned ? kPinned : 0));
}

void PlayerSeats::place(Device &device, int seat, bool pinned)
{
    device.seat = seat;
    device.pinned = seat == 1 && pinned;
    remember(device);
}

int PlayerSeats::seatOf(const QString &id) const
{
    const auto *device = find(id);
    return device ? device->seat : 0;
}

QString PlayerSeats::controllerAt(int seat) const
{
    for (const auto &device: m_devices)
        if (device.seat == seat && seat)
            return device.id;
    return {};
}

bool PlayerSeats::join(const QString &id)
{
    auto *device = find(id);
    if (!device || device->seat)
        return false;
    const int seat = openSeat();
    if (!seat)
        return false;
    place(*device, seat, false);
    save();
    emit announced(tr("%1 joined as Player %2").arg(device->name).arg(seat));
    emit changed();
    return true;
}

void PlayerSeats::assign(const QString &id, int seat)
{
    auto *device = find(id);
    if (!device || seat < 0 || seat > kSeats || device->seat == seat)
        return;
    const int previous = device->seat;
    if (seat)
        for (auto &other: m_devices)
            if (other.seat == seat && other.id != id) {
                place(other, previous, false);
                break;
            }
    // Chosen by hand: player 1 then stays shared with a phone that arrives later.
    place(*device, seat, true);
    save();
    emit announced(seat ? tr("%1 is now Player %2").arg(device->name).arg(seat) : tr("%1 left Player %2").arg(device->name).arg(previous));
    emit changed();
}

void PlayerSeats::syncControllers(const QVector<Controller> &connected)
{
    bool any = false;
    for (auto it = m_devices.begin(); it != m_devices.end();) {
        const bool present = std::any_of(connected.begin(), connected.end(), [&](const auto &controller) { return controller.id == it->id; });
        if (present) {
            ++it;
            continue;
        }
        if (it->seat)
            emit announced(tr("Player %1 disconnected").arg(it->seat));
        it = m_devices.erase(it);
        any = true;
    }
    for (const auto &controller: connected) {
        if (find(controller.id))
            continue;
        Device device{controller.id, controller.key, controller.name};
        // A returning controller takes its old seat back when it is still open.
        if (const auto remembered = m_remembered.find(controller.key); remembered != m_remembered.end()) {
            const int seat = remembered.value() & 0xFF;
            const bool pinned = remembered.value() & kPinned;
            if (seat && !seatTaken(seat) && (seat != 1 || !m_phone || pinned)) {
                device.seat = seat;
                device.pinned = pinned;
            }
        }
        if (!device.seat && m_autoSeat)
            device.seat = openSeat();
        m_devices.push_back(device);
        if (device.seat) {
            remember(device);
            emit announced(tr("%1 joined as Player %2").arg(device.name).arg(device.seat));
        }
        any = true;
    }
    if (any) {
        save();
        emit changed();
    }
}

void PlayerSeats::setPhone(bool connected, const QString &name)
{
    if (connected == m_phone && name == m_phoneName)
        return;
    const bool arrived = connected && !m_phone;
    m_phone = connected;
    m_phoneName = name;
    // The phone is the GamePad: outside a game, a controller seated there automatically
    // moves to the next open seat. One placed there by hand stays and shares player 1.
    if (arrived && !m_inGame)
        for (auto &device: m_devices)
            if (device.seat == 1 && !device.pinned) {
                if (const int seat = openSeat()) {
                    place(device, seat, false);
                    save();
                    emit announced(tr("%1 is now Player %2").arg(device.name).arg(seat));
                }
                break;
            }
    emit changed();
}

QVariantList PlayerSeats::seats() const
{
    QVariantList seats;
    for (int seat = 1; seat <= kSeats; ++seat) {
        QVariantMap entry{{"number", seat}, {"controllerId", QString()}, {"controllerName", QString()}};
        for (const auto &device: m_devices)
            if (device.seat == seat) {
                entry["controllerId"] = device.id;
                entry["controllerName"] = device.name;
            }
        if (seat == 1) {
            entry["phone"] = m_phone;
            entry["phoneName"] = m_phoneName;
        }
        seats.append(entry);
    }
    return seats;
}

QVariantList PlayerSeats::devices() const
{
    QVariantList devices;
    if (m_phone)
        devices.append(QVariantMap{{"id", "phone"}, {"name", m_phoneName}, {"kind", "phone"}, {"seat", 1}});
    for (const auto &device: m_devices)
        devices.append(QVariantMap{{"id", device.id}, {"name", device.name}, {"kind", "controller"}, {"seat", device.seat}});
    devices.append(QVariantMap{{"id", "keyboard"}, {"name", tr("Keyboard")}, {"kind", "keyboard"}, {"seat", 1}});
    return devices;
}
