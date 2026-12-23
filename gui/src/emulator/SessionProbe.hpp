#pragma once

class QCoreApplication;
class EmulatorLauncher;
class GameView;

// Optional full-desktop measurement driven by QT_WEMU_SESSION_PROBE=<JSON
// file>.
void installSessionProbe(QCoreApplication &application, EmulatorLauncher &launcher, GameView &view);
// Gives that measurement its own settings folder ("settings" in the JSON file), so that it neither
// reads nor changes the player's. Call it before the first QSettings.
void useSessionProbeSettings();
