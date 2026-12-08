import QtQuick

Item {
    id: root
    width: 760
    height: 150

    Capsule {
        id: capsule
        objectName: "capsule"
        controller: voiceController
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 14
    }

    Rectangle {
        id: toast
        objectName: "toast"
        width: Math.min(520, Math.max(240, toastText.implicitWidth + 32))
        height: Math.min(60, Math.max(34, toastText.contentHeight + 16))
        radius: 8
        color: "#1F2329"
        opacity: 0
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.top: parent.top
        anchors.topMargin: 10
        visible: opacity > 0

        Text {
            id: toastText
            width: parent.width - 32
            anchors.centerIn: parent
            color: "#FFFFFF"
            font.pixelSize: 12
            text: ""
            wrapMode: Text.Wrap
            maximumLineCount: 2
            elide: Text.ElideRight
            horizontalAlignment: Text.AlignHCenter
        }

        Behavior on opacity { NumberAnimation { duration: 160 } }

        Timer {
            id: toastTimer
            interval: 2400
            onTriggered: toast.opacity = 0
        }
    }

    Connections {
        target: voiceController
        function onDeliveryEvent(outcome, detail) {
            // 成功插入是常态，不再弹 toast；只在剪贴板兜底/失败时提示。
            if (outcome === "Inserted" || outcome === "None")
                return
            if (!detail || detail.length === 0)
                return
            toastText.text = detail
            toast.opacity = 1
            toastTimer.restart()
        }
    }
}
