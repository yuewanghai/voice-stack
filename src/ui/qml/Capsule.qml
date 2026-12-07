import QtQuick

Item {
    id: root

    property var controller
    property string state: controller ? controller.state : "Idle"
    property string partialText: controller ? controller.partialText : ""
    property int level: controller ? controller.level : 0
    property int elapsedMs: controller ? controller.elapsedMs : 0
    property string errorText: controller ? controller.errorText : ""
    property string errorDetail: controller ? controller.errorDetail : ""
    property string errorAction: controller ? controller.errorAction : "None"
    property string deliveryOutcome: controller ? controller.deliveryOutcome : "None"
    property string targetApp: controller ? controller.targetApp : ""

    width: card.width
    height: card.height
    visible: state !== "Idle" && state !== "Disabled"

    function mmss(ms) {
        var total = Math.floor(ms / 1000)
        var m = Math.floor(total / 60)
        var s = total % 60
        return (m < 10 ? "0" : "") + m + ":" + (s < 10 ? "0" : "") + s
    }

    Rectangle {
        id: card
        width: root.state === "Error" ? 540 : (root.state === "Recording" || root.state === "Finalizing" ? 460 : 380)
        height: root.state === "Error" ? 92 : 68
        radius: 12
        color: "#FFFFFF"
        border.color: "#E5E7EB"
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
                 : "#4D6BFE"
            anchors.left: parent.left
            anchors.leftMargin: 18
            anchors.verticalCenter: parent.verticalCenter

            SequentialAnimation on opacity {
                running: root.state === "Recording" || root.state === "Arming"
                loops: Animation.Infinite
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
            text: root.state === "Arming" ? "正在连接…"
                : root.state === "Recording" ? "正在听"
                : root.state === "Finalizing" ? "正在收尾…"
                : root.state === "Cancelling" ? "正在取消…"
                : root.state === "Error" ? root.errorText
                : "语音输入"
            color: root.state === "Error" ? "#1F2329" : "#1F2329"
            font.pixelSize: 14
            font.weight: Font.DemiBold
            elide: Text.ElideRight
            width: root.state === "Error" ? parent.width - 70 : Math.min(260, parent.width - 100)
        }

        Text {
            id: timer
            anchors.right: parent.right
            anchors.rightMargin: 60
            anchors.verticalCenter: dot.verticalCenter
            visible: root.state === "Recording" || root.state === "Finalizing"
            text: mmss(root.elapsedMs)
            color: "#646A73"
            font.pixelSize: 12
            font.family: "monospace"
        }

        Text {
            id: cancelAction
            anchors.right: parent.right
            anchors.rightMargin: 16
            anchors.verticalCenter: dot.verticalCenter
            text: "取消"
            color: "#8F959E"
            font.pixelSize: 12
            visible: root.state === "Recording" || root.state === "Arming"
            MouseArea {
                anchors.fill: parent
                cursorShape: Qt.PointingHandCursor
                onClicked: controller.onCancel()
            }
        }

        Row {
            id: meter
            anchors.left: parent.left
            anchors.leftMargin: 37
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 14
            spacing: 3
            visible: root.state === "Recording"

            Repeater {
                model: 12
                Rectangle {
                    width: 3
                    height: 4 + index * 1.8
                    radius: 1.5
                    color: index < root.level ? "#4D6BFE" : "#E5E7EB"
                    anchors.bottom: parent.bottom
                }
            }
        }

        Text {
            id: partial
            anchors.left: meter.right
            anchors.leftMargin: 12
            anchors.right: parent.right
            anchors.rightMargin: 18
            anchors.verticalCenter: meter.verticalCenter
            text: root.partialText.length > 0 ? root.partialText : "说完松开按键"
            color: root.partialText.length > 0 ? "#646A73" : "#8F959E"
            font.pixelSize: 12
            elide: Text.ElideRight
            visible: root.state === "Recording" || root.state === "Finalizing" || root.state === "Arming"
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
            color: "#8F959E"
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
                color: "#F2F5FA"
                visible: root.errorAction === "Copy" || root.errorAction === "Retry"
                Text { anchors.centerIn: parent; text: root.errorAction === "Retry" ? "重试" : "复制"; color: "#4D6BFE"; font.pixelSize: 12 }
                MouseArea {
                    anchors.fill: parent
                    onClicked: root.errorAction === "Retry" ? controller.retryDelivery() : controller.copyCurrentText()
                }
            }

            Rectangle {
                width: 58
                height: 28
                radius: 7
                color: "#F2F5FA"
                visible: root.errorAction === "OpenSettings"
                // 设置页还没有落地；先给一个诚实的“知道了”，避免假入口。
                Text { anchors.centerIn: parent; text: "知道了"; color: "#4D6BFE"; font.pixelSize: 12 }
                MouseArea { anchors.fill: parent; onClicked: controller.dismissError() }
            }

            Rectangle {
                width: 58
                height: 28
                radius: 7
                color: "#4D6BFE"
                Text { anchors.centerIn: parent; text: root.errorAction === "Check" ? "知道了" : "关闭"; color: "#FFFFFF"; font.pixelSize: 12 }
                MouseArea { anchors.fill: parent; onClicked: controller.dismissError() }
            }
        }
    }
}
