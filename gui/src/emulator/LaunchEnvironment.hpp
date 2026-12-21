#pragma once

#include <QProcessEnvironment>
#include <QString>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QXmlStreamReader>

namespace WemuLibrary {
    inline quint64 titleId(const QDir &root)
    {
        QFile app(root.filePath("code/app.xml"));
        if (!app.open(QIODevice::ReadOnly) || app.size() > 1024 * 1024)
            return 0;
        QXmlStreamReader xml(&app);
        quint64 result{};
        while (!xml.atEnd()) {
            xml.readNext();
            if (xml.isStartElement() && xml.name() == QLatin1String("title_id")) {
                const auto value = xml.readElementText().trimmed();
                if (value.size() != 16 || result)
                    return 0;
                result = value.toULongLong(nullptr, 16);
            }
        }
        return xml.hasError() ? 0 : result;
    }

    // Match installed add-on data by title ID, independently of folder names.
    inline QString addOnContent(const QString &content)
    {
        QDir root(content);
        if (!root.exists() || !root.cdUp())
            return {};
        const auto id = titleId(root);
        if (id >> 32 != 0x00050000 || !root.cdUp())
            return {};
        const auto expected = (quint64{0x0005000c} << 32) | quint32(id);
        for (const auto &name : root.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks)) {
            const QDir candidate(root.filePath(name));
            if (titleId(candidate) == expected && QFileInfo(candidate.filePath("content")).isDir())
                return candidate.filePath("content");
        }
        return {};
    }
} // namespace WemuLibrary

inline QProcessEnvironment desktopLaunchEnvironment(QProcessEnvironment environment, const QString &contentPath,
                                                    const QString &sharedFont, bool nativeCpu = false,
                                                    const QString &nativeCache = {}, unsigned language = 1,
                                                    unsigned region = 4, unsigned titleRegion = 4, bool x64Cpu = false)
{
    // Keep host display/audio configuration, but never inherit emulation experiments.
    for (const auto &key : environment.keys())
        if (key.startsWith("WEMU_")) environment.remove(key);
    environment.insert("WEMU_FRAME_CLOCK", "1");
    // Captured-command hashes do not cover live texture/vertex bytes. Replay
    // every frame and let the GPU caches reuse verified resources instead.
    environment.insert("WEMU_NO_FRAMESKIP", "1");
    environment.insert("WEMU_CONTENT_LAYER", contentPath);
    if (const auto addOn = WemuLibrary::addOnContent(contentPath); !addOn.isEmpty()) {
        environment.insert("WEMU_ADDON_CONTENT", addOn);
        environment.insert("WEMU_ADDON_ID", QString::number(WemuLibrary::titleId(QDir(addOn + "/..")), 16));
    }
    const auto sdRoot = QDir(contentPath).absoluteFilePath("../sdcard");
    if (QFileInfo(sdRoot).isDir())
        environment.insert("WEMU_SD_ROOT", QDir::cleanPath(sdRoot));
    environment.insert("WEMU_SYSTEM_LANGUAGE", QString::number(language));
    environment.insert("WEMU_SYSTEM_REGION", QString::number(region));
    environment.insert("WEMU_TITLE_REGION", QString::number(titleRegion));
    for (const auto *key : {"WEMU_NATIVE_RASTER", "WEMU_NATIVE_DEFER_READBACK", "WEMU_NATIVE_LAZY_READBACK",
                            "WEMU_NATIVE_RESIDENT_TEXTURES", "WEMU_NATIVE_RESIDENT_TARGETS"})
        environment.insert(key, "1");
    if (!sharedFont.isEmpty()) environment.insert("WEMU_SHARED_FONT", sharedFont);
    if (nativeCpu) {
        if (x64Cpu) {
            environment.insert("WEMU_X64_JIT", "1");
        } else {
            environment.insert("WEMU_NATIVE_CPU", "1");
            if (!nativeCache.isEmpty()) environment.insert("WEMU_NATIVE_CACHE_DIR", nativeCache);
        }
    }
    // Let benchmark sessions opt into stage timings while normal launches stay isolated.
    if (!environment.value("QT_WEMU_SESSION_PROBE").isEmpty() && environment.value("QT_WEMU_FRAME_PROFILE") == "1")
        environment.insert("WEMU_FRAME_PROFILE", "1");
    if (!environment.value("QT_WEMU_SESSION_PROBE").isEmpty()) {
        bool ok = false;
        const auto first = environment.value("QT_WEMU_RASTER_PROFILE_FROM").toUInt(&ok);
        if (ok) {
            environment.insert("WEMU_RASTER_PROFILE", "1");
            environment.insert("WEMU_NATIVE_SHADER_AUDIT", "1");
            environment.insert("WEMU_RASTER_PROFILE_FROM", QString::number(first));
        }
    }
    if (environment.value("QT_WEMU_INPUT_TRACE") == "1") environment.insert("WEMU_VPAD_TRACE", "1");
    return environment;
}
