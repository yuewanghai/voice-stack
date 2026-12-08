import QtQuick

Rectangle {
    id: root

    property string heading
    property string hint
    default property alias contentData: body.data

    width: parent ? parent.width : 600
    height: body.height + 40
    radius: 16
    color: "#FFFFFF"
    border.color: "#E6E9EF"
    border.width: 1

    Column {
        id: body
        x: 20
        y: 18
        width: parent.width - 40
        spacing: 10

        Text {
            text: root.heading
            color: "#1F2329"
            font.pixelSize: 15
            font.weight: Font.DemiBold
        }

        Text {
            visible: root.hint.length > 0
            width: parent.width
            text: root.hint
            color: "#7A8494"
            font.pixelSize: 12
            wrapMode: Text.WordWrap
        }
    }
}
