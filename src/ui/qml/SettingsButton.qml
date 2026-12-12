import QtQuick
import "Theme.js" as Theme

Rectangle {
    id: root

    property string label
    property bool primary: false
    property bool interactive: true
    signal activated()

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

    MouseArea {
        anchors.fill: parent
        enabled: root.interactive
        cursorShape: root.interactive ? Qt.PointingHandCursor : Qt.ArrowCursor
        onClicked: root.activated()
    }
}
