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
        width: Math.min(520, toastText.implicitWidth + 32)
        height: 34
        radius: 8
        color: "#1F2329"
        opacity: 0
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.top: parent.top
        anchors.topMargin: 10
        visible: opacity > 0

        Text {
            id: toastText
            anchors.centerIn: parent
            color: "#FFFFFF"
            font.pixelSize: 12
            text: ""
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
            if (!detail || detail.length === 0)
                return
            toastText.text = detail
            toast.opacity = 1
            toastTimer.restart()
        }
    }
}
