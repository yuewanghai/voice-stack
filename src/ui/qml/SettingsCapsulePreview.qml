import QtQuick

Rectangle {
    id: root

    property string theme: "aurora"
    property string label: "就绪"

    width: 360
    height: 56
    radius: 28
    color: theme === "classic" ? "#FFFFFF" : "transparent"
    border.width: 1
    border.color: theme === "classic" ? "#DDE3EC" : theme === "ribbon" ? "#D4E8F6" : "#C7D2FF"

    gradient: theme === "classic" ? classicGradient : theme === "ribbon" ? ribbonGradient : auroraGradient

    Gradient {
        id: classicGradient
        GradientStop { position: 0.0; color: "#FFFFFF" }
        GradientStop { position: 1.0; color: "#FFFFFF" }
    }

    Gradient {
        id: ribbonGradient
        GradientStop { position: 0.0; color: "#FCFFFF" }
        GradientStop { position: 0.55; color: "#F0FAFF" }
        GradientStop { position: 1.0; color: "#E4F4FF" }
    }

    Gradient {
        id: auroraGradient
        GradientStop { position: 0.0; color: "#F8F5FF" }
        GradientStop { position: 0.5; color: "#F1F8FF" }
        GradientStop { position: 1.0; color: "#E8F8FF" }
    }

    Rectangle {
        x: 12
        anchors.verticalCenter: parent.verticalCenter
        width: 32
        height: 32
        radius: 16
        color: root.theme === "classic" ? "#F0F4FF" : "#FFFFFF"
        opacity: root.theme === "classic" ? 1.0 : 0.78

        SettingsIcon {
            anchors.centerIn: parent
            kind: "mic"
            color: "#4D6BFE"
        }
    }

    Text {
        x: 56
        anchors.verticalCenter: parent.verticalCenter
        text: root.label
        color: "#1F2329"
        font.pixelSize: 14
        font.weight: Font.DemiBold
    }

    Row {
        anchors.right: parent.right
        anchors.rightMargin: 20
        anchors.verticalCenter: parent.verticalCenter
        spacing: 3

        Repeater {
            model: 14
            Rectangle {
                width: 2
                height: 6 + Math.abs(Math.sin(index * 0.8 + 0.4)) * 18
                radius: 1
                color: root.theme === "classic" ? "#4D6BFE"
                     : root.theme === "ribbon" ? Qt.rgba(0.23, 0.48, 0.96, 0.9)
                     : Qt.rgba(0.35, 0.46, 0.98, 0.82)
                anchors.verticalCenter: parent.verticalCenter
            }
        }
    }
}
