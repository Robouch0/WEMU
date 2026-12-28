import QtQuick
import QtQuick.Layouts
import QtQuick.Controls
import Wemu 1.0
import "../components"
import gui 1.0

Item {
    id: page
    visible: EmulatorLauncher.running
    focus: visible
    property int selection: 0
    property bool confirmingQuit: false
    property bool inDisplaySettings: false
    // The entries of the open menu. `apply` runs on Enter or A; a setting also has a description.
    readonly property var entries: confirmingQuit ? [
        { text: qsTr("Cancel"), apply: () => back() },
        { text: qsTr("Stop and return to library"), apply: () => EmulatorLauncher.stop() }
    ] : inDisplaySettings ? displaySettings.concat([{ text: qsTr("Back"), apply: () => back() }]) : [
        { text: qsTr("Resume"), apply: () => EmulatorLauncher.resume() },
        { text: qsTr("Display settings"), apply: () => { inDisplaySettings = true; selection = 0 } },
        { text: qsTr("Return to library"), apply: () => { confirmingQuit = true; selection = 0 } }
    ]
    readonly property var displaySettings: {
        const settings = [
            {
                text: qsTr("Show FPS: %1").arg(onOff(AppPreferences.showFps)),
                description: qsTr("Shows the frame rate in a corner of the game."),
                apply: () => AppPreferences.showFps = !AppPreferences.showFps
            },
            {
                text: qsTr("Vertical sync: %1").arg(onOff(AppPreferences.verticalSync)),
                description: qsTr("Runs the game at its intended frame rate. Off, the frame rate is unlimited: a game may run faster than it should, and the image may tear."),
                apply: () => AppPreferences.verticalSync = !AppPreferences.verticalSync
            },
            {
                text: qsTr("FPS limit for this game: %1").arg(AppPreferences.frameRateLimits[EmulatorLauncher.gameRpxPath] ?? qsTr("None")),
                description: qsTr("Choose 30 for a game that runs too fast above 30 FPS. The other games keep their own setting."),
                apply: () => AppPreferences.cycleFrameRateLimit(EmulatorLauncher.gameRpxPath)
            }
        ]
        if (gameImage.upscalingAvailable)
            settings.push({
                text: qsTr("MetalFX upscaling: %1").arg(onOff(AppPreferences.upscaling)),
                description: qsTr("Draws sharper edges when the window is larger than the game's image. The game itself renders as before."),
                apply: () => AppPreferences.upscaling = !AppPreferences.upscaling
            })
        if (gameImage.frameGenerationAvailable)
            settings.push({
                text: qsTr("Frame generation: %1").arg(onOff(AppPreferences.frameGeneration)),
                description: qsTr("Adds a computed image between two of the game's. Motion is smoother, but the game answers slightly later and small flaws may show."),
                apply: () => AppPreferences.frameGeneration = !AppPreferences.frameGeneration
            })
        return settings
    }
    property bool wasPaused: false
    property int stickDir: 0

    onVisibleChanged: if (visible)
        forceActiveFocus()

    function onOff(enabled) {
        return enabled ? qsTr("On") : qsTr("Off");
    }

    function activateSelection() {
        if (!EmulatorLauncher.paused || EmulatorLauncher.pausePending || EmulatorLauncher.stopping)
            return;
        entries[selection].apply();
    }

    // Left and right: the selected setting, or the volume in the main menu.
    function adjust(step) {
        if (!inDisplaySettings)
            EmulatorLauncher.audioVolume += 5 * step;
        else if (entries[selection].description)
            activateSelection();
    }

    function back() {
        if (confirmingQuit) {
            confirmingQuit = false;
            selection = 2;
        } else if (inDisplaySettings) {
            inDisplaySettings = false;
            selection = 1;
        } else
            EmulatorLauncher.togglePause();
    }

    function moveSelection(step) {
        selection = (selection + entries.length + step) % entries.length;
    }

    Keys.onPressed: function (event) {
        if (event.isAutoRepeat) {
            event.accepted = true;
            return;
        }
        if (event.key === Qt.Key_Escape)
            back();
        else if (EmulatorLauncher.paused && !EmulatorLauncher.pausePending) {
            if (event.key === Qt.Key_Up)
                moveSelection(-1);
            else if (event.key === Qt.Key_Down)
                moveSelection(1);
            else if (event.key === Qt.Key_Left)
                adjust(-1);
            else if (event.key === Qt.Key_Right)
                adjust(1);
            else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter)
                activateSelection();
        }
        event.accepted = true;
    }

    // Controllers: Menu (START) opens and leaves this menu, like Escape, the D-pad or left stick, A and B drive it. Their game input
    // goes through EmulatorLauncher.setControllerInput.
    Connections {
        target: InputManager
        function onButtonChanged(button, pressed, device) {
            if (!page.visible || !pressed)
                return;
            if (button === "START")
                page.back();
            else if (!EmulatorLauncher.paused || EmulatorLauncher.pausePending)
                return;
            else if (button === "Up")
                page.moveSelection(-1);
            else if (button === "Down")
                page.moveSelection(1);
            else if (button === "Left")
                page.adjust(-1);
            else if (button === "Right")
                page.adjust(1);
            else if (button === "A")
                page.activateSelection();
            else if (button === "B")
                page.back();
        }

        function onAxisChanged(axis, value, device) {
            if (!page.visible || axis !== "LY")
                return;
            if (page.stickDir === 0 && Math.abs(value) >= 0.5) {
                page.stickDir = value < 0 ? -1 : 1;
                if (EmulatorLauncher.paused && !EmulatorLauncher.pausePending)
                    page.moveSelection(page.stickDir);
            } else if (page.stickDir !== 0 && Math.abs(value) < 0.25)
                page.stickDir = 0;
        }
    }

    Rectangle {
        anchors.fill: parent
        color: "black"
    }
    GameView {
        id: gameImage
        objectName: "gameView"
        upscaling: AppPreferences.upscaling
        frameGeneration: AppPreferences.frameGeneration
        anchors.fill: parent
    }

    MouseArea {
        anchors.fill: parent
        onClicked: page.forceActiveFocus()
    }

    // Mobile GamePad connect/disconnect toast.
    Rectangle {
        id: gamepadToast
        property string message: ""
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.top: parent.top
        anchors.topMargin: 24
        width: toastText.implicitWidth + 36
        height: 40
        radius: 20
        color: "#cc202632"
        opacity: 0
        visible: opacity > 0
        Text {
            id: toastText
            anchors.centerIn: parent
            text: gamepadToast.message
            color: "#f2f5fa"
            font.pixelSize: 14
            font.bold: true
        }
        SequentialAnimation {
            id: toastAnimation
            NumberAnimation { target: gamepadToast; property: "opacity"; to: 1; duration: 180 }
            PauseAnimation { duration: 2600 }
            NumberAnimation { target: gamepadToast; property: "opacity"; to: 0; duration: 400 }
        }
        // Players joining, moving or dropping during the game.
        Connections {
            target: PlayerSeats
            function onAnnounced(message) {
                if (!page.visible)
                    return;
                gamepadToast.message = message;
                toastAnimation.restart();
            }
        }
        Connections {
            target: RemoteGamepad
            property bool wasConnected: RemoteGamepad.clientConnected
            function onClientChanged() {
                if (RemoteGamepad.clientConnected === wasConnected)
                    return;
                wasConnected = RemoteGamepad.clientConnected;
                gamepadToast.message = wasConnected ? qsTr("GamePad connected · %1").arg(RemoteGamepad.clientName) : qsTr("GamePad disconnected");
                toastAnimation.restart();
            }
        }
    }

    Rectangle {
        visible: AppPreferences.showFps && EmulatorLauncher.hasFrame && !EmulatorLauncher.paused
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.margins: 16
        width: fpsText.implicitWidth + 28
        height: fpsText.implicitHeight + 20
        radius: 6
        color: "#dd151b25"
        Text {
            id: fpsText
            anchors.centerIn: parent
            color: "#a4f2bf"
            font.pixelSize: 15
            font.family: "monospace"
            text: "PRESENT FPS: " + (EmulatorLauncher.presentFps < 0 ? "--" : EmulatorLauncher.presentFps.toFixed(1)) + "\nMOVIE FPS:   " + (EmulatorLauncher.movieFps < 0 ? "--" : EmulatorLauncher.movieFps.toFixed(1))
                  + (gameImage.frameGeneration ? "\nSCREEN FPS:  " + (gameImage.shownFps < 0 ? "--" : gameImage.shownFps.toFixed(1)) : "")
        }
    }

    Rectangle {
        anchors.fill: parent
        visible: !EmulatorLauncher.hasFrame && !EmulatorLauncher.paused
        color: "#151b25"
        Column {
            anchors.centerIn: parent
            spacing: 20
            Text {
                anchors.horizontalCenter: parent.horizontalCenter
                text: qsTr("Starting %1").arg(EmulatorLauncher.gameTitle)
                color: Theme.sessionPanelText
                font.pixelSize: 24
            }
            BusyIndicator {
                anchors.horizontalCenter: parent.horizontalCenter
                running: parent.parent.visible
            }
            SessionMenuButton {
                width: 240
                anchors.horizontalCenter: parent.horizontalCenter
                text: qsTr("Return to library")
                onClicked: EmulatorLauncher.stop()
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        visible: EmulatorLauncher.paused || EmulatorLauncher.pausePending || EmulatorLauncher.stopping
        color: "#99000000"
        MouseArea {
            anchors.fill: parent
        }
        Rectangle {
            anchors.centerIn: parent
            width: Math.min(500, parent.width - 48)
            height: menuColumn.implicitHeight + 56
            radius: 16
            color: Theme.sessionPanel
            border.color: "#485970"
            border.width: 1
            Column {
                id: menuColumn
                anchors.centerIn: parent
                width: parent.width - 56
                spacing: 14
                Text {
                    width: parent.width
                    color: Theme.sessionPanelText
                    font.pixelSize: 28
                    font.bold: true
                    text: EmulatorLauncher.stopping ? qsTr("Returning to library…") : EmulatorLauncher.pausePending ? (EmulatorLauncher.paused ? qsTr("Resuming…") : qsTr("Pausing…")) : page.confirmingQuit ? qsTr("Return to library?") : page.inDisplaySettings ? qsTr("Display settings") : qsTr("Game paused")
                }
                FontMetrics {
                    id: descriptionMetrics
                    font: menuDescription.font
                }
                Text {
                    id: menuDescription
                    width: parent.width
                    // Room for the longest setting description, so that the menu stays in place.
                    height: Math.max(implicitHeight, page.inDisplaySettings ? 3 * descriptionMetrics.lineSpacing : 0)
                    wrapMode: Text.WordWrap
                    color: Theme.sessionMutedText
                    font.pixelSize: 14
                    text: page.confirmingQuit ? qsTr("The game will stop. Unsaved progress will be lost.") : page.entries[page.selection]?.description ?? qsTr("O, Escape or the controller's Menu button to resume.")
                }
                Repeater {
                    model: page.entries
                    SessionMenuButton {
                        width: menuColumn.width
                        text: modelData.text
                        highlighted: index === page.selection
                        enabled: EmulatorLauncher.paused && !EmulatorLauncher.pausePending && !EmulatorLauncher.stopping
                        onClicked: {
                            page.selection = index;
                            page.activateSelection();
                        }
                    }
                }
                RowLayout {
                    width: parent.width
                    visible: !page.confirmingQuit && !page.inDisplaySettings
                    enabled: EmulatorLauncher.paused && !EmulatorLauncher.pausePending && !EmulatorLauncher.stopping
                    Label { text: qsTr("Volume"); color: Theme.sessionPanelText }
                    Slider {
                        objectName: "sessionVolumeSlider"
                        palette.highlight: Theme.sessionAccent
                        palette.accent: Theme.sessionAccent
                        Layout.fillWidth: true
                        from: 0; to: 100; stepSize: 1
                        value: EmulatorLauncher.audioVolume
                        onMoved: EmulatorLauncher.audioVolume = Math.round(value)
                    }
                    Label {
                        text: EmulatorLauncher.audioVolume === 0 ? qsTr("Muted") : EmulatorLauncher.audioVolume + "%"
                        color: Theme.sessionPanelText
                        Layout.preferredWidth: 50
                    }
                }
                Text {
                    width: parent.width
                    color: Theme.sessionMutedText
                    font.pixelSize: 12
                    text: page.inDisplaySettings ? qsTr("↑ / ↓ select     Enter or A change     Escape or B back") : qsTr("↑ / ↓ select     Enter or A accept     ← / → volume")
                }
            }
        }
    }

    Connections {
        target: EmulatorLauncher
        function onSessionChanged() {
            if (EmulatorLauncher.paused && !page.wasPaused) {
                page.selection = 0;
                page.confirmingQuit = false;
                page.inDisplaySettings = false;
            }
            if (!EmulatorLauncher.paused)
                page.confirmingQuit = false;
            page.wasPaused = EmulatorLauncher.paused;
        }
    }
}
