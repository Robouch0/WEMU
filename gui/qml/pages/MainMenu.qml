import QtQuick
import QtQuick.Controls.Basic
import QtQuick.Dialogs
import QtQuick.Layouts
import QtMultimedia
import gui 1.0

Rectangle {
    id: page
    color: Theme.bg
    anchors.fill: parent

    readonly property Item selected: grid.currentItem
    readonly property int panelWidth: Math.max(280, Math.min(420, width * 0.3))
    // Narrow windows keep the header buttons' icons only, leaving the middle to the logo.
    readonly property bool compactHeader: width < 1100
    // Where the intro's closing logo lands.
    property alias headerLogo: headerLogo

    function focusContent() {
        if (grid.count > 0) grid.forceActiveFocus()
        else chooseFolder.forceActiveFocus()
    }

    // The game to launch once the preparation it interrupted has saved its shaders.
    property var waitingLaunch: null

    function launchCurrent() {
        if (EmulatorLauncher.running || waitingLaunch || !selected) return
        AppPreferences.lastGame = selected.gameRpxPath
        MenuAudio.play("launch")
        waitingLaunch = [selected.gameRpxPath, selected.gameName, selected.gameContentPath]
        if (ShaderPreparer.current !== "") ShaderPreparer.stop()
        else launchWaiting()
    }

    function launchWaiting() {
        const game = waitingLaunch
        waitingLaunch = null
        if (game) EmulatorLauncher.launch(game[0], game[1], game[2])
    }

    Connections {
        target: ShaderPreparer
        function onRunningChanged(running) {
            if (!running) page.launchWaiting()
        }
    }

    function openSettings(tab) {
        rootWindow.settingsTab = tab
        rootWindow.libraryIndex = grid.currentIndex
        mainLoader.source = "pages/SettingsPage.qml"
    }

    function selectIndex(index) {
        grid.currentIndex = Math.max(0, Math.min(index, grid.count - 1))
    }

    function formatSize(bytes) {
        const units = [qsTr("KB"), qsTr("MB"), qsTr("GB"), qsTr("TB")]
        let value = bytes / 1024
        let unit = 0
        while (value >= 1024 && unit < units.length - 1) {
            value /= 1024
            unit++
        }
        return (value >= 100 ? value.toFixed(0) : value.toFixed(1)) + " " + units[unit]
    }

    onSelectedChanged: panelEnter.restart()

    OpacityAnimator on opacity { from: 0; to: 1; duration: Theme.durationNormal }

    Component.onCompleted: {
        if (!rootWindow.startupSelectionDone) {
            rootWindow.startupSelectionDone = true
            if (AppPreferences.rememberLastGame)
                rootWindow.libraryIndex = Math.max(0, TitleScanner.indexOfGame(AppPreferences.lastGame))
        }
        selectIndex(rootWindow.libraryIndex)
        // Wait for the view's size. Positioning helpers ignore the top margin, so the first row is set directly.
        Qt.callLater(() => {
            if (grid.currentIndex < grid.columns) grid.contentY = -grid.topMargin
            else grid.positionViewAtIndex(grid.currentIndex, GridView.Contain)
        })
        // The intro plays over the library and keeps the keys until it is done.
        if (!rootWindow.introPlaying) focusContent()
    }

    Connections {
        target: rootWindow
        function onIntroPlayingChanged() {
            if (!rootWindow.introPlaying) page.focusContent()
        }
    }

    FolderDialog {
        id: libraryDialog
        title: qsTr("Game library folder")
        onAccepted: TitleScanner.scanDirectory(selectedFolder.toString())
    }

    // ───────────────────────────────────────────────────────────── header

    Rectangle {
        id: header
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        height: Theme.controlHeight + 2 * Theme.space3
        color: Theme.surface
        z: 1

        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width
            height: 1
            color: Theme.separator
        }

        WemuLogo {
            id: headerLogo
            anchors.centerIn: parent
            height: 28
            // Hidden while the intro's own logo flies here.
            opacity: rootWindow.introPlaying ? 0 : 1
        }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: Theme.space5
            anchors.rightMargin: Theme.space5
            spacing: Theme.space3

            Text {
                visible: grid.count > 0
                text: grid.count === 1 ? qsTr("1 game") : qsTr("%1 games").arg(grid.count)
                font.pixelSize: Theme.fontBody
                color: Theme.textMuted
            }

            RemoteGamepadBadge {
                id: phoneButton
                Layout.leftMargin: Theme.space2
                KeyNavigation.right: folderButton
                onClicked: page.openSettings(5)
            }

            Item { Layout.fillWidth: true }

            MenuButton {
                id: folderButton
                Layout.preferredWidth: text === "" ? Theme.controlHeight : -1
                leftPadding: text === "" ? 0 : Theme.space4
                rightPadding: text === "" ? 0 : Theme.space4
                soft: true
                iconPath: Theme.iconFolder
                text: page.compactHeader ? "" : qsTr("Games folder")
                KeyNavigation.left: phoneButton
                KeyNavigation.right: settingsButton
                onClicked: libraryDialog.open()
            }

            MenuButton {
                id: settingsButton
                Layout.preferredWidth: text === "" ? Theme.controlHeight : -1
                leftPadding: text === "" ? 0 : Theme.space4
                rightPadding: text === "" ? 0 : Theme.space4
                soft: true
                iconPath: Theme.iconSettings
                text: page.compactHeader ? "" : qsTr("Settings")
                KeyNavigation.left: folderButton
                KeyNavigation.right: exitButton
                onClicked: page.openSettings(0)
            }

            MenuButton {
                id: exitButton
                Layout.preferredWidth: text === "" ? Theme.controlHeight : -1
                leftPadding: text === "" ? 0 : Theme.space4
                rightPadding: text === "" ? 0 : Theme.space4
                iconPath: Theme.iconPower
                text: page.compactHeader ? "" : qsTr("Exit")
                KeyNavigation.left: settingsButton
                onClicked: exitDialog.open()
            }
        }

        // Keys left unhandled by a header button return to the games.
        Keys.onDownPressed: page.focusContent()
        Keys.onEscapePressed: {
            MenuAudio.play("back")
            page.focusContent()
        }
    }

    Popup {
        id: exitDialog
        anchors.centerIn: Overlay.overlay
        width: Math.min(page.width - 2 * Theme.space7, 440)
        padding: Theme.space5
        modal: true
        focus: true
        onOpened: cancelExit.forceActiveFocus()
        onClosed: exitButton.forceActiveFocus()

        Overlay.modal: Rectangle { color: "#88000000" }

        background: Rectangle {
            radius: Theme.radiusLarge
            color: Theme.surface
            border.color: Theme.separator
        }

        contentItem: ColumnLayout {
            spacing: Theme.space3

            Text {
                Layout.fillWidth: true
                text: qsTr("Exit WEMU?")
                font.pixelSize: Theme.fontTitle
                font.bold: true
                color: Theme.text
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("WEMU will close.")
                font.pixelSize: Theme.fontBody
                color: Theme.textMuted
                wrapMode: Text.WordWrap
            }

            RowLayout {
                Layout.fillWidth: true
                Layout.topMargin: Theme.space3
                spacing: Theme.space3

                MenuButton {
                    id: cancelExit
                    Layout.fillWidth: true
                    clickSound: "back"
                    soft: true
                    text: qsTr("Cancel")
                    KeyNavigation.right: confirmExit
                    onClicked: exitDialog.close()
                }

                MenuButton {
                    id: confirmExit
                    Layout.fillWidth: true
                    primary: true
                    clickSound: ""
                    iconPath: Theme.iconPower
                    text: qsTr("Exit")
                    KeyNavigation.left: cancelExit
                    onClicked: Qt.exit(0)
                }
            }
        }
    }

    // ─────────────────────────────────────────────────────────── empty state

    Item {
        anchors.top: header.bottom
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        visible: grid.count === 0

        ColumnLayout {
            anchors.centerIn: parent
            width: Math.min(parent.width - 2 * Theme.space7, 520)
            spacing: Theme.space3

            Text {
                Layout.alignment: Qt.AlignHCenter
                text: qsTr("No games found")
                font.pixelSize: Theme.fontTitle
                font.bold: true
                color: Theme.text
            }

            Text {
                Layout.fillWidth: true
                text: TitleScanner.searchPath === "" ? qsTr("Choose the folder that holds your Wii U games.")
                                                     : qsTr("This folder has no games or RPX demos. Choose another one.")
                font.pixelSize: Theme.fontBody
                color: Theme.textMuted
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
            }

            Text {
                Layout.fillWidth: true
                visible: TitleScanner.searchPath !== ""
                text: TitleScanner.searchPath
                font.pixelSize: Theme.fontCaption
                font.family: "monospace"
                color: Theme.textMuted
                horizontalAlignment: Text.AlignHCenter
                elide: Text.ElideMiddle
            }

            MenuButton {
                id: chooseFolder
                Layout.alignment: Qt.AlignHCenter
                Layout.topMargin: Theme.space2
                primary: true
                text: qsTr("Choose folder")
                KeyNavigation.up: settingsButton
                onClicked: libraryDialog.open()
            }
        }
    }

    // ───────────────────────────────────────────────────────── details panel

    Rectangle {
        id: panel
        anchors.top: header.bottom
        anchors.bottom: parent.bottom
        anchors.left: parent.left
        width: page.panelWidth
        color: Theme.surface
        visible: grid.count > 0

        Rectangle {
            anchors.right: parent.right
            width: 1
            height: parent.height
            color: Theme.separator
        }

        ParallelAnimation {
            id: panelEnter
            NumberAnimation { target: panelContent; property: "opacity"; from: 0.5; to: 1; duration: Theme.durationNormal }
            NumberAnimation { target: panelShift; property: "x"; from: -Theme.space2; to: 0; duration: Theme.durationNormal; easing.type: Easing.OutCubic }
        }

        ColumnLayout {
            id: panelContent
            anchors.fill: parent
            anchors.margins: Theme.space5
            spacing: Theme.space2
            transform: Translate { id: panelShift }
            // Back returns to the games, as from the header.
            Keys.onEscapePressed: {
                MenuAudio.play("back")
                page.focusContent()
            }

            // The game's preview clip when it has one, its cover art otherwise.
            Rectangle {
                id: media
                Layout.fillWidth: true
                Layout.preferredHeight: Math.round(width * 9 / 16)
                Layout.bottomMargin: Theme.space2
                radius: Theme.radiusMedium
                color: Theme.surfaceMuted
                clip: true

                readonly property string rpxPath: page.selected ? page.selected.gameRpxPath : ""
                readonly property url clipUrl: GamePreviews.revision, GamePreviews.previewUrl(rpxPath)
                readonly property bool waiting: GamePreviews.revision, clipUrl.toString() === "" && GamePreviews.pending(rpxPath)
                // The game whose clip the player holds. Opening a clip is costly, so sweeping across the
                // grid only pauses the current one; the next opens once the selection rests.
                property string loadedFor: ""
                readonly property bool playing: loadedFor === rpxPath && player.playbackState === MediaPlayer.PlayingState && player.hasVideo

                onClipUrlChanged: {
                    player.pause()
                    settle.restart()
                }
                Component.onCompleted: settle.restart()
                Connections {
                    target: rootWindow
                    function onIntroPlayingChanged() { settle.restart() }
                }

                Timer {
                    id: settle
                    interval: 250
                    onTriggered: {
                        player.source = media.clipUrl
                        media.loadedFor = media.rpxPath
                        // Never under a running game or the intro.
                        if (player.source.toString() !== "" && !EmulatorLauncher.running && !rootWindow.introPlaying) player.play()
                    }
                }

                Image {
                    id: panelArt
                    anchors.fill: parent
                    anchors.margins: Theme.space2
                    source: page.selected ? page.selected.gameIconPath : ""
                    fillMode: Image.PreserveAspectFit
                    asynchronous: true
                    smooth: true
                    opacity: media.playing ? 0 : 1
                    Behavior on opacity { NumberAnimation { duration: Theme.durationNormal } }
                }

                Text {
                    anchors.centerIn: parent
                    visible: panelArt.status !== Image.Ready && !media.playing
                    text: page.selected ? page.selected.gameName.charAt(0).toUpperCase() : ""
                    font.pixelSize: 96
                    font.bold: true
                    color: Theme.textMuted
                }

                MediaPlayer {
                    id: player
                    videoOutput: preview
                    loops: MediaPlayer.Infinite
                }

                VideoOutput {
                    id: preview
                    anchors.fill: parent
                    fillMode: VideoOutput.PreserveAspectCrop
                    opacity: media.playing ? 1 : 0
                    Behavior on opacity { NumberAnimation { duration: Theme.durationNormal } }
                }

                Connections {
                    target: EmulatorLauncher
                    function onStateChanged(running) {
                        if (running) player.stop()
                        else if (media.loadedFor === media.rpxPath && player.source.toString() !== "") player.play()
                    }
                }

                Rectangle {
                    anchors.left: parent.left
                    anchors.bottom: parent.bottom
                    anchors.margins: Theme.space2
                    visible: media.waiting
                    width: waitingLabel.implicitWidth + 2 * Theme.space2
                    height: waitingLabel.implicitHeight + Theme.space1
                    radius: height / 2
                    color: Theme.surface
                    border.color: Theme.separator

                    Text {
                        id: waitingLabel
                        anchors.centerIn: parent
                        text: qsTr("Preparing preview…")
                        font.pixelSize: Theme.fontCaption
                        color: Theme.textMuted
                        SequentialAnimation on opacity {
                            running: media.waiting
                            loops: Animation.Infinite
                            NumberAnimation { to: 0.45; duration: 700; easing.type: Easing.InOutSine }
                            NumberAnimation { to: 1; duration: 700; easing.type: Easing.InOutSine }
                        }
                    }
                }
            }

            Text {
                Layout.fillWidth: true
                text: page.selected ? page.selected.gameName : ""
                font.pixelSize: Theme.fontTitle
                font.bold: true
                color: Theme.text
                wrapMode: Text.WordWrap
                maximumLineCount: 2
                elide: Text.ElideRight
            }

            Text {
                Layout.fillWidth: true
                visible: text !== ""
                text: page.selected ? page.selected.gamePublisher : ""
                font.pixelSize: Theme.fontBody
                color: Theme.textMuted
                elide: Text.ElideRight
            }

            Text {
                Layout.fillWidth: true
                text: {
                    if (!page.selected) return ""
                    const size = page.selected.gameSize
                    const parts = page.selected.gameVersion !== "" ? [qsTr("Version %1").arg(page.selected.gameVersion)] : []
                    parts.push(size < 0 ? qsTr("Measuring size…") : page.formatSize(size))
                    return parts.join(" · ")
                }
                font.pixelSize: Theme.fontCaption
                color: Theme.textMuted
                elide: Text.ElideRight
            }

            Text {
                Layout.fillWidth: true
                text: qsTr("Controls: Profile %1").arg(InputProfileManager.currentProfileIndex + 1)
                font.pixelSize: Theme.fontCaption
                color: Theme.textMuted
                elide: Text.ElideRight
            }

            MenuButton {
                Layout.fillWidth: true
                Layout.topMargin: Theme.space3
                Layout.preferredHeight: 52
                primary: true
                clickSound: ""
                focusPolicy: Qt.NoFocus
                font.pixelSize: Theme.fontSubtitle
                text: page.waitingLaunch ? qsTr("Starting…") : qsTr("▶  Play")
                onClicked: page.launchCurrent()
            }

            // Compiles the game's known shaders now rather than in the middle of a game.
            MenuButton {
                id: shaderButton
                Layout.fillWidth: true
                readonly property string rpxPath: page.selected ? page.selected.gameRpxPath : ""
                readonly property var shaders: ShaderPreparer.revision, ShaderPreparer.state(rpxPath)
                readonly property bool preparing: ShaderPreparer.current !== "" && ShaderPreparer.current === rpxPath
                enabled: preparing || ShaderPreparer.current === "" && shaders.known > 0
                soft: preparing
                text: !preparing ? qsTr("Prepare shaders") : ShaderPreparer.stopping ? qsTr("Stopping…") : qsTr("Stop")
                KeyNavigation.right: grid
                KeyNavigation.down: limitButton
                onClicked: {
                    if (preparing) ShaderPreparer.stop()
                    else ShaderPreparer.start(rpxPath)
                }
            }

            Rectangle {
                Layout.fillWidth: true
                Layout.preferredHeight: Theme.space1
                visible: shaderButton.preparing
                radius: height / 2
                color: Theme.surfaceMuted

                Rectangle {
                    width: ShaderPreparer.total > 0 ? parent.width * ShaderPreparer.done / ShaderPreparer.total : 0
                    height: parent.height
                    radius: parent.radius
                    color: Theme.accent
                }
            }

            Text {
                Layout.fillWidth: true
                text: {
                    const shaders = shaderButton.shaders
                    if (shaderButton.preparing) return qsTr("%1 of %2 shaders").arg(ShaderPreparer.done).arg(ShaderPreparer.total)
                    if (shaders.error) return qsTr("The preparation stopped unexpectedly. Try again.")
                    if (shaders.kind === "") return ""
                    if (shaders.known === 0) return qsTr("Shaders: none known yet. Play once, and those the game used can be prepared.")
                    const failed = shaders.failed > 0 ? " " + qsTr("%1 could not be compiled.").arg(shaders.failed) : ""
                    if (shaders.kind === "ready") return qsTr("Shaders ready (%1 from your sessions). New places may need others.").arg(shaders.prepared) + failed
                    if (shaders.kind === "partial") return qsTr("Shaders: %1 of %2 prepared.").arg(shaders.prepared).arg(shaders.known) + failed
                    if (shaders.kind === "outdated") return qsTr("Shaders: to prepare again after an update.")
                    return qsTr("Shaders: never prepared (%1 from your sessions).").arg(shaders.known)
                }
                visible: text !== ""
                font.pixelSize: Theme.fontCaption
                color: shaderButton.shaders.error ? Theme.danger : Theme.textMuted
                wrapMode: Text.WordWrap
            }

            // For games that go too fast above the rate they were made for.
            MenuButton {
                id: limitButton
                Layout.fillWidth: true
                readonly property string rpxPath: page.selected ? page.selected.gameRpxPath : ""
                text: qsTr("FPS limit: %1").arg(AppPreferences.frameRateLimits[rpxPath] ?? qsTr("None"))
                KeyNavigation.right: grid
                KeyNavigation.up: shaderButton
                KeyNavigation.down: logButton
                onClicked: AppPreferences.cycleFrameRateLimit(rpxPath)
            }

            Text {
                Layout.fillWidth: true
                Layout.topMargin: Theme.space2
                visible: text !== ""
                text: EmulatorLauncher.error
                font.pixelSize: Theme.fontCaption
                color: Theme.danger
                wrapMode: Text.WordWrap
                maximumLineCount: 3
                elide: Text.ElideRight
            }

            MenuButton {
                id: logButton
                Layout.fillWidth: true
                visible: EmulatorLauncher.logPath !== ""
                text: qsTr("Session log")
                KeyNavigation.right: grid
                KeyNavigation.up: limitButton
                onClicked: EmulatorLauncher.openLog()
            }

            Item { Layout.fillHeight: true }

            Text {
                Layout.fillWidth: true
                text: grid.activeFocus ? qsTr("A play · Up from the top row for the menu")
                                       : qsTr("A select · B back to games")
                font.pixelSize: Theme.fontCaption
                color: Theme.textMuted
                wrapMode: Text.WordWrap
            }
        }
    }

    // ────────────────────────────────────────────────────────────── grid

    GridView {
        id: grid
        anchors.top: header.bottom
        anchors.bottom: parent.bottom
        anchors.left: panel.right
        anchors.right: parent.right
        visible: count > 0
        clip: true
        model: TitleScanner

        readonly property int gap: Theme.space4
        readonly property int minimumTile: 180
        readonly property int availableWidth: width - 2 * Theme.space5
        readonly property int columns: Math.max(2, Math.floor((availableWidth + gap) / (minimumTile + gap)))

        // Each cell carries its trailing gap, so the right margin gives that much back.
        leftMargin: Theme.space5
        rightMargin: Theme.space5 - gap
        topMargin: Theme.space5
        bottomMargin: Theme.space5
        cellWidth: Math.floor((availableWidth + gap) / columns)
        cellHeight: cellWidth + Theme.space6 + Theme.space1
        boundsBehavior: Flickable.StopAtBounds
        keyNavigationEnabled: false
        highlightMoveDuration: Theme.durationFast
        highlightRangeMode: GridView.ApplyRange
        preferredHighlightBegin: Theme.space5
        preferredHighlightEnd: height - Theme.space5
        cacheBuffer: 2 * cellHeight

        // A rescan resets the model; keep the selection on the same row when it can.
        property int indexBeforeReset: 0
        onCurrentIndexChanged: {
            if (count === 0) return
            indexBeforeReset = currentIndex
            if (activeFocus) MenuAudio.play("move")
        }
        onCountChanged: Qt.callLater(() => {
            if (grid.count > 0) {
                page.selectIndex(grid.indexBeforeReset)
            } else if (grid.activeFocus) {
                chooseFolder.forceActiveFocus()
            }
        })

        Keys.onUpPressed: {
            if (currentIndex < columns) settingsButton.forceActiveFocus()
            else currentIndex -= columns
        }
        Keys.onDownPressed: {
            if (currentIndex + columns < count) currentIndex += columns
            else if (Math.floor(currentIndex / columns) < Math.floor((count - 1) / columns)) currentIndex = count - 1
        }
        Keys.onLeftPressed: {
            if (currentIndex % columns > 0) currentIndex--
            else if (shaderButton.enabled) shaderButton.forceActiveFocus()
            else limitButton.forceActiveFocus()
        }
        Keys.onRightPressed: {
            if (currentIndex % columns < columns - 1 && currentIndex + 1 < count) currentIndex++
        }
        Keys.onPressed: event => {
            if (event.key !== Qt.Key_Space && event.key !== Qt.Key_Return && event.key !== Qt.Key_Enter) return
            if (!event.isAutoRepeat) page.launchCurrent()
            event.accepted = true
        }

        delegate: Item {
            id: tile
            width: grid.cellWidth
            height: grid.cellHeight

            readonly property bool isCurrent: GridView.isCurrentItem
            readonly property bool focused: isCurrent && grid.activeFocus
            readonly property string gameName: model.name !== "" ? model.name : qsTr("Unknown")
            readonly property string gamePublisher: model.publisher
            readonly property string gameVersion: model.version
            readonly property string gameRpxPath: model.rpxPath
            readonly property string gameContentPath: model.contentPath
            readonly property string gameIconPath: model.iconPath
            readonly property real gameSize: model.sizeBytes

            Rectangle {
                id: card
                anchors.fill: parent
                anchors.rightMargin: grid.gap
                anchors.bottomMargin: grid.gap
                radius: Theme.radiusMedium
                color: tileMouse.containsMouse && !tile.isCurrent ? Theme.surfaceMuted : Theme.surface
                border.color: tile.isCurrent ? Theme.borderControl : Theme.separator
                scale: tile.focused ? 1.05 : tileMouse.pressed ? 0.98 : 1
                z: tile.focused ? 1 : 0
                Behavior on scale { NumberAnimation { duration: Theme.durationNormal; easing.type: Easing.OutBack } }
                Behavior on color { ColorAnimation { duration: Theme.durationFast } }

                FocusRing {
                    shown: tile.focused
                    cornerRadius: Theme.radiusMedium
                }

                ColumnLayout {
                    anchors.fill: parent
                    anchors.margins: Theme.space2
                    spacing: Theme.space2

                    Rectangle {
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        radius: Theme.radiusSmall
                        color: Theme.surfaceMuted
                        clip: true

                        Image {
                            id: tileArt
                            anchors.fill: parent
                            source: tile.gameIconPath
                            fillMode: Image.PreserveAspectFit
                            asynchronous: true
                            smooth: true
                        }

                        Text {
                            anchors.centerIn: parent
                            visible: tileArt.status !== Image.Ready
                            text: tile.gameName.charAt(0).toUpperCase()
                            font.pixelSize: Theme.fontDisplay
                            font.bold: true
                            color: Theme.textMuted
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        text: tile.gameName
                        font.pixelSize: Theme.fontBody
                        font.bold: tile.focused
                        color: Theme.text
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                    }
                }
            }

            MouseArea {
                id: tileMouse
                anchors.fill: card
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                // Only a pointer that really moved selects: not one resting where the window opened,
                // and not one with tiles scrolling under it.
                onPositionChanged: mouse => {
                    const scene = mapToItem(null, mouse.x, mouse.y)
                    const moved = grid.lastPointer.x >= 0 && (scene.x !== grid.lastPointer.x || scene.y !== grid.lastPointer.y)
                    grid.lastPointer = scene
                    if (moved) grid.currentIndex = index
                }
                onClicked: {
                    grid.currentIndex = index
                    grid.forceActiveFocus()
                }
                onDoubleClicked: page.launchCurrent()
            }
        }

        property point lastPointer: Qt.point(-1, -1)
    }

    Connections {
        target: EmulatorLauncher
        // Keep the grid and its selection while the isolated core fills the game view.
        function onStateChanged(running) {
            if (running) return
            rootWindow.visible = true
            rootWindow.raise()
            rootWindow.requestActivate()
            page.focusContent()
        }
    }
}
