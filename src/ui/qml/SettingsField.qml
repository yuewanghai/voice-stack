import QtQuick
import "Theme.js" as Theme

Rectangle {
    id: root

    property alias text: input.text
    property string placeholderText
    property bool password: false
    property bool showToggle: false
    property bool revealed: false
    property string accessibleName: ""
    property string accessibleDescription: ""
    signal accepted()

    function forceInputFocus() {
        input.forceActiveFocus()
    }

    width: parent ? parent.width : 400
    height: 46
    radius: 10
    color: Theme.surface
    border.width: 1
    border.color: input.activeFocus ? Theme.accent : Theme.border

    TextInput {
        id: input
        anchors.fill: parent
        anchors.leftMargin: 14
        anchors.rightMargin: root.showToggle && root.password ? 62 : 14
        verticalAlignment: TextInput.AlignVCenter
        selectByMouse: true
        clip: true
        color: Theme.ink
        selectionColor: Theme.accent
        selectedTextColor: Theme.surface
        font.pixelSize: Theme.fontBody
        echoMode: root.password && !root.revealed ? TextInput.Password : TextInput.Normal
        passwordCharacter: "•"
        Accessible.name: root.accessibleName.length > 0 ? root.accessibleName : root.placeholderText
        Accessible.description: root.accessibleDescription
        Accessible.editable: true
        Accessible.focusable: true
        Accessible.focused: activeFocus
        onAccepted: root.accepted()
    }

    Text {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 14
        anchors.rightMargin: root.showToggle && root.password ? 62 : 14
        anchors.verticalCenter: parent.verticalCenter
        visible: input.text.length === 0 && !input.activeFocus
        text: root.placeholderText
        color: Theme.placeholder
        font.pixelSize: Theme.fontBody
        elide: Text.ElideRight
    }

    Text {
        id: toggle
        visible: root.showToggle && root.password
        anchors.right: parent.right
        anchors.rightMargin: 14
        anchors.verticalCenter: parent.verticalCenter
        text: root.revealed ? "隐藏" : "显示"
        color: Theme.accent
        font.pixelSize: Theme.fontSmall
        Accessible.role: Accessible.Button
        Accessible.name: root.revealed ? "隐藏 API Key" : "显示 API Key"
        Accessible.description: "切换密钥明文显示"
        Accessible.focusable: false

        MouseArea {
            anchors.fill: parent
            anchors.margins: -6
            cursorShape: Qt.PointingHandCursor
            onClicked: root.revealed = !root.revealed
        }
    }
}
