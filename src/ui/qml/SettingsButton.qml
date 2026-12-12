import QtQuick
import "Theme.js" as Theme

Rectangle {
    id: root

    property string label
    property bool primary: false
    property bool interactive: true
    property string accessibleName: ""
    property string accessibleDescription: ""
    signal activated()

    activeFocusOnTab: interactive
    Accessible.role: Accessible.Button
    Accessible.name: root.accessibleName.length > 0 ? root.accessibleName : root.label
    Accessible.description: root.accessibleDescription
    Accessible.focusable: root.interactive
    Accessible.focused: root.activeFocus

    Keys.onSpacePressed: {
        if (root.interactive) {
            root.activated()
            event.accepted = true
        }
    }
    Keys.onReturnPressed: {
        if (root.interactive) {
            root.activated()
            event.accepted = true
        }
    }

    width: Math.max(96, labelText.implicitWidth + 32)
    height: 40
    radius: 10
    color: !interactive ? Theme.dividerSoft
         : primary ? Theme.accent
         : Theme.surface
    border.width: primary ? 0 : 1
    border.color: Theme.borderStrong
    opacity: interactive ? 1.0 : 0.6

    Text {
        id: labelText
        anchors.centerIn: parent
        text: root.label
        color: !root.interactive ? Theme.disabled
             : root.primary ? Theme.surface
             : Theme.body
        font.pixelSize: Theme.fontBody
        font.weight: root.primary ? Font.DemiBold : Font.Normal
    }

    Rectangle {
        anchors.fill: parent
        anchors.margins: -2
        radius: root.radius + 2
        color: "transparent"
        border.width: 2
        border.color: Theme.focus
        visible: root.activeFocus
    }

    MouseArea {
        id: mouse
        anchors.fill: parent
        enabled: root.interactive
        cursorShape: root.interactive ? Qt.PointingHandCursor : Qt.ArrowCursor
        onClicked: {
            root.forceActiveFocus()
            root.activated()
        }
    }
}
