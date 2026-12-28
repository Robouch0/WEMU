#pragma once

#include <QProcessEnvironment>
#include <QString>
#include <QDir>
#include <QFileInfo>

// Whether the core compiles pipelines with Metal 4: always on Apple silicon, unless WEMU_METAL4_PIPELINES=0.
// The preparation of the shaders and the game must agree. The core does without it before macOS 26.
inline bool metal4Pipelines(const QProcessEnvironment &environment)
{
#if defined(__APPLE__) && defined(__aarch64__)
    return environment.value("WEMU_METAL4_PIPELINES") != "0";
#else
    return environment.value("WEMU_METAL4_PIPELINES") == "1";
#endif
}

inline QProcessEnvironment desktopLaunchEnvironment(QProcessEnvironment environment, const QString &contentPath,
                                                    const QString &sharedFont, bool nativeCpu = false,
                                                    const QString &nativeCache = {}, unsigned language = 1,
                                                    unsigned region = 4, unsigned titleRegion = 4, bool x64Cpu = false)
{
    // Keep host display/audio configuration, but never inherit emulation experiments.
    // Four exceptions: WEMU_UNTHROTTLED=1 (no 60 Hz pacing, for measurements), which the window
    // reads too, so both sides agree; WEMU_PARALLEL_CORES, to compare both ways to run the cores;
    // WEMU_PARALLEL_REPLAY=1, to try the parallel replay; and WEMU_METAL4_PIPELINES, to compare
    // both ways to compile pipelines.
    const bool unthrottled = environment.value("WEMU_UNTHROTTLED") == "1";
    const auto parallelCores = environment.value("WEMU_PARALLEL_CORES");
    const bool parallelReplay = environment.value("WEMU_PARALLEL_REPLAY") == "1";
    const bool metal4 = metal4Pipelines(environment);
    for (const auto &key : environment.keys())
        if (key.startsWith("WEMU_")) environment.remove(key);
    if (unthrottled) environment.insert("WEMU_UNTHROTTLED", "1");
    if (parallelReplay) environment.insert("WEMU_PARALLEL_REPLAY", "1");
    if (metal4) environment.insert("WEMU_METAL4_PIPELINES", "1");
    environment.insert("WEMU_FRAME_CLOCK", "1");
    // Captured-command hashes do not cover live texture/vertex bytes. Replay
    // every frame and let the GPU caches reuse verified resources instead.
    environment.insert("WEMU_NO_FRAMESKIP", "1");
    environment.insert("WEMU_CONTENT_LAYER", contentPath);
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
            // The core's chained block recompiler for this host.
#if defined(__APPLE__) && defined(__aarch64__)
            environment.insert("WEMU_ARM64_JIT", "1");
            // One host thread per emulated core, unless asked otherwise.
            if (parallelCores != "0") environment.insert("WEMU_PARALLEL_CORES", "1");
#else
            environment.insert("WEMU_X64_JIT", "1");
            // Not tried on this host yet: only on request.
            if (parallelCores == "1") environment.insert("WEMU_PARALLEL_CORES", "1");
#endif
        } else {
            environment.insert("WEMU_NATIVE_CPU", "1");
            if (!nativeCache.isEmpty()) environment.insert("WEMU_NATIVE_CACHE_DIR", nativeCache);
        }
    }
    if (environment.value("QT_WEMU_INPUT_TRACE") == "1") environment.insert("WEMU_VPAD_TRACE", "1");
    return environment;
}
