import QtQuick

Rectangle {
    id: root

    property alias text: input.text
    property string placeholderText
    property bool password: false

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
        anchors.rightMargin: 14
        verticalAlignment: TextInput.AlignVCenter
        selectByMouse: true
        clip: true
        color: "#1F2329"
        selectionColor: "#4D6BFE"
        selectedTextColor: "#FFFFFF"
        font.pixelSize: 13
        echoMode: root.password ? TextInput.Password : TextInput.Normal
        passwordCharacter: "•"
    }

    Text {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        anchors.verticalCenter: parent.verticalCenter
        visible: input.text.length === 0 && !input.activeFocus
        text: root.placeholderText
        color: "#A8AFBA"
        font.pixelSize: 13
        elide: Text.ElideRight
    }
}
