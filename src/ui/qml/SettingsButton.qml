import QtQuick

Rectangle {
    id: root

    property string label
    property bool primary: false
    property bool interactive: true
    signal activated()

    width: Math.max(96, labelText.implicitWidth + 32)
    height: 40
    radius: 10
    color: !interactive ? "#EEF1F5"
         : primary ? "#4D6BFE"
         : "#FFFFFF"
    border.width: primary ? 0 : 1
    border.color: "#D9DEE8"
    opacity: interactive ? 1.0 : 0.6

    Text {
        id: labelText
        anchors.centerIn: parent
        text: root.label
        color: !root.interactive ? "#9AA3B2"
             : root.primary ? "#FFFFFF"
             : "#3A4555"
        font.pixelSize: 13
        font.weight: root.primary ? Font.DemiBold : Font.Normal
    }

    MouseArea {
        anchors.fill: parent
        enabled: root.interactive
        cursorShape: root.interactive ? Qt.PointingHandCursor : Qt.ArrowCursor
        onClicked: root.activated()
    }
}
