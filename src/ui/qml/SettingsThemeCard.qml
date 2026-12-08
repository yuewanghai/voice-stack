import QtQuick

Rectangle {
    id: root

    property string themeKey
    property string label
    property bool selected: false
    signal activated()

    width: 186
    height: 118
    radius: 14
    color: selected ? "#F0F4FF" : "#FAFBFD"
    border.width: selected ? 2 : 1
    border.color: selected ? "#4D6BFE" : "#E6E9EF"

    Rectangle {
        id: preview
        x: 14
        y: 14
        width: parent.width - 28
        height: 54
        radius: themeKey === "classic" ? 10 : themeKey === "ribbon" ? 18 : 12
        color: "#FFFFFF"
        border.width: themeKey === "classic" ? 1 : 0
        border.color: "#E2E6EE"
        clip: true

        Rectangle {
            visible: root.themeKey === "ribbon"
            anchors.fill: parent
            radius: preview.radius
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#FBFFFF" }
                GradientStop { position: 0.55; color: "#F2FAFF" }
                GradientStop { position: 1.0; color: "#E8F4FF" }
            }
        }

        Rectangle {
            visible: root.themeKey === "aurora"
            anchors.fill: parent
            radius: preview.radius
            gradient: Gradient {
                GradientStop { position: 0.0; color: "#F8F6FF" }
                GradientStop { position: 0.5; color: "#F2F8FF" }
                GradientStop { position: 1.0; color: "#EAF6FF" }
            }
        }

        // classic：白底胶囊 + 左侧状态点 + 三段文字线
        Rectangle {
            visible: root.themeKey === "classic"
            x: 14
            y: 22
            width: 6
            height: 6
            radius: 3
            color: "#4D6BFE"
        }
        Row {
            visible: root.themeKey === "classic"
            x: 28
            y: 18
            spacing: 5
            Repeater {
                model: [22, 38, 30]
                Rectangle {
                    width: modelData
                    height: 3
                    radius: 1.5
                    color: "#C9D0DC"
                }
            }
        }
        Row {
            visible: root.themeKey === "classic"
            x: 28
            y: 27
            spacing: 3
            Repeater {
                model: 4
                Rectangle {
                    width: 9
                    height: 3
                    radius: 1.5
                    color: "#DDE3EC"
                }
            }
        }

        // ribbon：磨砂浅蓝底 + 蓝青连续波形
        Row {
            visible: root.themeKey === "ribbon"
            anchors.centerIn: parent
            spacing: 4
            Repeater {
                model: 18
                Rectangle {
                    width: 3
                    height: 5 + Math.abs(Math.sin(index * 0.7)) * 22
                    radius: 1.5
                    color: Qt.rgba(0.25 + index * 0.012, 0.45 + index * 0.018, 0.96, 0.92)
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
        }

        // aurora：浅色玻璃面 + 蓝紫渐变边 + 状态圆环
        Rectangle {
            visible: root.themeKey === "aurora"
            anchors.fill: parent
            anchors.margins: 1
            radius: parent.radius - 1
            color: "transparent"
            border.width: 1
            border.color: "#B9C8FF"
        }
        Rectangle {
            visible: root.themeKey === "aurora"
            x: 18
            y: 18
            width: 18
            height: 18
            radius: 9
            color: "transparent"
            border.width: 2
            border.color: "#6B7CFF"
            Rectangle {
                anchors.centerIn: parent
                width: 6
                height: 6
                radius: 3
                color: "#42C4C8"
            }
        }
        Row {
            visible: root.themeKey === "aurora"
            x: 46
            y: 27
            spacing: 3
            Repeater {
                model: 12
                Rectangle {
                    width: 2
                    height: 3 + Math.abs(Math.cos(index * 0.9)) * 10
                    radius: 1
                    color: Qt.rgba(0.36, 0.48, 0.98, 0.7)
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
        }
    }

    Text {
        anchors.left: parent.left
        anchors.leftMargin: 14
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 12
        text: root.label
        color: root.selected ? "#3D5AFE" : "#4E5969"
        font.pixelSize: 13
        font.weight: root.selected ? Font.DemiBold : Font.Normal
    }

    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: root.activated()
    }
}
