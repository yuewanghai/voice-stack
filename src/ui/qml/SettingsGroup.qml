import QtQuick
import "Theme.js" as Theme

Rectangle {
    id: root

    default property alias contentData: body.data
    property string accessibleName: ""
    Accessible.role: Accessible.Grouping
    Accessible.name: root.accessibleName

    width: parent ? parent.width : 600
    height: body.height + 16
    radius: 14
    color: Theme.surface
    border.width: 1
    border.color: Theme.border

    Column {
        id: body
        y: 8
        width: parent.width
    }
}
