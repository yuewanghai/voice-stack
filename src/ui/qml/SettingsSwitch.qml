import QtQuick
import "Theme.js" as Theme

Rectangle {
    id: root

    property bool checked: false
    property string accessibleName: ""
    signal toggled()

    width: 44
    height: 24
    radius: 12
    color: checked ? Theme.accent : Theme.switchOff
    activeFocusOnTab: true

    Accessible.role: Accessible.CheckBox
    Accessible.name: root.accessibleName
    Accessible.description: root.checked ? "已开启" : "已关闭"
    Accessible.checkable: true
    Accessible.checked: root.checked
    Accessible.focusable: true
    Accessible.focused: root.activeFocus

    Keys.onSpacePressed: { root.toggled(); event.accepted = true }
    Keys.onReturnPressed: { root.toggled(); event.accepted = true }

    Rectangle {
        width: 20
        height: 20
        radius: 10
        y: 2
        x: root.checked ? root.width - 22 : 2
        color: Theme.surface

        Behavior on x {
            NumberAnimation { duration: 120; easing.type: Easing.OutCubic }
        }
    }

    Rectangle {
        anchors.fill: parent
        anchors.margins: -3
        radius: root.radius + 3
        color: "transparent"
        border.width: 2
        border.color: Theme.focus
        visible: root.activeFocus
    }

    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: {
            root.forceActiveFocus()
            root.toggled()
        }
    }
}
