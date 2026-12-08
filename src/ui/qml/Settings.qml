import QtQuick

Rectangle {
    id: root

    width: 680
    height: 720
    color: "#F3F5F8"

    property string selectedTheme: settingsController.theme
    property color ink: "#1F2329"
    property color muted: "#7A8494"

    Flickable {
        id: flick
        anchors.fill: parent
        contentWidth: width
        contentHeight: content.height + 48
        clip: true
        boundsBehavior: Flickable.StopAtBounds

        Column {
            id: content
            x: 28
            y: 24
            width: parent.width - 56
            spacing: 16

            Column {
                width: parent.width
                spacing: 4

                Text {
                    text: "Voice Stack 设置"
                    color: root.ink
                    font.pixelSize: 24
                    font.weight: Font.DemiBold
                }

                Text {
                    width: parent.width
                    text: "外观、快捷键、语音服务与运行状态。修改后点击“保存”，再重启服务生效。"
                    color: root.muted
                    font.pixelSize: 13
                    wrapMode: Text.WordWrap
                }
            }

            SettingsCard {
                heading: "胶囊外观"
                hint: "选择按住说话时显示的胶囊样式。高度保持固定，避免录音中窗口跳动。"

                Column {
                    width: parent.width
                    spacing: 10

                    Row {
                        spacing: 12

                        SettingsThemeCard {
                            themeKey: "classic"
                            label: "经典白"
                            selected: root.selectedTheme === "classic"
                            onActivated: root.selectedTheme = "classic"
                        }

                        SettingsThemeCard {
                            themeKey: "ribbon"
                            label: "极简光带"
                            selected: root.selectedTheme === "ribbon"
                            onActivated: root.selectedTheme = "ribbon"
                        }

                        SettingsThemeCard {
                            themeKey: "aurora"
                            label: "极光玻璃"
                            selected: root.selectedTheme === "aurora"
                            onActivated: root.selectedTheme = "aurora"
                        }
                    }
                }
            }

            SettingsCard {
                heading: "快捷键"
                hint: "按住录音键说话，松开结束；设置键用于打开本窗口。字母/数字快捷键必须带 Ctrl、Alt 或 Super，避免影响正常输入。"

                Column {
                    width: parent.width
                    spacing: 8

                    Text {
                        text: "录音快捷键"
                        color: root.ink
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                    }

                    SettingsHotkeyField {
                        id: recordingHotkeyField
                        text: settingsController.recordingHotkey
                        placeholderText: "点击后按下快捷键，例如 F8"
                    }

                    Item { width: 1; height: 4 }

                    Text {
                        text: "打开设置快捷键"
                        color: root.ink
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                    }

                    SettingsHotkeyField {
                        id: settingsHotkeyField
                        text: settingsController.settingsHotkey
                        placeholderText: "点击后按下快捷键，例如 Ctrl+Alt+V"
                    }
                }
            }

            SettingsCard {
                heading: "语音服务"
                hint: "API Key 仅保存在本机配置文件中，权限 600，不会写入日志或上传到其他位置。"

                Column {
                    width: parent.width
                    spacing: 8

                    Text {
                        text: "API Key"
                        color: root.ink
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                    }

                    SettingsField {
                        id: keyField
                        password: true
                        text: ""
                        placeholderText: settingsController.hasKey
                                         ? "已配置 " + settingsController.apiKeyMasked + "，留空不修改"
                                         : "sk-..."
                    }

                    Text {
                        width: parent.width
                        text: "当前配置：" + settingsController.configPath
                        color: root.muted
                        font.pixelSize: 11
                        elide: Text.ElideMiddle
                    }

                    Item { width: 1; height: 4 }

                    Text {
                        text: "Endpoint"
                        color: root.ink
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                    }

                    SettingsField {
                        id: endpointField
                        text: settingsController.endpoint
                        placeholderText: "wss://dashscope.aliyuncs.com/api-ws/v1/inference"
                    }
                }
            }

            SettingsCard {
                heading: "运行状态"
                hint: "状态自检会检查 Fcitx5 进程、addon 是否加载、UI 进程、socket 与配置文件。"

                Column {
                    width: parent.width
                    spacing: 10

                    Row {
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
                        width: parent.width
                        height: statusText.implicitHeight + 20
                        radius: 10
                        color: "#F7F9FC"
                        border.width: 1
                        border.color: "#E6E9EF"

                        Text {
                            id: statusText
                            x: 12
                            y: 10
                            width: parent.width - 24
                            text: settingsController.statusText
                            color: "#4E5969"
                            font.pixelSize: 12
                            font.family: "monospace"
                            wrapMode: Text.WordWrap
                            lineHeight: 1.25
                        }
                    }
                }
            }

            Item {
                width: parent.width
                height: 40

                Text {
                    anchors.left: parent.left
                    anchors.right: buttonsRow.left
                    anchors.rightMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    text: settingsController.message
                    color: settingsController.message.indexOf("失败") >= 0 ? "#D92D20" : "#5A6577"
                    font.pixelSize: 12
                    elide: Text.ElideRight
                }

                Row {
                    id: buttonsRow
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    spacing: 12

                    SettingsButton {
                        label: "保存"
                        primary: false
                        onActivated: {
                            if (settingsController.save(root.selectedTheme, keyField.text, endpointField.text,
                                                        recordingHotkeyField.text, settingsHotkeyField.text))
                                keyField.text = ""
                        }
                    }

                    SettingsButton {
                        label: "保存并重启"
                        primary: true
                        onActivated: {
                            if (settingsController.save(root.selectedTheme, keyField.text, endpointField.text,
                                                        recordingHotkeyField.text, settingsHotkeyField.text)) {
                                keyField.text = ""
                                settingsController.restartService()
                            }
                        }
                    }
                }
            }

            Text {
                width: parent.width
                text: "提示：修改主题或 Key 后需要重启 UI 服务；重启只会短暂断开 addon 连接，语音会话空闲时无影响。"
                color: root.muted
                font.pixelSize: 11
                wrapMode: Text.WordWrap
            }
        }
    }

    Rectangle {
        width: 4
        radius: 2
        color: "#C4CBD8"
        visible: flick.contentHeight > flick.height
        height: Math.max(24, flick.height * flick.visibleArea.heightRatio)
        x: parent.width - 8
        y: flick.visibleArea.yPosition * flick.height
    }
}
