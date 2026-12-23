#include "SessionProbe.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QTextStream>
#include <QTimer>
#include <QQuickWindow>
#include <QSettings>
#include <memory>

#include "EmulatorLauncher.hpp"
#include "GameView.hpp"

namespace {
    // Empty without a probe.
    QJsonObject probeConfig()
    {
        const auto path = qEnvironmentVariable("QT_WEMU_SESSION_PROBE");
        if (path.isEmpty())
            return {};
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            qFatal("Cannot open desktop session probe configuration");
        return QJsonDocument::fromJson(file.readAll()).object();
    }
} // namespace

void useSessionProbeSettings()
{
    const auto directory = probeConfig()["settings"].toString();
    if (directory.isEmpty())
        return;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory);
}

void installSessionProbe(QCoreApplication &application, EmulatorLauncher &launcher, GameView &view)
{
    const auto config = probeConfig();
    if (config.isEmpty())
        return;
    const auto rpx = config["rpx"].toString();
    const auto output = config["output"].toString();
    const auto limit = config["frames"].toInt(4200), measureFrom = config["measureFrom"].toInt(3200);
    const auto captureEvery = config["captureEvery"].toInt(0);
    QFile script(config["script"].toString());
    if (!QFileInfo(rpx).isFile() || output.isEmpty() || limit <= measureFrom || measureFrom < 1 || !script.open(QIODevice::ReadOnly) ||
        !QDir().mkpath(output))
        qFatal("Invalid desktop session probe configuration");
    struct Probe {
            QJsonArray events;
            qsizetype next{};
            QElapsedTimer clock;
            QFile csv, shown;
            QMap<quint64, double> received;
            double first{}, last{};
            quint64 newest{}; // last frame received
            unsigned measured{};
            bool stopping{};
    };
    auto probe = std::make_shared<Probe>();
    probe->events = QJsonDocument::fromJson(script.readAll()).array();
    if (probe->events.isEmpty())
        qFatal("Empty desktop session input script");
    probe->csv.setFileName(output + "/frames.csv");
    if (!probe->csv.open(QIODevice::WriteOnly))
        qFatal("Cannot open desktop frame measurements");
    probe->csv.write("sequence,received_seconds,presented_seconds,ack_ms,reported_fps\n");
    // When each image reached the window: more of them than frames when some are generated.
    probe->shown.setFileName(output + "/shown.csv");
    if (!probe->shown.open(QIODevice::WriteOnly))
        qFatal("Cannot open desktop image measurements");
    probe->shown.write("frame,shown_seconds\n");
    QObject::connect(&view, &GameView::imageShown, &application, [probe] {
        probe->shown.write(QByteArray::number(probe->newest) + ',' +
                           QByteArray::number(double(probe->clock.nsecsElapsed()) / 1e9, 'f', 6) + '\n');
    });
    probe->clock.start();
    const auto setInput = [&launcher](const QJsonObject &event) {
        const auto left = event["left_stick"].toArray(), right = event["right_stick"].toArray();
        Core::Gfx::GamepadState pad;
        pad.leftStick = {float(left[0].toDouble()), float(left[1].toDouble())};
        pad.rightStick = {float(right[0].toDouble()), float(right[1].toDouble())};
        pad.touched = event["touched"].toBool();
        pad.touchX = event["touch_x"].toInt();
        pad.touchY = event["touch_y"].toInt();
        launcher.setScriptedInput(event["buttons"].toInt(), pad);
    };
    if (probe->events[0].toObject().contains("seconds")) {
        for (const auto &entry: probe->events) {
            const auto event = entry.toObject();
            QTimer::singleShot(300 + int(event["seconds"].toDouble() * 1000), &application, [setInput, event] { setInput(event); });
        }
        probe->next = probe->events.size();
    }
    QObject::connect(&launcher, &EmulatorLauncher::frameReady, &application,
                     [probe, &launcher, output, measureFrom, limit, captureEvery](const QImage &image, quint64 sequence) {
                         if (!sequence)
                             return;
                         const auto now = double(probe->clock.nsecsElapsed()) / 1e9;
                         probe->received.insert(sequence, now);
                         probe->newest = sequence;
                         while (probe->next < probe->events.size() && quint64(probe->events[probe->next].toObject()["frame"].toInt()) <= sequence) {
                             const auto event = probe->events[probe->next++].toObject();
                             const auto left = event["left_stick"].toArray(), right = event["right_stick"].toArray();
                             Core::Gfx::GamepadState pad;
                             pad.leftStick = {float(left[0].toDouble()), float(left[1].toDouble())};
                             pad.rightStick = {float(right[0].toDouble()), float(right[1].toDouble())};
                             launcher.setScriptedInput(event["buttons"].toInt(), pad);
                         }
                         if ((captureEvery > 0 && sequence % captureEvery == 0) || sequence == 2600 || sequence == 2700 || sequence == 2800 || (sequence >= 3000 && sequence % 300 == 0))
                             image.save(output + QString("/frame_%1.ppm").arg(sequence, 5, 10, QChar('0')), "PPM");
                         if (sequence >= quint64(measureFrom) && sequence <= quint64(limit)) {
                             if (!probe->measured)
                                 probe->first = now;
                             probe->last = now;
                             ++probe->measured;
                         }
                         if (sequence % 100 == 0)
                             qInfo("[DESKTOP_PROBE] frame=%llu seconds=%.3f fps=%.2f", static_cast<unsigned long long>(sequence), now,
                                   launcher.presentFps());
                     });
    QObject::connect(&view, &GameView::framePresented, &application, [probe, &launcher, &view, limit, output, captureEvery](quint64 sequence) {
        if (captureEvery > 0 && sequence % captureEvery == 0 && view.window())
            view.window()->grabWindow().save(output + QString("/desktop_%1.png").arg(sequence, 5, 10, QChar('0')));
        const auto now = double(probe->clock.nsecsElapsed()) / 1e9;
        if (auto it = probe->received.find(sequence); it != probe->received.end()) {
            QTextStream row(&probe->csv);
            row.setRealNumberPrecision(12);
            row << sequence << ',' << *it << ',' << now << ',' << (now - *it) * 1000 << ',' << launcher.presentFps() << '\n';
            probe->received.erase(it);
        }
        if (sequence >= quint64(limit) && !probe->stopping) {
            probe->stopping = true;
            probe->csv.flush();
            probe->shown.flush();
            const QJsonObject summary{{"frames", qint64(sequence)},
                                      {"measured_frames", int(probe->measured)},
                                      {"fps", (probe->measured - 1) / (probe->last - probe->first)},
                                      {"core_log", launcher.logPath()},
                                      {"full_desktop", true}};
            QFile file(output + "/summary.json");
            if (file.open(QIODevice::WriteOnly))
                file.write(QJsonDocument(summary).toJson());
            qInfo() << "[DESKTOP_PROBE]" << summary;
            launcher.stop();
        }
    });
    QObject::connect(&launcher, &EmulatorLauncher::runningChanged, &application, [probe, &launcher, &application] {
        if (probe->stopping && !launcher.running())
            application.quit();
    });
    QObject::connect(&launcher, &EmulatorLauncher::errorChanged, &application, [&launcher, &application] {
        if (!launcher.error().isEmpty()) {
            qWarning() << "[DESKTOP_PROBE]" << launcher.error();
            launcher.stop();
            application.exit(2);
        }
    });
    QTimer::singleShot(400000, &application, [&launcher, &application] {
        launcher.stop();
        application.exit(2);
    });
    // An update's executable runs with the content of its base game.
    const auto content = config["content"].toString(QFileInfo(rpx).absoluteDir().absoluteFilePath("../content"));
    QTimer::singleShot(300, &application, [&launcher, rpx, content] {
        launcher.launch(rpx, "Desktop probe", content);
    });
}
