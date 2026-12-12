import QtQuick
import "Theme.js" as Theme

Rectangle {
    id: root

    property bool checked: false
    signal toggled()

    width: 40
    height: 22
    radius: 11
    color: checked ? Theme.accent : Theme.switchOff

    Rectangle {
        width: 18
        height: 18
        radius: 9
        y: 2
        x: root.checked ? root.width - 20 : 2
        color: Theme.surface

        Behavior on x {
            NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
        }
    }

    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: root.toggled()
    }
}
