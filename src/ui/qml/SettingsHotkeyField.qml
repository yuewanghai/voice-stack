import QtQuick
import "Theme.js" as Theme

// 快捷键输入框：点击后直接按组合键，不再弹出二级对话框。
// 只接受一个主按键，修饰键按 Control/Alt/Shift/Super 顺序规范化。
Rectangle {
    id: root

    property string text: ""
    property string placeholderText: "点击后按下快捷键"
    property string accessibleName: ""
    property var heldModifiers: []
    // 取消键字段需要把 Esc / Backspace 本身录成值，而不是当作“清空/退出”。
    property bool captureCancelKeys: false
    signal cancelRequested()

    width: parent ? parent.width : 400
    height: 46
    focus: false
    activeFocusOnTab: true
    Accessible.role: Accessible.HotkeyField
    Accessible.name: root.accessibleName.length > 0 ? root.accessibleName : root.placeholderText
    Accessible.description: root.text.length > 0 ? "当前快捷键 " + root.text : "尚未设置快捷键"
    Accessible.editable: true
    Accessible.focusable: true
    Accessible.focused: root.activeFocus
    Accessible.onPressAction: root.forceActiveFocus()
    radius: 10
    color: Theme.surface
    border.width: 1
    border.color: root.activeFocus ? Theme.accent : Theme.border

    onActiveFocusChanged: {
        if (!activeFocus)
            heldModifiers = []
    }

    function modifierName(key) {
        switch (key) {
        case Qt.Key_Control: return "Control"
        case Qt.Key_Alt: return "Alt"
        case Qt.Key_Shift: return "Shift"
        case Qt.Key_Meta: return "Super"
        default: return ""
        }
    }

    function keyName(event) {
        const key = event.key
        if (key >= Qt.Key_F1 && key <= Qt.Key_F24)
            return "F" + (key - Qt.Key_F1 + 1)
        if (key >= Qt.Key_A && key <= Qt.Key_Z)
            return String.fromCharCode(key)
        if (key >= Qt.Key_0 && key <= Qt.Key_9)
            return String.fromCharCode(key)
        switch (key) {
        case Qt.Key_Space: return "space"
        case Qt.Key_Comma: return "comma"
        case Qt.Key_Period: return "period"
        case Qt.Key_Slash: return "slash"
        case Qt.Key_Semicolon: return "semicolon"
        case Qt.Key_Colon: return "colon"
        case Qt.Key_Minus: return "minus"
        case Qt.Key_Equal: return "equal"
        case Qt.Key_Tab: return "Tab"
        case Qt.Key_Return:
        case Qt.Key_Enter: return "Return"
        case Qt.Key_Insert: return "Insert"
        default: return ""
        }
    }

    TextInput {
        id: input
        anchors.fill: parent
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        verticalAlignment: TextInput.AlignVCenter
        readOnly: true
        focus: false
        selectByMouse: false
        clip: true
        color: Theme.ink
        font.pixelSize: Theme.fontBody
        text: root.text
    }

    Keys.onPressed: (event) => {
        // 裸 Tab 保留给焦点遍历；带修饰键的 Tab 才作为快捷键录入。
        if (event.key === Qt.Key_Tab && event.modifiers === 0) {
            event.accepted = false
            return
        }
        if (root.captureCancelKeys) {
            if (event.key === Qt.Key_Escape) {
                root.text = "Escape"
                root.heldModifiers = []
                event.accepted = true
                return
            }
            if (event.key === Qt.Key_Backspace) {
                const ctrl = (event.modifiers & Qt.ControlModifier) !== 0
                    || root.heldModifiers.indexOf("Control") >= 0
                root.text = ctrl ? "Control+Backspace" : "Backspace"
                root.heldModifiers = []
                event.accepted = true
                return
            }
        }
        if (event.key === Qt.Key_Escape) {
            root.cancelRequested()
            event.accepted = true
            return
        }
        if (event.key === Qt.Key_Backspace || event.key === Qt.Key_Delete) {
            root.text = ""
            root.heldModifiers = []
            event.accepted = true
            return
        }
        const modifier = root.modifierName(event.key)
        if (modifier) {
            if (root.heldModifiers.indexOf(modifier) < 0)
                root.heldModifiers = root.heldModifiers.concat([modifier])
            root.text = root.heldModifiers.join("+")
            event.accepted = true
            return
        }

        const name = root.keyName(event)
        if (!name) {
            event.accepted = true
            return
        }

        const parts = root.heldModifiers.slice()
        if (parts.length === 0) {
            if (event.modifiers & Qt.ControlModifier)
                parts.push("Control")
            if (event.modifiers & Qt.AltModifier)
                parts.push("Alt")
            if (event.modifiers & Qt.ShiftModifier)
                parts.push("Shift")
            if (event.modifiers & Qt.MetaModifier)
                parts.push("Super")
        }
        parts.push(name)
        root.text = parts.join("+")
        event.accepted = true
    }

    Keys.onReleased: (event) => {
        const modifier = root.modifierName(event.key)
        if (modifier) {
            root.heldModifiers = root.heldModifiers.filter(function (item) {
                return item !== modifier
            })
            event.accepted = true
        }
    }

    Text {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: 14
        anchors.rightMargin: 14
        anchors.verticalCenter: parent.verticalCenter
        visible: root.text.length === 0
        text: input.activeFocus ? "请按下快捷键…" : root.placeholderText
        color: Theme.placeholder
        font.pixelSize: Theme.fontBody
        elide: Text.ElideRight
    }

    MouseArea {
        anchors.fill: parent
        cursorShape: Qt.PointingHandCursor
        onClicked: root.forceActiveFocus()
    }
}
