import QtQuick

// 单行 partial 文本：内容增长时右端固定，左侧裁切，视觉上像向左滚动。
// 只在溢出时显示左侧渐隐，避免短文本被无意义地压暗。
Item {
    id: root

    property string value: ""
    property color color: "#646A73"
    property color fadeColor: "#FFFFFF"
    property int pixelSize: 15
    property int fontWeight: Font.Normal
    property int fadeWidth: 12

    implicitHeight: textItem.implicitHeight
    clip: true

    Text {
        id: textItem
        anchors.verticalCenter: parent.verticalCenter
        x: Math.min(0, root.width - implicitWidth)
        text: root.value
        color: root.color
        font.pixelSize: root.pixelSize
        font.weight: root.fontWeight
        wrapMode: Text.NoWrap
        elide: Text.ElideNone
    }

    Rectangle {
        anchors.left: parent.left
        anchors.verticalCenter: parent.verticalCenter
        width: Math.min(root.fadeWidth, root.width)
        height: parent.height
        visible: textItem.implicitWidth > root.width + 0.5
        gradient: Gradient {
            GradientStop { position: 0.0; color: root.fadeColor }
            GradientStop {
                position: 1.0
                color: Qt.rgba(root.fadeColor.r, root.fadeColor.g, root.fadeColor.b, 0)
            }
        }
    }
}
