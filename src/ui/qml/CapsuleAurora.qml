import QtQuick
import "Theme.js" as Theme

// 极光玻璃：浅色玻璃面 + 蓝紫渐变细边 + 状态圆环 + 微型频谱。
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

    function spectrumColor(i, count) {
        var t = count > 1 ? i / (count - 1) : 0
        return Qt.rgba(0.40 + 0.32 * t, 0.48 - 0.08 * t, 1.0, 0.9)
    }

    Rectangle {
        id: card
        width: root.state === "Error" ? 540 : 460
        height: root.state === "Error" ? 92 : 68
        radius: root.state === "Error" ? 24 : 20
        color: "transparent"
        clip: true

        Behavior on width { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }
        Behavior on height { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }

        // 外层渐变就是 1 px 边框。
        Rectangle {
            anchors.fill: parent
            radius: parent.radius
            gradient: Gradient {
                orientation: Gradient.Horizontal
                GradientStop {
                    position: 0.0
                    color: root.state === "Error" ? "#FFB38A" : "#7C8CFF"
                }
                GradientStop {
                    position: 0.55
                    color: root.state === "Error" ? "#FF8C7A" : "#9C8CFF"
                }
                GradientStop {
                    position: 1.0
                    color: root.state === "Error" ? "#FFC46B" : "#C28BFF"
                }
            }
        }

        Rectangle {
            id: surface
            anchors.fill: parent
            anchors.margins: 1
            radius: parent.radius - 1
            gradient: Gradient {
                GradientStop { position: 0.0; color: root.state === "Error" ? "#FFFDFC" : "#FDFEFF" }
                GradientStop { position: 0.60; color: root.state === "Error" ? "#FFFAF6" : "#F7FAFF" }
                GradientStop { position: 1.0; color: root.state === "Error" ? "#FFF3EB" : "#EEF3FF" }
            }

            // 很淡的极光带，不依赖实时模糊。
            Rectangle {
                anchors.left: parent.left
                anchors.top: parent.top
                anchors.leftMargin: 52
                anchors.topMargin: -18
                width: parent.width * 0.62
                height: 42
                radius: 21
                color: root.state === "Error" ? "#22FFB38A" : "#334D6BFE"
                opacity: 0.35
            }
        }

        Canvas {
            id: ring
            width: 20
            height: 20
            anchors.left: parent.left
            anchors.leftMargin: 15
            anchors.verticalCenter: parent.verticalCenter

            property string visualState: root.state
            onVisualStateChanged: requestPaint()

            onPaint: {
                var ctx = getContext("2d")
                ctx.clearRect(0, 0, width, height)
                ctx.beginPath()
                ctx.arc(10, 10, 8, 0, Math.PI * 2)
                ctx.lineWidth = 1.6
                ctx.strokeStyle = root.state === "Recording" ? "#6C7CFF"
                                : root.state === "Error" ? "#FF9A62"
                                : "#8D9CFF"
                ctx.stroke()
            }

            Rectangle {
                width: 4
                height: 4
                radius: 2
                anchors.centerIn: parent
                color: root.state === "Recording" ? "#F54A45"
                     : root.state === "Error" ? "#FF8800"
                     : "#6C7CFF"
            }

            SequentialAnimation on opacity {
                running: root.state === "Recording" || root.state === "Arming"
                loops: 3
                NumberAnimation { to: 0.40; duration: 560 }
                NumberAnimation { to: 1.0; duration: 560 }
            }
        }

        Text {
            id: title
            anchors.left: ring.right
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
            width: root.state === "Error" ? parent.width - 70 : 240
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
            id: spectrum
            anchors.right: timer.left
            anchors.rightMargin: 16
            anchors.verticalCenter: parent.verticalCenter
            spacing: 2
            visible: (root.state === "Recording" || root.state === "Arming")

            Repeater {
                model: 14
                Rectangle {
                    property real lit: Math.max(0, Math.min(1, root.level * 1.4 - index))
                    property color baseColor: root.spectrumColor(index, 14)
                    width: 2
                    radius: 1
                    height: 3 + Math.abs(Math.sin(index * 0.82 + 0.3)) * 12 + lit * 7
                    color: lit > 0
                           ? Qt.rgba(baseColor.r, baseColor.g, baseColor.b, 0.30 + 0.70 * lit)
                           : "#DFE6F5"
                    anchors.verticalCenter: parent.verticalCenter
                }
            }
        }

        TailText {
            id: partial
            anchors.left: ring.right
            anchors.leftMargin: 10
            anchors.right: spectrum.left
            anchors.rightMargin: 12
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 8
            value: root.partialText.length > 0 ? root.partialText : "说完松开按键"
            color: root.partialText.length > 0 ? Theme.bodySecondary : Theme.placeholder
            fadeColor: "#FDFEFF"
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
                color: "#F1F4FF"
                visible: root.errorAction === "Copy" || root.errorAction === "Retry"
                Text { anchors.centerIn: parent; text: root.errorAction === "Retry" ? "重试" : "复制"; color: "#5D6BFF"; font.pixelSize: 12 }
                MouseArea {
                    anchors.fill: parent
                    onClicked: root.errorAction === "Retry" ? controller.retryDelivery() : controller.copyCurrentText()
                }
            }

            Rectangle {
                width: 58
                height: 28
                radius: 14
                color: "#F1F4FF"
                visible: root.errorAction === "OpenSettings"
                Text { anchors.centerIn: parent; text: "设置"; color: "#5D6BFF"; font.pixelSize: 12 }
                MouseArea { anchors.fill: parent; onClicked: { if (controller.openSettings()) controller.dismissError() } }
            }

            Rectangle {
                width: 58
                height: 28
                radius: 14
                gradient: Gradient {
                    orientation: Gradient.Horizontal
                    GradientStop { position: 0.0; color: "#5D6BFF" }
                    GradientStop { position: 1.0; color: "#9C7BFF" }
                }
                Text { anchors.centerIn: parent; text: root.errorAction === "Check" ? "知道了" : "关闭"; color: Theme.surface; font.pixelSize: 12 }
                MouseArea { anchors.fill: parent; onClicked: controller.dismissError() }
            }
        }
    }
}
