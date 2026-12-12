import QtQuick

Rectangle {
    id: root

    property string label
    property string iconKind
    property bool selected: false
    signal activated()

    width: parent ? parent.width : 150
    height: 44
    radius: 10
    color: selected ? "#EEF2FF" : hoverArea.containsMouse ? "#F5F7FB" : "transparent"

    SettingsIcon {
        x: 12
        anchors.verticalCenter: parent.verticalCenter
        kind: root.iconKind
        color: root.selected ? "#3D5AFE" : "#8A94A6"
    }

    Text {
        anchors.left: parent.left
        anchors.leftMargin: 42
        anchors.right: parent.right
        anchors.rightMargin: 8
        anchors.verticalCenter: parent.verticalCenter
        text: root.label
        color: root.selected ? "#3D5AFE" : "#4E5969"
        font.pixelSize: 13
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
