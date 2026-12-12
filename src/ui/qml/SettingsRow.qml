import QtQuick
import "Theme.js" as Theme

Item {
    id: root

    property string iconKind
    property string label
    property string value
    property color valueColor: Theme.muted
    property color statusColor: "transparent"
    property bool showChevron: true
    property bool showSwitch: false
    property bool switchOn: false
    property bool last: false
    property string accessibleName: label
    signal activated()
    signal toggled()

    width: parent ? parent.width : 560
    height: 54
    activeFocusOnTab: !root.showSwitch

    Accessible.role: root.showSwitch ? Accessible.StaticText : Accessible.Button
    Accessible.name: root.accessibleName
    Accessible.description: root.value
    Accessible.focusable: !root.showSwitch
    Accessible.focused: root.activeFocus

    Keys.onSpacePressed: {
        if (root.showSwitch)
            root.toggled()
        else
            root.activated()
        event.accepted = true
    }
    Keys.onReturnPressed: {
        if (root.showSwitch)
            root.toggled()
        else
            root.activated()
        event.accepted = true
    }

    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: {
            root.forceActiveFocus()
            if (root.showSwitch)
                root.toggled()
            else
                root.activated()
        }
    }

    SettingsIcon {
        x: 18
        anchors.verticalCenter: parent.verticalCenter
        kind: root.iconKind
        color: Theme.muted
    }

    Text {
        anchors.left: parent.left
        anchors.leftMargin: 50
        anchors.verticalCenter: parent.verticalCenter
        width: Math.min(parent.width * 0.42, 240)
        text: root.label
        color: Theme.ink
        font.pixelSize: Theme.fontBody
        elide: Text.ElideRight
    }

    Row {
        anchors.right: parent.right
        anchors.rightMargin: 18
        anchors.verticalCenter: parent.verticalCenter
        spacing: 8

        Rectangle {
            width: 6
            height: 6
            radius: 3
            color: root.statusColor
            visible: root.statusColor !== "transparent"
            anchors.verticalCenter: parent.verticalCenter
        }

        Text {
            width: Math.min(implicitWidth, 270)
            text: root.value
            color: root.valueColor
            font.pixelSize: Theme.fontSmall
            elide: Text.ElideRight
            anchors.verticalCenter: parent.verticalCenter
        }

        Text {
            text: "›"
            color: Theme.chevron
            font.pixelSize: Theme.fontHeading
            visible: root.showChevron && !root.showSwitch
            anchors.verticalCenter: parent.verticalCenter
        }

        SettingsSwitch {
            visible: root.showSwitch
            checked: root.switchOn
            accessibleName: root.accessibleName
            anchors.verticalCenter: parent.verticalCenter
            onToggled: root.toggled()
        }
    }

    Rectangle {
        anchors.fill: parent
        anchors.margins: -2
        radius: 8
        color: "transparent"
        border.width: 2
        border.color: Theme.focus
        visible: root.activeFocus
    }

    Rectangle {
        x: 50
        anchors.bottom: parent.bottom
        width: parent.width - 68
        height: 1
        color: Theme.dividerSoft
        visible: !root.last
    }
}
