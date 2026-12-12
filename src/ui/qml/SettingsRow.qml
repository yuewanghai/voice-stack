import QtQuick

Item {
    id: root

    property string iconKind
    property string label
    property string value
    property color valueColor: "#7A8494"
    property color statusColor: "transparent"
    property bool showChevron: true
    property bool showSwitch: false
    property bool switchOn: false
    property bool last: false
    signal activated()
    signal toggled()

    width: parent ? parent.width : 560
    height: 54

    MouseArea {
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: root.activated()
    }

    SettingsIcon {
        x: 18
        anchors.verticalCenter: parent.verticalCenter
        kind: root.iconKind
        color: "#7A8494"
    }

    Text {
        anchors.left: parent.left
        anchors.leftMargin: 50
        anchors.verticalCenter: parent.verticalCenter
        width: Math.min(parent.width * 0.42, 240)
        text: root.label
        color: "#1F2329"
        font.pixelSize: 13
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
            font.pixelSize: 12
            elide: Text.ElideRight
            anchors.verticalCenter: parent.verticalCenter
        }

        Text {
            text: "›"
            color: "#A0A8B5"
            font.pixelSize: 16
            visible: root.showChevron && !root.showSwitch
            anchors.verticalCenter: parent.verticalCenter
        }

        SettingsSwitch {
            visible: root.showSwitch
            checked: root.switchOn
            anchors.verticalCenter: parent.verticalCenter
            onToggled: root.toggled()
        }
    }

    Rectangle {
        x: 50
        anchors.bottom: parent.bottom
        width: parent.width - 68
        height: 1
        color: "#EEF1F5"
        visible: !root.last
    }
}
