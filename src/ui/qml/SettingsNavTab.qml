import QtQuick
import "Theme.js" as Theme

Rectangle {
    id: root

    property string label
    property string iconKind
    property bool selected: false
    signal activated()

    activeFocusOnTab: true
    Accessible.role: Accessible.PageTab
    Accessible.name: root.label
    Accessible.selected: root.selected
    Accessible.description: root.selected ? "当前页" : "切换到" + root.label
    Accessible.focusable: true
    Accessible.focused: root.activeFocus

    Keys.onSpacePressed: { root.activated(); event.accepted = true }
    Keys.onReturnPressed: { root.activated(); event.accepted = true }

    width: parent ? parent.width : 150
    height: 44
    radius: 10
    color: selected ? Theme.accentSoft : hoverArea.containsMouse ? Theme.hover : "transparent"

    SettingsIcon {
        x: 12
        anchors.verticalCenter: parent.verticalCenter
        kind: root.iconKind
        color: root.selected ? Theme.accent : Theme.muted
    }

    Text {
        anchors.left: parent.left
        anchors.leftMargin: 42
        anchors.right: parent.right
        anchors.rightMargin: 8
        anchors.verticalCenter: parent.verticalCenter
        text: root.label
        color: root.selected ? Theme.accent : Theme.bodySecondary
        font.pixelSize: Theme.fontBody
        font.weight: root.selected ? Font.DemiBold : Font.Normal
        elide: Text.ElideRight
    }

    Rectangle {
        anchors.fill: parent
        radius: root.radius
        color: "transparent"
        border.width: 2
        border.color: Theme.focus
        visible: root.activeFocus
    }

    MouseArea {
        id: hoverArea
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: {
            root.forceActiveFocus()
            root.activated()
        }
    }
}
