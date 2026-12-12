import QtQuick

Rectangle {
    id: root

    default property alias contentData: body.data

    width: parent ? parent.width : 600
    height: body.height + 16
    radius: 14
    color: "#FFFFFF"
    border.width: 1
    border.color: "#E6E9EF"

    Column {
        id: body
        y: 8
        width: parent.width
    }
}
