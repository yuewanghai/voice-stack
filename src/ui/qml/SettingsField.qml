import QtQuick

Rectangle {
    id: root

    property alias text: input.text
    property string placeholderText
    property bool password: false
    property bool showToggle: false
    property bool revealed: false

    function forceInputFocus() {
        input.forceActiveFocus()
    }

    width: parent ? parent.width : 400
    height: 46
    radius: 10
    color: "#FFFFFF"
    border.width: 1
    border.color: input.activeFocus ? "#4D6BFE" : "#DFE4EC"

    TextInput {
        id: input
        anchors.fill: parent
        anchors.leftMargin: 14
        anchors.rightMargin: root.showToggle && root.password ? 62 : 14
        verticalAlignment: TextInput.AlignVCenter
        selectByMouse: true
        clip: true
        color: "#1F2329"
        selectionColor: "#4D6BFE"
        selectedTextColor: "#FFFFFF"
        font.pixelSize: 13
        echoMode: root.password && !root.revealed ? TextInput.Password : TextInput.Normal
        passwordCharacter: "•"
    }

    Text {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 14
        anchors.rightMargin: root.showToggle && root.password ? 62 : 14
        anchors.verticalCenter: parent.verticalCenter
        visible: input.text.length === 0 && !input.activeFocus
        text: root.placeholderText
        color: "#A8AFBA"
        font.pixelSize: 13
        elide: Text.ElideRight
    }

    Text {
        id: toggle
        visible: root.showToggle && root.password
        anchors.right: parent.right
        anchors.rightMargin: 14
        anchors.verticalCenter: parent.verticalCenter
        text: root.revealed ? "隐藏" : "显示"
        color: "#4D6BFE"
        font.pixelSize: 12

        MouseArea {
            anchors.fill: parent
            anchors.margins: -6
            cursorShape: Qt.PointingHandCursor
            onClicked: root.revealed = !root.revealed
        }
    }
}
