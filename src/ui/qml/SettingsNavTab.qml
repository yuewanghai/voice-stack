import QtQuick
import "Theme.js" as Theme

Rectangle {
    id: root

    property string label
    property string iconKind
    property bool selected: false
    signal activated()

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

    MouseArea {
        id: hoverArea
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: root.activated()
    }
}
