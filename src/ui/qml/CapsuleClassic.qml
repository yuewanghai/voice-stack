import QtQuick
import "Theme.js" as Theme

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
    property string deliveryOutcome: controller ? controller.deliveryOutcome : "None"
    property string targetApp: controller ? controller.targetApp : ""

    width: card.width
    height: card.height
    visible: state !== "Idle" && state !== "Disabled" && state !== "Cancelling"

    function mmss(ms) {
        var total = Math.floor(ms / 1000)
        var m = Math.floor(total / 60)
        var s = total % 60
        return (m < 10 ? "0" : "") + m + ":" + (s < 10 ? "0" : "") + s
    }

    Rectangle {
        id: card
        // 正常态固定 460×68：状态切换只换内容，不再改窗口尺寸/输入 mask。
        width: root.state === "Error" ? 540 : 460
        height: root.state === "Error" ? 92 : 68
        radius: 12
        color: Theme.surface
        border.color: Theme.border
        border.width: 1
        clip: true

        Behavior on width { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }
        Behavior on height { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }

        // 左侧状态标识
        Rectangle {
            id: dot
            width: 9
            height: 9
            radius: 4.5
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
            anchors.topMargin: root.state === "Error" ? 14 : 13
            text: root.state === "Arming" ? "正在听"
                : root.state === "Recording" ? "正在听"
                : root.state === "Finalizing" ? "正在识别…"
                : root.state === "Error" ? root.errorText
                : "语音输入"
            color: root.state === "Error" ? Theme.ink : Theme.ink
            font.pixelSize: 14
            font.weight: Font.DemiBold
            elide: Text.ElideRight
            width: root.state === "Error" ? parent.width - 70 : Math.min(260, parent.width - 100)
        }

        Text {
            id: timer
            anchors.right: parent.right
            anchors.rightMargin: 18
            anchors.verticalCenter: dot.verticalCenter
            visible: root.state === "Recording" || root.state === "Finalizing"
            text: mmss(root.elapsedMs)
            color: Theme.bodySecondary
            font.pixelSize: 12
            font.family: "monospace"
        }


        Row {
            id: meter
            anchors.left: parent.left
            anchors.leftMargin: 37
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 14
            spacing: 3
            visible: root.state === "Recording" || root.state === "Arming"

            Repeater {
                model: 12
                Rectangle {
                    property real lit: Math.max(0, Math.min(1, root.level * 1.2 - index))
                    width: 3
                    height: 4 + index * 1.8 + lit * 7
                    radius: 1.5
                    color: lit > 0
                           ? Qt.rgba(77 / 255, 107 / 255, 254 / 255, 0.25 + 0.75 * lit)
                           : Theme.border
                    anchors.bottom: parent.bottom
                }
            }
        }

        TailText {
            id: partial
            anchors.left: meter.right
            anchors.leftMargin: 12
            anchors.right: timer.left
            anchors.rightMargin: 8
            anchors.verticalCenter: meter.verticalCenter
            value: root.partialText.length > 0 ? root.partialText : "说完松开按键"
            color: root.partialText.length > 0 ? Theme.bodySecondary : Theme.muted
            fadeColor: Theme.surface
            pixelSize: 15
            fontWeight: Font.Medium
            visible: root.state === "Recording" || root.state === "Arming"
                     || (root.state === "Finalizing" && root.partialText.length > 0)
        }

        // 错误详情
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
                radius: 7
                color: Theme.hover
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
                radius: 7
                color: Theme.hover
                visible: root.errorAction === "OpenSettings"
                Text { anchors.centerIn: parent; text: "设置"; color: Theme.accent; font.pixelSize: 12 }
                MouseArea { anchors.fill: parent; onClicked: { if (controller.openSettings()) controller.dismissError() } }
            }

            Rectangle {
                width: 58
                height: 28
                radius: 7
                color: Theme.accent
                Text { anchors.centerIn: parent; text: root.errorAction === "Check" ? "知道了" : "关闭"; color: Theme.surface; font.pixelSize: 12 }
                MouseArea { anchors.fill: parent; onClicked: controller.dismissError() }
            }
        }
    }
}
