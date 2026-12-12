import QtQuick
import "Theme.js" as Theme

Rectangle {
    id: root

    width: 840
    height: 720
    color: Theme.page

    // 恢复上次页签；命令行显式指定（含 0）时优先命令行。
    property int currentPage: Math.max(0, Math.min(3, initialSettingsPage))
    property string selectedTheme: settingsController.theme
    property string recordingDraft: settingsController.recordingHotkey
    property string settingsDraft: settingsController.settingsHotkey
    property string cancelDraft: settingsController.cancelHotkey
    property string pendingApiKey: ""
    property string editingKind: ""
    property bool dirty: selectedTheme !== settingsController.theme
                         || recordingDraft !== settingsController.recordingHotkey
                         || settingsDraft !== settingsController.settingsHotkey
                         || cancelDraft !== settingsController.cancelHotkey
                         || pendingApiKey.length > 0
    property color ink: Theme.ink
    property color muted: Theme.muted
    property bool statusChecked: settingsController.statusText.length > 0
                                  && settingsController.statusText.indexOf("点击") < 0
    property string statusSummary: settingsController.busy ? "检查中…"
                                   : statusChecked ? "已读取" : "未检查"
    property var pageTitles: ["语音输入", "语音服务", "系统", "关于"]
    property var pageHints: [
        "按住快捷键说话，松开后自动上屏。",
        "固定模型、API Key 与本地存储位置。",
        "开机自启、异常拉起与服务状态。",
        "版本、GitHub 与使用说明。"
    ]

    function updateWindowTitle() {
        settingsController.windowTitle = pageTitles[currentPage] + " — " + settingsController.appVersion
    }

    Component.onCompleted: updateWindowTitle()

    onCurrentPageChanged: {
        settingsController.rememberSettingsPage(currentPage)
        updateWindowTitle()
    }

    Shortcut {
        sequence: "Ctrl+S"
        enabled: root.editingKind === ""
        onActivated: root.saveAll()
    }

    function separatorLabel() {
        if (settingsController.sentenceSeparator === "space")
            return "空格"
        if (settingsController.sentenceSeparator === "period")
            return "句号"
        return "换行"
    }

    function cycleSeparator() {
        if (settingsController.sentenceSeparator === "newline")
            settingsController.setSentenceSeparator("space")
        else if (settingsController.sentenceSeparator === "space")
            settingsController.setSentenceSeparator("period")
        else
            settingsController.setSentenceSeparator("newline")
    }

    function openEditor(kind) {
        editingKind = kind
        if (kind === "key") {
            keyEditor.text = ""
        } else {
            if (kind === "recording")
                hotkeyEditor.text = recordingDraft
            else if (kind === "settings")
                hotkeyEditor.text = settingsDraft
            else if (kind === "cancel")
                hotkeyEditor.text = cancelDraft
        }
        Qt.callLater(function() {
            if (kind === "key")
                keyEditor.forceInputFocus()
            else
                hotkeyEditor.focus = true
        })
    }

    function closeEditor() {
        editingKind = ""
        hotkeyEditor.focus = false
    }

    function confirmEditor() {
        // 输入框编辑会断开初始绑定，确认时必须读回输入框当前值。
        if (editingKind === "recording")
            recordingDraft = hotkeyEditor.text
        else if (editingKind === "settings")
            settingsDraft = hotkeyEditor.text
        else if (editingKind === "cancel")
            cancelDraft = hotkeyEditor.text
        else if (editingKind === "key")
            pendingApiKey = keyEditor.text.trim()
        closeEditor()
    }

    function editorTitle() {
        if (editingKind === "recording") return "修改录音快捷键"
        if (editingKind === "settings") return "修改设置快捷键"
        if (editingKind === "cancel") return "修改取消键"
        if (editingKind === "key") return "修改 API Key"
        return ""
    }

    function editorHint() {
        if (editingKind === "key")
            return "留空保存不会覆盖现有 Key。Key 只在本机使用。"
        if (editingKind === "cancel")
            return "点击输入框后按 Esc、Backspace 或组合键。"
        return "点击输入框后直接按组合键；保存后生效。"
    }

    function saveAll() {
        const ok = settingsController.save(selectedTheme, pendingApiKey, recordingDraft,
                                           settingsDraft, cancelDraft)
        if (ok) {
            pendingApiKey = ""
            selectedTheme = settingsController.theme
            recordingDraft = settingsController.recordingHotkey
            settingsDraft = settingsController.settingsHotkey
            cancelDraft = settingsController.cancelHotkey
        }
        return ok
    }

    // 左侧导航：四个一级入口，所有页面常驻。
    Rectangle {
        id: sidebar
        enabled: root.editingKind === ""
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        width: 184
        color: Theme.surface

        Rectangle {
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: 1
            color: Theme.divider
        }

        Column {
            x: 18
            y: 24
            width: parent.width - 36
            spacing: 2

            Text {
                text: "声流"
                color: root.ink
                font.pixelSize: Theme.fontApp
                font.weight: Font.DemiBold
            }

            Text {
                text: "语音输入设置"
                color: root.muted
                font.pixelSize: Theme.fontCaption
            }

            Item { width: 1; height: 24 }

            SettingsNavTab {
                label: "语音输入"
                iconKind: "mic"
                selected: root.currentPage === 0
                onActivated: root.currentPage = 0
            }

            SettingsNavTab {
                label: "语音服务"
                iconKind: "wave"
                selected: root.currentPage === 1
                onActivated: root.currentPage = 1
            }

            SettingsNavTab {
                label: "系统"
                iconKind: "shield"
                selected: root.currentPage === 2
                onActivated: root.currentPage = 2
            }

            SettingsNavTab {
                label: "关于"
                iconKind: "info"
                selected: root.currentPage === 3
                onActivated: root.currentPage = 3
            }
        }

        Column {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.leftMargin: 18
            anchors.rightMargin: 18
            anchors.bottomMargin: 18
            spacing: 4

            Text {
                width: parent.width
                text: "版本 " + settingsController.appVersion
                color: root.muted
                font.pixelSize: Theme.fontCaption
                elide: Text.ElideMiddle
            }
        }
    }

    Item {
        id: contentPane
        enabled: root.editingKind === ""
        anchors.left: sidebar.right
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: parent.bottom

        Rectangle {
            id: pageHeader
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: 92
            color: root.color

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: Theme.divider
            }

            Column {
                x: 28
                y: 20
                width: parent.width - 56
                spacing: 5

                Text {
                    text: root.pageTitles[root.currentPage]
                    color: root.ink
                    font.pixelSize: Theme.fontDisplay
                    font.weight: Font.DemiBold
                }

                Text {
                    width: parent.width
                    text: root.pageHints[root.currentPage]
                    color: root.muted
                    font.pixelSize: Theme.fontSmall
                    elide: Text.ElideRight
                }
            }
        }

        Item {
            id: pageHost
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: pageHeader.bottom
            anchors.bottom: footer.top
            clip: true

            // 0 语音输入
            Item {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.leftMargin: 28
                anchors.rightMargin: 28
                anchors.topMargin: 20
                anchors.bottomMargin: 20
                visible: root.currentPage === 0

                SettingsGroup {
                    id: inputGroup
                    accessibleName: "语音输入设置"
                    width: parent.width

                    SettingsRow {
                        iconKind: "mic"
                        label: "按住说话"
                        value: root.recordingDraft
                        onActivated: root.openEditor("recording")
                    }

                    SettingsRow {
                        iconKind: "list"
                        label: "打开设置"
                        value: root.settingsDraft
                        onActivated: root.openEditor("settings")
                    }

                    SettingsRow {
                        iconKind: "cancel"
                        label: "取消录音"
                        value: root.cancelDraft
                        onActivated: root.openEditor("cancel")
                    }

                    SettingsRow {
                        iconKind: "wave"
                        label: "实时采集"
                        value: settingsController.realtimeCapture ? "已开启" : "已关闭"
                        showChevron: false
                        showSwitch: true
                        switchOn: settingsController.realtimeCapture
                        onToggled: settingsController.setRealtimeCapture(
                                       !settingsController.realtimeCapture)
                    }

                    SettingsRow {
                        iconKind: "list"
                        label: "句间拼接"
                        value: root.separatorLabel()
                        last: true
                        onActivated: root.cycleSeparator()
                    }
                }

                Rectangle {
                    width: parent.width
                    anchors.top: inputGroup.bottom
                    anchors.topMargin: 16
                    anchors.bottom: parent.bottom
                    radius: 14
                    color: Theme.surface
                    border.width: 1
                    border.color: Theme.border

                    Text {
                        x: 18
                        y: 16
                        text: "胶囊预览"
                        color: root.ink
                        font.pixelSize: Theme.fontTitle
                        font.weight: Font.DemiBold
                    }

                    Text {
                        x: 18
                        y: 38
                        text: "按住说话时显示在屏幕底部，切换样式后保存生效。"
                        color: root.muted
                        font.pixelSize: Theme.fontCaption
                    }

                    SettingsCapsulePreview {
                        anchors.horizontalCenter: parent.horizontalCenter
                        y: 64
                        theme: root.selectedTheme
                    }

                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter
                        y: 136
                        spacing: 8

                        Repeater {
                            model: [
                                {"key": "classic", "label": "经典白"},
                                {"key": "ribbon", "label": "极简光带"},
                                {"key": "aurora", "label": "极光玻璃"}
                            ]

                            Rectangle {
                                width: 96
                                height: 28
                                radius: 14
                                color: root.selectedTheme === modelData.key ? Theme.accentSoft : Theme.accentWash
                                border.width: 1
                                border.color: root.selectedTheme === modelData.key ? Theme.accent : Theme.divider

                                Text {
                                    anchors.centerIn: parent
                                    text: modelData.label
                                    color: root.selectedTheme === modelData.key ? Theme.accent : Theme.bodySecondary
                                    font.pixelSize: Theme.fontCaption
                                    font.weight: root.selectedTheme === modelData.key
                                                 ? Font.DemiBold : Font.Normal
                                }

                                MouseArea {
                                    anchors.fill: parent
                                    cursorShape: Qt.PointingHandCursor
                                    onClicked: root.selectedTheme = modelData.key
                                }
                            }
                        }
                    }

                    Text {
                        x: 18
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: 16
                        width: parent.width - 36
                        text: "胶囊高度固定，录音中和收尾时都不会跳动。"
                        color: Theme.disabled
                        font.pixelSize: Theme.fontCaption
                        elide: Text.ElideRight
                    }
                }
            }

            // 1 语音服务
            Item {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.leftMargin: 28
                anchors.rightMargin: 28
                anchors.topMargin: 20
                anchors.bottomMargin: 20
                visible: root.currentPage === 1

                SettingsGroup {
                    id: serviceGroup
                    accessibleName: "语音服务设置"
                    width: parent.width

                    SettingsRow {
                        iconKind: "model"
                        label: "识别模型"
                        value: settingsController.modelName
                        showChevron: false
                    }

                    SettingsRow {
                        iconKind: "model"
                        label: "API Key"
                        value: root.pendingApiKey.length > 0 ? "待保存"
                               : settingsController.hasKey
                                 ? "已配置 " + settingsController.apiKeyMasked
                                 : "未配置"
                        onActivated: root.openEditor("key")
                    }

                    SettingsRow {
                        iconKind: "shield"
                        label: "存储位置"
                        value: settingsController.keyStorageLabel
                        showChevron: false
                        last: true
                    }
                }

                Rectangle {
                    width: parent.width
                    anchors.top: serviceGroup.bottom
                    anchors.topMargin: 16
                    anchors.bottom: parent.bottom
                    radius: 14
                    color: Theme.surface
                    border.width: 1
                    border.color: Theme.border

                    Text {
                        x: 18
                        y: 16
                        text: "密钥只保存在本机"
                        color: root.ink
                        font.pixelSize: Theme.fontTitle
                        font.weight: Font.DemiBold
                    }

                    Text {
                        x: 18
                        y: 42
                        width: parent.width - 36
                        text: "优先写入系统密钥环 Secret Service；不可用时回退到权限 0600 的本地文件。"
                        color: root.muted
                        font.pixelSize: Theme.fontCaption
                        wrapMode: Text.WordWrap
                    }

                    Rectangle {
                        x: 18
                        y: 82
                        width: parent.width - 36
                        height: 1
                        color: Theme.dividerSoft
                    }

                    Column {
                        x: 18
                        y: 100
                        width: parent.width - 36
                        spacing: 12

                        Row {
                            spacing: 10
                            SettingsIcon { kind: "check"; color: Theme.success; width: 14; height: 14 }
                            Text { text: "优先写入系统密钥环 Secret Service"; color: Theme.bodySecondary; font.pixelSize: Theme.fontCaption }
                        }
                        Row {
                            spacing: 10
                            SettingsIcon { kind: "check"; color: Theme.success; width: 14; height: 14 }
                            Text { text: "不可用时回退到权限 0600 的本地文件"; color: Theme.bodySecondary; font.pixelSize: Theme.fontCaption }
                        }
                        Row {
                            spacing: 10
                            SettingsIcon { kind: "check"; color: Theme.success; width: 14; height: 14 }
                            Text { text: "Key 只在本机读取，不写入仓库"; color: Theme.bodySecondary; font.pixelSize: Theme.fontCaption }
                        }
                    }

                    Rectangle {
                        x: 18
                        y: 192
                        width: parent.width - 36
                        height: 98
                        radius: 10
                        color: Theme.panel
                        border.width: 1
                        border.color: Theme.border

                        Text {
                            x: 14
                            y: 10
                            text: "当前存储"
                            color: root.muted
                            font.pixelSize: Theme.fontCaption
                        }

                        Rectangle {
                            x: 14
                            y: 34
                            width: 6
                            height: 6
                            radius: 3
                            color: settingsController.hasKey ? Theme.success : Theme.chevron
                        }

                        Text {
                            x: 28
                            y: 29
                            text: settingsController.hasKey
                                  ? settingsController.keyStorageLabel : "尚未配置 API Key"
                            color: Theme.ink
                            font.pixelSize: Theme.fontSmall
                        }

                        Text {
                            x: 14
                            y: 54
                            width: parent.width - 28
                            text: settingsController.configPath
                            color: Theme.muted
                            font.pixelSize: Theme.fontCaption
                            font.family: "monospace"
                            elide: Text.ElideMiddle
                        }
                    }
                }
            }

            // 2 系统
            Item {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.leftMargin: 28
                anchors.rightMargin: 28
                anchors.topMargin: 20
                anchors.bottomMargin: 20
                visible: root.currentPage === 2

                SettingsGroup {
                    id: systemGroup
                    accessibleName: "系统设置"
                    width: parent.width

                    SettingsRow {
                        iconKind: "shield"
                        label: "开机自启"
                        value: settingsController.autostartEnabled ? "已开启" : "已关闭"
                        showChevron: false
                        showSwitch: true
                        switchOn: settingsController.autostartEnabled
                        onToggled: settingsController.setAutostartEnabled(
                                       !settingsController.autostartEnabled)
                    }

                    SettingsRow {
                        iconKind: "shield"
                        label: "异常拉起"
                        value: settingsController.watchdogEnabled ? "已开启" : "已关闭"
                        showChevron: false
                        showSwitch: true
                        switchOn: settingsController.watchdogEnabled
                        onToggled: settingsController.setWatchdogEnabled(
                                       !settingsController.watchdogEnabled)
                    }

                    SettingsRow {
                        iconKind: "wave"
                        label: "服务状态"
                        value: root.statusSummary
                        valueColor: Theme.ink
                        statusColor: settingsController.busy ? Theme.warning
                                     : root.statusChecked ? Theme.success : Theme.chevron
                        showChevron: false
                        last: true
                    }
                }

                Rectangle {
                    width: parent.width
                    anchors.top: systemGroup.bottom
                    anchors.topMargin: 16
                    anchors.bottom: parent.bottom
                    radius: 14
                    color: Theme.surface
                    border.width: 1
                    border.color: Theme.border

                    Text {
                        x: 18
                        y: 16
                        text: "服务自检"
                        color: root.ink
                        font.pixelSize: Theme.fontTitle
                        font.weight: Font.DemiBold
                    }

                    Row {
                        x: 18
                        y: 46
                        spacing: 10

                        SettingsButton {
                            label: "检查状态"
                            interactive: !settingsController.busy
                            onActivated: settingsController.checkStatus()
                        }

                        SettingsButton {
                            label: "重启服务"
                            onActivated: settingsController.restartService()
                        }
                    }

                    Rectangle {
                        x: 18
                        y: 96
                        width: parent.width - 36 - checklistPanel.width - 16
                        height: 196
                        radius: 10
                        color: Theme.panel
                        border.width: 1
                        border.color: Theme.border
                        clip: true

                        Flickable {
                            anchors.fill: parent
                            anchors.margins: 12
                            contentWidth: width
                            contentHeight: statusText.implicitHeight
                            clip: true
                            boundsBehavior: Flickable.StopAtBounds

                            Text {
                                anchors.centerIn: parent
                                width: parent.width
                                visible: settingsController.statusText.length === 0
                                text: "尚未运行自检"
                                color: Theme.muted
                                font.pixelSize: Theme.fontSmall
                                horizontalAlignment: Text.AlignHCenter
                                wrapMode: Text.WordWrap
                            }

                            Text {
                                id: statusText
                                width: parent.width
                                text: settingsController.statusText
                                color: Theme.bodySecondary
                                font.pixelSize: root.statusChecked && checklistPanel.width < 200
                                                 ? Theme.fontCaption : Theme.fontSmall
                                font.family: root.statusChecked ? "monospace" : ""
                                wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                                lineHeight: 1.35
                            }
                        }
                    }

                    Rectangle {
                        id: checklistPanel
                        anchors.right: parent.right
                        anchors.rightMargin: 18
                        y: 96
                        width: parent.width >= 560 ? 200 : 184
                        height: 196
                        radius: 12
                        color: Theme.panel
                        border.width: 1
                        border.color: Theme.border

                        Text {
                            x: 16
                            y: 14
                            text: "检查项"
                            color: root.ink
                            font.pixelSize: Theme.fontBody
                            font.weight: Font.DemiBold
                        }

                        Column {
                            x: 16
                            y: 42
                            spacing: 9

                            Repeater {
                                model: ["Fcitx5 进程", "addon 加载", "UI 进程", "socket 连接"]

                                Row {
                                    spacing: 8
                                    Rectangle {
                                        width: 5
                                        height: 5
                                        radius: 2.5
                                        color: Theme.accent
                                        anchors.verticalCenter: parent.verticalCenter
                                    }
                                    Text {
                                        text: modelData
                                        color: Theme.bodySecondary
                                        font.pixelSize: Theme.fontSmall
                                    }
                                }
                            }
                        }

                        Text {
                            x: 16
                            y: 140
                            width: parent.width - 32
                            visible: parent.width >= 200
                            text: "只读检查，不会重启服务。完整输出显示在左侧。"
                            color: Theme.muted
                            font.pixelSize: Theme.fontCaption
                            lineHeight: 1.4
                            wrapMode: Text.WordWrap
                        }
                    }

                    Text {
                        x: 18
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: 14
                        text: "检查状态会重新读取 Fcitx5、addon、UI 与 socket。"
                        color: Theme.disabled
                        font.pixelSize: Theme.fontCaption
                        elide: Text.ElideRight
                    }
                }
            }

            // 3 关于
            Item {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.leftMargin: 28
                anchors.rightMargin: 28
                anchors.topMargin: 20
                anchors.bottomMargin: 20
                visible: root.currentPage === 3

                SettingsGroup {
                    id: aboutGroup
                    accessibleName: "关于信息"
                    width: parent.width

                    SettingsRow {
                        iconKind: "info"
                        label: "安装包版本"
                        value: settingsController.appVersion
                        showChevron: false
                    }

                    SettingsRow {
                        iconKind: "info"
                        label: "产品版本"
                        value: settingsController.productVersion
                        showChevron: false
                    }

                    SettingsRow {
                        iconKind: "info"
                        label: "GitHub"
                        value: settingsController.githubUrl.replace("https://github.com/", "")
                        last: true
                        onActivated: Qt.openUrlExternally(settingsController.githubUrl)
                    }
                }

                Rectangle {
                    width: parent.width
                    anchors.top: aboutGroup.bottom
                    anchors.topMargin: 16
                    anchors.bottom: parent.bottom
                    radius: 14
                    color: Theme.surface
                    border.width: 1
                    border.color: Theme.border

                    Text {
                        x: 18
                        y: 16
                        text: "使用说明"
                        color: root.ink
                        font.pixelSize: Theme.fontTitle
                        font.weight: Font.DemiBold
                    }

                    Text {
                        x: 18
                        y: 42
                        width: parent.width - 36
                        text: "按住录音键说话，松开后自动上屏。录音中按取消键只丢弃当前这一句，不会写入目标窗口。"
                        color: root.muted
                        font.pixelSize: Theme.fontCaption
                        wrapMode: Text.WordWrap
                        lineHeight: 1.35
                    }

                    Rectangle {
                        x: 18
                        y: 96
                        width: parent.width - 36
                        height: 1
                        color: Theme.dividerSoft
                    }

                    Text {
                        x: 18
                        y: 112
                        text: "快捷键速查"
                        color: root.ink
                        font.pixelSize: Theme.fontSmall
                        font.weight: Font.DemiBold
                    }

                    Column {
                        x: 18
                        y: 136
                        width: parent.width - 36
                        spacing: 8

                        Repeater {
                            model: [
                                {"key": root.recordingDraft, "label": "按住说话，松开上屏"},
                                {"key": root.cancelDraft, "label": "取消当前这一句"},
                                {"key": root.settingsDraft, "label": "打开设置"}
                            ]

                            Row {
                                spacing: 12

                                Rectangle {
                                    width: 128
                                    height: 26
                                    radius: 6
                                    color: Theme.hover
                                    border.width: 1
                                    border.color: Theme.border

                                    Text {
                                        anchors.centerIn: parent
                                        width: parent.width - 12
                                        text: modelData.key
                                        color: Theme.body
                                        font.pixelSize: Theme.fontCaption
                                        font.family: "monospace"
                                        elide: Text.ElideRight
                                        horizontalAlignment: Text.AlignHCenter
                                    }
                                }

                                Text {
                                    anchors.verticalCenter: parent.verticalCenter
                                    text: modelData.label
                                    color: Theme.bodySecondary
                                    font.pixelSize: Theme.fontCaption
                                }
                            }
                        }
                    }

                    Text {
                        x: 18
                        anchors.bottom: parent.bottom
                        anchors.bottomMargin: 14
                        visible: parent.height >= 280
                        text: "快捷键可在“语音输入”页修改。"
                        color: Theme.disabled
                        font.pixelSize: Theme.fontCaption
                    }
                }
            }
        }

        Rectangle {
            id: footer
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            height: 72
            color: Theme.surface

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                height: 1
                color: Theme.divider
            }

            Item {
                anchors.fill: parent
                anchors.leftMargin: 28
                anchors.rightMargin: 28
                anchors.topMargin: 12
                anchors.bottomMargin: 12

                Text {
                    anchors.left: parent.left
                    anchors.right: buttonsRow.left
                    anchors.rightMargin: 16
                    anchors.verticalCenter: parent.verticalCenter
                    text: root.dirty ? "有未保存更改" : settingsController.message
                    color: root.dirty ? Theme.warning
                           : settingsController.message.indexOf("失败") >= 0 ? Theme.danger
                           : Theme.bodySecondary
                    font.pixelSize: Theme.fontSmall
                    elide: Text.ElideRight
                }

                Row {
                    id: buttonsRow
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 10

                    SettingsButton {
                        label: "保存"
                        onActivated: root.saveAll()
                    }

                    SettingsButton {
                        label: "保存并重启"
                        primary: true
                        onActivated: {
                            if (root.saveAll())
                                settingsController.restartService()
                        }
                    }
                }
            }
        }
    }

    // 轻量编辑浮层：快捷键和 API Key 共用，不改变页面布局。
    FocusScope {
        id: editorOverlay
        anchors.fill: parent
        visible: root.editingKind !== ""
        focus: visible
        z: 100
        Accessible.role: Accessible.Dialog
        Accessible.name: root.editorTitle()
        Accessible.description: root.editorHint()
        Accessible.focusable: visible
        Accessible.focused: activeFocus

        Keys.onEscapePressed: {
            root.closeEditor()
            event.accepted = true
        }

        Rectangle {
            anchors.fill: parent
            color: Theme.ink
            opacity: 0.18

            MouseArea {
                anchors.fill: parent
                onClicked: root.closeEditor()
            }
        }

        Rectangle {
            width: 440
            height: 220
            anchors.centerIn: parent
            radius: 16
            color: Theme.surface
            border.width: 1
            border.color: Theme.divider

            MouseArea {
                anchors.fill: parent
                onClicked: {}
            }

            Text {
                x: 24
                y: 20
                text: root.editorTitle()
                color: root.ink
                font.pixelSize: Theme.fontHeading
                font.weight: Font.DemiBold
            }

            Text {
                x: 24
                y: 46
                width: parent.width - 48
                text: root.editorHint()
                color: root.muted
                font.pixelSize: Theme.fontCaption
                elide: Text.ElideRight
            }

            SettingsHotkeyField {
                id: hotkeyEditor
                x: 24
                y: 76
                width: parent.width - 48
                height: 46
                visible: root.editingKind !== "key"
                placeholderText: "点击后按下快捷键"
                accessibleName: root.editorTitle()
                focus: false
                captureCancelKeys: root.editingKind === "cancel"
                onCancelRequested: root.closeEditor()
            }

            SettingsField {
                id: keyEditor
                x: 24
                y: 76
                width: parent.width - 48
                height: 46
                visible: root.editingKind === "key"
                password: true
                showToggle: true
                placeholderText: "sk-...；留空表示不修改"
                accessibleName: "API Key"
                onAccepted: root.confirmEditor()
            }

            Row {
                anchors.right: parent.right
                anchors.rightMargin: 24
                y: 158
                spacing: 10

                SettingsButton {
                    label: "取消"
                    accessibleDescription: "放弃修改并关闭"
                    onActivated: root.closeEditor()
                }

                SettingsButton {
                    label: "确定"
                    primary: true
                    accessibleDescription: "应用当前输入并关闭"
                    onActivated: root.confirmEditor()
                }
            }
        }
    }
}
