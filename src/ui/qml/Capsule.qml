import QtQuick
import "Theme.js" as Theme

// 胶囊主题分发器：三套主题只共享 controller 状态和尺寸契约，
// 不复制会话状态机。默认 classic，可用 --capsule-theme 或
// VOICE_UI_CAPSULE_THEME=classic|ribbon|aurora 切换。
Item {
    id: root

    property var controller
    property string theme: (typeof capsuleTheme !== "undefined" && capsuleTheme.length > 0)
                           ? capsuleTheme : "classic"
    property string state: controller ? controller.state : "Idle"

    width: loader.item ? loader.item.width : 0
    height: loader.item ? loader.item.height : 0
    visible: state !== "Idle" && state !== "Disabled" && state !== "Cancelling"

    Loader {
        id: loader
        source: root.theme === "ribbon" ? "CapsuleRibbon.qml"
              : root.theme === "aurora" ? "CapsuleAurora.qml"
              : "CapsuleClassic.qml"
        // Loader 不会自动继承外层 property；controller 是主题读取状态的唯一入口。
        onLoaded: item.controller = root.controller
    }
}
