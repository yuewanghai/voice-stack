import QtQuick
import "Theme.js" as Theme

// 极简光带：磨砂白底 + 蓝青连续波形，弱化边框和计时。
Item {
    id: root

    property var controller
    property string state: controller ? controller.state : "Idle"
    property string partialText: controller ? controller.partialText : ""
    property real level: controller ? controller.level : 0
    property int elapsedMs: controller ? controller.elapsedMs : 0
    property string errorText: controller ? controller.errorText : ""
    property string errorDetail: controller ? controller.errorDetail : ""
    property string errorAction: controller ? controller.errorAction : "None"

    width: card.width
    height: card.height
    visible: state !== "Idle" && state !== "Disabled" && state !== "Cancelling"

    function mmss(ms) {
        var total = Math.floor(ms / 1000)
        var m = Math.floor(total / 60)
        var s = total % 60
        return (m < 10 ? "0" : "") + m + ":" + (s < 10 ? "0" : "") + s
    }

    function waveColor(i, count) {
        var t = count > 1 ? i / (count - 1) : 0
        return Qt.rgba(0.30 + 0.03 * t,
                       0.42 + 0.36 * t,
                       0.996 - 0.15 * t,
                       1.0)
    }

    Rectangle {
        id: card
        width: root.state === "Error" ? 540 : 460
        height: root.state === "Error" ? 92 : 68
        radius: root.state === "Error" ? 26 : 34
        border.width: 1
        border.color: root.state === "Error" ? "#F0D8CF" : "#DCE7F6"
        clip: true
        gradient: Gradient {
            GradientStop { position: 0.0; color: root.state === "Error" ? "#FFFAF7" : "#FAFDFF" }
            GradientStop { position: 0.55; color: root.state === "Error" ? "#FFF5EF" : "#F3F9FF" }
            GradientStop { position: 1.0; color: root.state === "Error" ? "#FFF0E8" : "#EAF4FF" }
        }

        Behavior on width { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }
        Behavior on height { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }


        Rectangle {
            id: dot
            width: 8
            height: 8
            radius: 4
            color: root.state === "Recording" ? "#F54A45"
                 : root.state === "Error" ? "#FF8800"
                 : Theme.accent
            anchors.left: parent.left
            anchors.leftMargin: 18
            anchors.verticalCenter: parent.verticalCenter

            SequentialAnimation on opacity {
                running: root.state === "Recording" || root.state === "Arming"
                loops: 3
                NumberAnimation { to: 0.35; duration: 520 }
                NumberAnimation { to: 1.0; duration: 520 }
            }
        }

        Text {
            id: title
            anchors.left: dot.right
            anchors.leftMargin: 10
            anchors.top: parent.top
            anchors.topMargin: root.state === "Error" ? 14 : 11
            text: root.state === "Arming" ? "正在听"
                : root.state === "Recording" ? "正在听"
                : root.state === "Finalizing" ? "正在识别…"
                : root.state === "Error" ? root.errorText
                : "语音输入"
            color: Theme.ink
            font.pixelSize: 14
            font.weight: Font.DemiBold
            elide: Text.ElideRight
            width: root.state === "Error" ? parent.width - 70 : parent.width - 110
        }

        Text {
            id: timer
            anchors.right: parent.right
            anchors.rightMargin: 18
            anchors.top: parent.top
            anchors.topMargin: 12
            visible: root.state === "Recording" || root.state === "Finalizing"
            text: mmss(root.elapsedMs)
            color: Theme.muted
            font.pixelSize: 11
            font.family: "monospace"
        }

        Row {
            id: wave
            anchors.left: parent.left
            anchors.leftMargin: 36
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 11
            spacing: 2
            visible: (root.state === "Recording" || root.state === "Arming")

            Repeater {
                model: 22
                Rectangle {
                    property real lit: Math.max(0, Math.min(1, root.level * 2.2 - index))
                    property color baseColor: root.waveColor(index, 22)
                    width: 2
                    radius: 1
                    height: 3 + Math.abs(Math.sin(index * 0.62)) * 14 + lit * 7
                    color: lit > 0
                           ? Qt.rgba(baseColor.r, baseColor.g, baseColor.b, 0.30 + 0.70 * lit)
                           : "#DDE7F5"
                    anchors.bottom: parent.bottom
                }
            }
        }

        TailText {
            id: partial
            anchors.left: wave.right
            anchors.leftMargin: 12
            anchors.right: parent.right
            anchors.rightMargin: 80
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 8
            value: root.partialText.length > 0 ? root.partialText : "说完松开按键"
            color: root.partialText.length > 0 ? Theme.bodySecondary : Theme.placeholder
            fadeColor: "#F5FAFF"
            pixelSize: 15
            fontWeight: Font.Medium
            visible: root.state === "Recording" || root.state === "Arming"
                     || (root.state === "Finalizing" && root.partialText.length > 0)
        }

        Text {
            id: detail
            anchors.left: parent.left
            anchors.leftMargin: 37
            anchors.right: parent.right
            anchors.rightMargin: 18
            anchors.top: title.bottom
            anchors.topMargin: 6
            text: root.errorDetail.length > 0 ? root.errorDetail : " "
            color: Theme.muted
            font.pixelSize: 11
            elide: Text.ElideRight
            visible: root.state === "Error"
        }

        Row {
            id: actions
            anchors.right: parent.right
            anchors.rightMargin: 14
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 12
            spacing: 8
            visible: root.state === "Error"

            Rectangle {
                width: 58
                height: 28
                radius: 14
                color: "#F3F7FD"
                visible: root.errorAction === "Copy" || root.errorAction === "Retry"
                Text { anchors.centerIn: parent; text: root.errorAction === "Retry" ? "重试" : "复制"; color: Theme.accent; font.pixelSize: 12 }
                MouseArea {
                    anchors.fill: parent
                    onClicked: root.errorAction === "Retry" ? controller.retryDelivery() : controller.copyCurrentText()
                }
            }

            Rectangle {
                width: 58
                height: 28
                radius: 14
                color: "#F3F7FD"
                visible: root.errorAction === "OpenSettings"
                Text { anchors.centerIn: parent; text: "设置"; color: Theme.accent; font.pixelSize: 12 }
                MouseArea { anchors.fill: parent; onClicked: { if (controller.openSettings()) controller.dismissError() } }
            }

            Rectangle {
                width: 58
                height: 28
                radius: 14
                color: Theme.accent
                Text { anchors.centerIn: parent; text: root.errorAction === "Check" ? "知道了" : "关闭"; color: Theme.surface; font.pixelSize: 12 }
                MouseArea { anchors.fill: parent; onClicked: controller.dismissError() }
            }
        }
    }
}
