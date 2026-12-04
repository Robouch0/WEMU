import QtQuick
import QtQuick.Layouts
import QtQuick.Shapes
import gui 1.0

// Who plays which Wii U player. Player 1 is the GamePad (the phone app, the keyboard and one
// controller share it); players 2 to 5 are Pro Controllers. A controller without a seat joins by
// pressing A here; A on a seat picks its player up to move with Left and Right.
SettingsTabPage {
    id: tab

    contentMargin: Theme.space4

    // The player picked up and the seat it came from, so B can put it back.
    property string movingId: ""
    property int movingFrom: 0
    readonly property bool moving: movingId !== ""
    // A press that seated a controller must not also pick up the focused seat.
    property bool joinedNow: false
    readonly property var seatCards: [seat1, seat2, seat3, seat4, seat5]
    readonly property int firstOpenSeat: {
        const seats = PlayerSeats.seats
        for (let i = 1; i < seats.length; ++i)
            if (!seats[i].controllerId) return i + 1
        return 0
    }

    signal activity(string device)

    function cancelMove() {
        if (!moving) return
        if (PlayerSeats.seatOf(movingId) !== movingFrom) PlayerSeats.assign(movingId, movingFrom)
        movingId = ""
        MenuAudio.play("back")
    }

    function finishMove() {
        movingId = ""
        MenuAudio.play("confirm")
    }

    function pickUp(seat) {
        const id = PlayerSeats.controllerAt(seat)
        if (id === "") return
        movingId = id
        movingFrom = seat
        MenuAudio.play("confirm")
    }

    function moveTo(seat) {
        if (seat < 1 || seat > PlayerSeats.seatCount) return
        PlayerSeats.assign(movingId, seat)
        seatCards[seat - 1].forceActiveFocus()
        MenuAudio.play("move")
    }

    Connections {
        target: InputManager
        function onButtonChanged(button, pressed, device) {
            if (!pressed) return
            tab.activity(device)
            if (!tab.visible) return
            if (button === "A" && PlayerSeats.seatOf(device) === 0 && PlayerSeats.join(device)) {
                tab.joinedNow = true
                Qt.callLater(() => tab.joinedNow = false)
                MenuAudio.play("confirm")
            } else if (button === "X") {
                // X has no menu key: it reaches the tab here.
                for (const card of tab.seatCards)
                    if (card.activeFocus) card.leaveSeat()
            }
        }
    }

    // Wii U GamePad: a dark body around a screen in the player's color.
    component GamePadGlyph: Rectangle {
        property color screen: Theme.accent
        width: 58
        height: 34
        radius: 9
        color: Theme.text
        Rectangle {
            anchors.centerIn: parent
            width: 28
            height: 22
            radius: 3
            color: parent.screen
        }
        Repeater {
            model: 2
            Rectangle {
                required property int index
                x: index ? parent.width - 12 : 5
                y: 7
                width: 7
                height: 7
                radius: 4
                color: Theme.surface
            }
        }
    }

    // Pro Controller: a rounded body with two sticks.
    component ProGlyph: Rectangle {
        width: 50
        height: 28
        radius: 14
        color: Theme.text
        Repeater {
            model: 2
            Rectangle {
                required property int index
                x: index ? parent.width - 17 : 9
                anchors.verticalCenter: parent.verticalCenter
                width: 9
                height: 9
                radius: 5
                color: Theme.surface
            }
        }
    }

    component KeyChip: Rectangle {
        property string label
        implicitWidth: Math.max(22, chipText.implicitWidth + 10)
        implicitHeight: 22
        radius: 5
        color: Theme.text
        Text {
            id: chipText
            anchors.centerIn: parent
            text: parent.label
            font.pixelSize: 12
            font.bold: true
            color: Theme.surface
        }
    }

    component Hint: Row {
        property alias key: chip.label
        property alias text: hintText.text
        spacing: Theme.space2
        KeyChip { id: chip }
        Text {
            id: hintText
            anchors.verticalCenter: parent.verticalCenter
            font.pixelSize: Theme.fontCaption
            color: Theme.textMuted
        }
    }

    // One player's seat. Occupied seats wear the player's color; open ones are dashed.
    component SeatCard: FocusScope {
        id: card

        required property int number
        readonly property var info: PlayerSeats.seats[number - 1] || ({})
        readonly property var colors: Theme.player(number)
        readonly property string controllerId: info.controllerId || ""
        readonly property bool hasPhone: number === 1 && !!info.phone
        readonly property bool occupied: number === 1 || controllerId !== ""
        readonly property bool held: tab.moving && tab.movingId === controllerId && controllerId !== ""
        // Only the first open seat invites a controller in; the others just read as open.
        readonly property bool inviting: !occupied && !tab.moving && number === tab.firstOpenSeat

        function leaveSeat() {
            if (controllerId === "" || tab.moving) return
            PlayerSeats.leave(controllerId)
            MenuAudio.play("back")
        }

        activeFocusOnTab: true
        Layout.fillWidth: true
        Layout.preferredWidth: number === 1 ? 6 : 5
        Layout.preferredHeight: 200
        z: held ? 2 : 0

        onOccupiedChanged: if (occupied) arrive.restart()

        Keys.onPressed: event => {
            if (event.key === Qt.Key_Left || event.key === Qt.Key_Right) {
                const step = event.key === Qt.Key_Left ? -1 : 1
                if (tab.moving) tab.moveTo(card.number + step)
                else if (card.number + step >= 1 && card.number + step <= PlayerSeats.seatCount) {
                    tab.seatCards[card.number + step - 1].forceActiveFocus()
                    MenuAudio.play("move")
                }
            } else if (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                // Runs after this press's join, if it was one.
                Qt.callLater(() => {
                    if (tab.joinedNow) return
                    if (tab.moving) tab.finishMove()
                    else tab.pickUp(card.number)
                })
            } else if (event.key === Qt.Key_Escape && tab.moving) {
                tab.cancelMove()
            } else if (event.key === Qt.Key_Delete || event.key === Qt.Key_Backspace) {
                card.leaveSeat()
            } else if (event.key === Qt.Key_Up && !tab.moving) {
                autoSeatRow.control.forceActiveFocus()
            } else if (event.key === Qt.Key_Down && !tab.moving) {
                const first = deviceList.firstFocusable()
                if (first) first.forceActiveFocus()
            } else if (tab.moving && (event.key === Qt.Key_Up || event.key === Qt.Key_Down)) {
                // Stay on the row while a player is held.
            } else {
                return
            }
            event.accepted = true
        }

        Connections {
            target: tab
            function onActivity(device) { if (device === card.controllerId) blink.restart() }
        }

        SequentialAnimation {
            id: arrive
            NumberAnimation { target: body; property: "scale"; from: 0.92; to: 1.04; duration: 140; easing.type: Easing.OutCubic }
            NumberAnimation { target: body; property: "scale"; to: 1; duration: 160; easing.type: Easing.OutBack }
        }

        // Lifted while held.
        Rectangle {
            anchors.fill: body
            anchors.topMargin: 8
            anchors.bottomMargin: -8
            radius: Theme.radiusMedium
            color: Qt.rgba(0, 0, 0, Theme.dark ? 0.45 : 0.14)
            opacity: card.held ? 1 : 0
            Behavior on opacity { NumberAnimation { duration: Theme.durationNormal } }
        }

        Rectangle {
            id: body
            anchors.fill: parent
            anchors.topMargin: card.held ? 0 : 8
            anchors.bottomMargin: card.held ? 8 : 0
            Behavior on anchors.topMargin { NumberAnimation { duration: Theme.durationNormal; easing.type: Easing.OutCubic } }
            Behavior on anchors.bottomMargin { NumberAnimation { duration: Theme.durationNormal; easing.type: Easing.OutCubic } }
            radius: Theme.radiusMedium
            color: card.occupied ? card.colors.soft : (seatMouse.containsMouse ? Theme.surfaceHover : Theme.surfaceMuted)
            border.color: card.occupied ? card.colors.accent : "transparent"
            border.width: card.held ? 3 : 2
            Behavior on color { ColorAnimation { duration: Theme.durationNormal } }

            // Dashed outline of an open seat.
            Shape {
                anchors.fill: parent
                visible: !card.occupied
                preferredRendererType: Shape.CurveRenderer
                ShapePath {
                    strokeColor: Theme.borderControl
                    strokeWidth: 2
                    strokeStyle: ShapePath.DashLine
                    dashPattern: [4, 3]
                    fillColor: "transparent"
                    PathRectangle {
                        x: 1
                        y: 1
                        width: body.width - 2
                        height: body.height - 2
                        radius: Theme.radiusMedium
                    }
                }
            }

            // Input activity, on the seat's own controller.
            Rectangle {
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: Theme.space3
                width: 10
                height: 10
                radius: 5
                visible: card.controllerId !== "" || card.hasPhone
                color: Theme.success
                opacity: 0.35
                SequentialAnimation on opacity {
                    id: blink
                    running: false
                    NumberAnimation { to: 1; duration: 40 }
                    NumberAnimation { to: 0.35; duration: 420 }
                }
            }

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: Theme.space3
                spacing: Theme.space2
                visible: card.occupied

                Text {
                    Layout.fillWidth: true
                    Layout.rightMargin: Theme.space4
                    text: card.number === 1 ? qsTr("PLAYER 1 · GAMEPAD") : qsTr("PLAYER %1").arg(card.number)
                    font.pixelSize: 13
                    font.bold: true
                    font.letterSpacing: 0.6
                    color: card.colors.accent
                    elide: Text.ElideRight
                }

                Item {
                    Layout.preferredHeight: 36
                    Layout.fillWidth: true
                    GamePadGlyph {
                        visible: card.number === 1
                        anchors.verticalCenter: parent.verticalCenter
                        screen: card.colors.accent
                    }
                    ProGlyph {
                        visible: card.number !== 1
                        anchors.verticalCenter: parent.verticalCenter
                    }
                }

                Text {
                    Layout.fillWidth: true
                    text: card.hasPhone ? card.info.phoneName
                        : card.info.controllerName ? card.info.controllerName
                        : qsTr("Keyboard")
                    font.pixelSize: Theme.fontBody
                    font.bold: true
                    color: Theme.text
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                }

                Text {
                    Layout.fillWidth: true
                    text: card.number !== 1 ? qsTr("Pro Controller")
                        : card.hasPhone ? qsTr("Mobile GamePad · screen and touch")
                        : card.info.controllerName ? qsTr("GamePad buttons and sticks")
                        : qsTr("Plug in a controller or pair a phone")
                    font.pixelSize: 13
                    color: Theme.textMuted
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                }

                Item { Layout.fillHeight: true }

                // What else plays as player 1.
                Flow {
                    Layout.fillWidth: true
                    visible: card.number === 1
                    spacing: Theme.space1
                    Repeater {
                        model: [card.hasPhone && card.info.controllerName ? card.info.controllerName : "",
                                card.hasPhone || card.info.controllerName ? qsTr("Keyboard") : ""].filter(name => name !== "")
                        Rectangle {
                            required property string modelData
                            width: Math.min(chipLabel.implicitWidth + 14, card.width - 2 * Theme.space3)
                            height: 22
                            radius: 11
                            color: Theme.surface
                            Text {
                                id: chipLabel
                                anchors.centerIn: parent
                                width: parent.width - 14
                                text: "+ " + parent.modelData
                                font.pixelSize: 12
                                color: Theme.text
                                elide: Text.ElideRight
                                horizontalAlignment: Text.AlignHCenter
                            }
                        }
                    }
                }
            }

            // An open seat.
            Column {
                anchors.centerIn: parent
                width: parent.width - 2 * Theme.space3
                spacing: Theme.space2
                visible: !card.occupied

                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: qsTr("PLAYER %1").arg(card.number)
                    font.pixelSize: 13
                    font.bold: true
                    font.letterSpacing: 0.6
                    color: Theme.textMuted
                }
                Rectangle {
                    anchors.horizontalCenter: parent.horizontalCenter
                    visible: card.inviting
                    width: 32
                    height: 32
                    radius: 16
                    color: Theme.text
                    Text {
                        anchors.centerIn: parent
                        text: "A"
                        font.pixelSize: 15
                        font.bold: true
                        color: Theme.surface
                    }
                }
                Text {
                    width: parent.width
                    text: tab.moving ? qsTr("Move here") : card.inviting ? qsTr("Press A on a controller to join") : qsTr("Open seat")
                    font.pixelSize: 13
                    color: Theme.textMuted
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                }
            }

            // Mouse: leave the seat.
            Rectangle {
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.margins: Theme.space2
                width: leaveText.implicitWidth + 16
                height: 26
                radius: 13
                visible: card.controllerId !== "" && !tab.moving && (seatMouse.containsMouse || card.activeFocus)
                color: leaveMouse.containsMouse ? Theme.surfaceHover : Theme.surface
                Text {
                    id: leaveText
                    anchors.centerIn: parent
                    text: qsTr("Leave")
                    font.pixelSize: 12
                    color: Theme.text
                }
                MouseArea {
                    id: leaveMouse
                    anchors.fill: parent
                    hoverEnabled: true
                    cursorShape: Qt.PointingHandCursor
                    onClicked: card.leaveSeat()
                }
                z: 2
            }

            MouseArea {
                id: seatMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: card.controllerId !== "" || tab.moving ? Qt.PointingHandCursor : Qt.ArrowCursor
                onClicked: {
                    card.forceActiveFocus()
                    if (!tab.moving) tab.pickUp(card.number)
                    else if (tab.movingId === card.controllerId) tab.finishMove()
                    else {
                        tab.moveTo(card.number)
                        tab.finishMove()
                    }
                }
            }
        }

        FocusRing {
            anchors.fill: body
            shown: card.activeFocus && !card.held
            cornerRadius: Theme.radiusMedium
        }
    }

    // Seat choice of one controller: Left and Right change it at once.
    component SeatPicker: FocusScope {
        id: picker
        required property string deviceId
        required property int seat
        readonly property var order: [1, 2, 3, 4, 5, 0]

        function choose(next) {
            if (next === seat) return
            PlayerSeats.assign(deviceId, next)
            MenuAudio.play("move")
            Qt.callLater(() => deviceList.focusDevice(deviceId))
        }

        activeFocusOnTab: true
        implicitWidth: chips.implicitWidth
        implicitHeight: 34

        Keys.onLeftPressed: {
            const at = order.indexOf(seat)
            if (at > 0) choose(order[at - 1])
        }
        Keys.onRightPressed: {
            const at = order.indexOf(seat)
            if (at < order.length - 1) choose(order[at + 1])
        }

        Row {
            id: chips
            spacing: Theme.space1
            Repeater {
                model: picker.order
                Rectangle {
                    required property int modelData
                    readonly property bool chosen: modelData === picker.seat
                    width: 30
                    height: 30
                    radius: Theme.radiusSmall
                    color: chosen ? (modelData ? Theme.player(modelData).accent : Theme.borderControl)
                         : chipMouse.containsMouse ? Theme.surfaceHover : Theme.surfaceMuted
                    Behavior on color { ColorAnimation { duration: Theme.durationFast } }
                    Text {
                        anchors.centerIn: parent
                        text: parent.modelData ? parent.modelData : "–"
                        font.pixelSize: 13
                        font.bold: parent.chosen
                        color: parent.chosen ? (parent.modelData ? Theme.player(parent.modelData).onAccent : Theme.surface) : Theme.textMuted
                    }
                    MouseArea {
                        id: chipMouse
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: {
                            picker.forceActiveFocus()
                            picker.choose(parent.modelData)
                        }
                    }
                }
            }
        }

        FocusRing {
            anchors.fill: chips
            shown: picker.activeFocus
        }
    }

    SettingsCard {
        Layout.fillWidth: true
        highlighted: tab.moving

        ColumnLayout {
            Layout.fillWidth: true
            spacing: Theme.space1

            Text {
                text: qsTr("Players")
                font.pixelSize: Theme.fontSubtitle
                font.bold: true
                color: Theme.text
            }
            Text {
                Layout.fillWidth: true
                text: qsTr("Player 1 holds the GamePad: the phone app, the keyboard and one controller share it. Players 2 to 5 are Pro Controllers in the game.")
                font.pixelSize: Theme.fontCaption
                color: Theme.textMuted
                wrapMode: Text.WordWrap
            }
        }

        SettingsToggleRow {
            id: autoSeatRow
            Layout.fillWidth: true
            label: qsTr("Seat new controllers automatically")
            description: qsTr("Off: a controller waits until you press A on it here.")
            checked: PlayerSeats.autoSeat
            onToggled: PlayerSeats.autoSeat = checked
        }

        GridLayout {
            id: seatGrid
            Layout.fillWidth: true
            Layout.topMargin: Theme.space1
            columns: width >= 760 ? 5 : 3
            columnSpacing: Theme.space3
            rowSpacing: Theme.space3

            SeatCard { id: seat1; number: 1 }
            SeatCard { id: seat2; number: 2 }
            SeatCard { id: seat3; number: 3 }
            SeatCard { id: seat4; number: 4 }
            SeatCard { id: seat5; number: 5 }
        }

        Flow {
            Layout.fillWidth: true
            spacing: Theme.space4
            Hint { key: "A"; text: tab.moving ? qsTr("Drop here") : qsTr("Pick up a player") }
            Row {
                spacing: Theme.space2
                KeyChip { label: "←" }
                Hint { key: "→"; text: tab.moving ? qsTr("Move") : qsTr("Seats") }
            }
            Hint { key: tab.moving ? "B" : "X"; text: tab.moving ? qsTr("Cancel") : qsTr("Leave seat") }
        }
    }

    SettingsCard {
        id: deviceList
        Layout.fillWidth: true
        title: qsTr("Devices")

        function firstFocusable() {
            for (let i = 0; i < deviceRows.count; ++i) {
                const row = deviceRows.itemAt(i)
                if (row && row.picker) return row.picker
            }
            return null
        }
        // The list is rebuilt when a seat changes: put focus back on the device just moved.
        function focusDevice(id) {
            for (let i = 0; i < deviceRows.count; ++i) {
                const row = deviceRows.itemAt(i)
                if (row && row.deviceId === id && row.picker) row.picker.forceActiveFocus()
            }
        }

        Text {
            Layout.fillWidth: true
            visible: !PlayerSeats.devices.some(device => device.kind === "controller")
            text: qsTr("No controller connected. Plug one in: it takes the next open seat.")
            font.pixelSize: Theme.fontBody
            color: Theme.textMuted
            wrapMode: Text.WordWrap
        }

        Repeater {
            id: deviceRows
            model: PlayerSeats.devices

            RowLayout {
                id: deviceRow
                required property var modelData
                required property int index
                readonly property string deviceId: modelData.id
                readonly property Item picker: pickerLoader.item

                Layout.fillWidth: true
                spacing: Theme.space3

                Rectangle {
                    Layout.preferredWidth: 40
                    Layout.preferredHeight: 40
                    radius: Theme.radiusSmall
                    color: Theme.surfaceMuted
                    MenuIcon {
                        anchors.centerIn: parent
                        color: Theme.text
                        path: deviceRow.modelData.kind === "phone" ? Theme.iconPhone
                            : deviceRow.modelData.kind === "keyboard" ? "M3 7 h18 v10 H3 Z M6.5 10 h1 M10 10 h1 M13.5 10 h1 M17 10 h0.5 M7.5 14 h9"
                            : Theme.iconTest
                    }
                    Rectangle {
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.margins: -3
                        width: 10
                        height: 10
                        radius: 5
                        visible: deviceRow.modelData.kind === "controller"
                        color: Theme.success
                        opacity: 0.35
                        SequentialAnimation on opacity {
                            id: rowBlink
                            running: false
                            NumberAnimation { to: 1; duration: 40 }
                            NumberAnimation { to: 0.35; duration: 420 }
                        }
                        Connections {
                            target: tab
                            function onActivity(device) { if (device === deviceRow.deviceId) rowBlink.restart() }
                        }
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: 2
                    Text {
                        Layout.fillWidth: true
                        text: deviceRow.modelData.name
                        font.pixelSize: Theme.fontBody
                        font.bold: true
                        color: Theme.text
                        elide: Text.ElideRight
                    }
                    Text {
                        Layout.fillWidth: true
                        text: deviceRow.modelData.kind === "phone" ? qsTr("Mobile GamePad · always player 1")
                            : deviceRow.modelData.kind === "keyboard" ? qsTr("Always player 1")
                            : deviceRow.modelData.seat ? qsTr("Player %1").arg(deviceRow.modelData.seat)
                            : qsTr("Not playing · menus only")
                        font.pixelSize: Theme.fontCaption
                        color: deviceRow.modelData.seat ? Theme.player(deviceRow.modelData.seat).accent : Theme.textMuted
                        elide: Text.ElideRight
                    }
                }

                Loader {
                    id: pickerLoader
                    active: deviceRow.modelData.kind === "controller"
                    sourceComponent: Component {
                        SeatPicker {
                            deviceId: deviceRow.modelData.id
                            seat: deviceRow.modelData.seat
                        }
                    }
                }

                // Phone and keyboard: player 1, fixed.
                Rectangle {
                    visible: deviceRow.modelData.kind !== "controller"
                    Layout.preferredWidth: 30
                    Layout.preferredHeight: 30
                    radius: Theme.radiusSmall
                    color: Theme.player(1).accent
                    Text {
                        anchors.centerIn: parent
                        text: "1"
                        font.pixelSize: 13
                        font.bold: true
                        color: Theme.player(1).onAccent
                    }
                }
            }
        }
    }
}
