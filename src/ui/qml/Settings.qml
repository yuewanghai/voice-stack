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
                hint: "按住录音键说话，松开结束；设置键用于打开本窗口。录音键支持 F1–F24、Insert 或带 Ctrl/Alt/Super 的组合；取消键只在录音中生效，默认 Esc。"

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

                    Item { width: 1; height: 4 }

                    Text {
                        text: "取消录音键"
                        color: root.ink
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                    }

                    SettingsHotkeyField {
                        id: cancelHotkeyField
                        text: settingsController.cancelHotkey
                        placeholderText: "点击后按下 Esc、Backspace 或 Ctrl+Backspace"
                        captureCancelKeys: true
                    }
                }
            }

            SettingsCard {
                heading: "采集策略"
                hint: "默认开启实时采集：麦克风保持热态，音频只留在本地环形缓冲，按键后才上传或识别；空闲只保留最近 1 秒。关闭后会真正停止麦克风，首字延迟回到冷启动水平。"

                Column {
                    width: parent.width
                    spacing: 10

                    Row {
                        spacing: 10

                        SettingsButton {
                            label: settingsController.realtimeCapture ? "实时采集：开" : "实时采集：关"
                            primary: settingsController.realtimeCapture
                            onActivated: settingsController.setRealtimeCapture(
                                             !settingsController.realtimeCapture)
                        }
                    }

                    Text {
                        width: parent.width
                        text: "开启时：空闲麦克风流仍打开，但只有按住录音键后音频才会进入 ASR 和云端；空闲缓冲 1 秒。关闭时：每次松键后关闭麦克风流并清空缓冲，下次按键重新开麦。"
                        color: root.muted
                        font.pixelSize: 11
                        wrapMode: Text.WordWrap
                    }
                }
            }

            SettingsCard {
                heading: "句间拼接"
                hint: "同一段口述里出现多个识别句时，用哪种方式连接。换行适合文档，空格适合聊天，句号适合正式文本。"

                Column {
                    width: parent.width
                    spacing: 10

                    Row {
                        spacing: 10

                        SettingsButton {
                            label: "换行"
                            primary: settingsController.sentenceSeparator === "newline"
                            onActivated: settingsController.setSentenceSeparator("newline")
                        }

                        SettingsButton {
                            label: "空格"
                            primary: settingsController.sentenceSeparator === "space"
                            onActivated: settingsController.setSentenceSeparator("space")
                        }

                        SettingsButton {
                            label: "句号"
                            primary: settingsController.sentenceSeparator === "period"
                            onActivated: settingsController.setSentenceSeparator("period")
                        }
                    }

                    Text {
                        width: parent.width
                        text: "当前：" + (settingsController.sentenceSeparator === "space" ? "空格"
                                         : settingsController.sentenceSeparator === "period" ? "句号" : "换行")
                        color: root.muted
                        font.pixelSize: 11
                    }
                }
            }

            SettingsCard {
                heading: "语音服务"
                hint: "内置唯一识别模型，不提供 Endpoint 编辑。API Key 优先保存在系统密钥环；密钥环不可用时回退到权限 0600 的本地文件。"

                Column {
                    width: parent.width
                    spacing: 12

                    Rectangle {
                        width: parent.width
                        height: 78
                        radius: 10
                        color: "#F7F9FC"
                        border.width: 1
                        border.color: "#E6E9EF"

                        Column {
                            anchors.left: parent.left
                            anchors.right: parent.right
                            anchors.leftMargin: 14
                            anchors.rightMargin: 14
                            anchors.verticalCenter: parent.verticalCenter
                            spacing: 3

                            Text {
                                text: "内置模型"
                                color: root.muted
                                font.pixelSize: 11
                            }

                            Text {
                                width: parent.width
                                text: settingsController.modelName
                                color: root.ink
                                font.pixelSize: 14
                                font.weight: Font.DemiBold
                                elide: Text.ElideRight
                            }

                            Row {
                                width: parent.width
                                spacing: 6

                                Text {
                                    text: "阿里云百炼 · 唯一内置，不支持切换"
                                    color: root.muted
                                    font.pixelSize: 11
                                }

                                Text {
                                    id: modelLink
                                    text: "打开控制台 ↗"
                                    color: "#4D6BFE"
                                    font.pixelSize: 11

                                    MouseArea {
                                        anchors.fill: parent
                                        anchors.margins: -4
                                        cursorShape: Qt.PointingHandCursor
                                        onClicked: Qt.openUrlExternally(settingsController.modelUrl)
                                    }
                                }
                            }
                        }
                    }

                    Text {
                        text: "API Key"
                        color: root.ink
                        font.pixelSize: 12
                        font.weight: Font.DemiBold
                    }

                    SettingsField {
                        id: keyField
                        password: true
                        showToggle: true
                        text: ""
                        placeholderText: settingsController.hasKey
                                         ? "已配置 " + settingsController.apiKeyMasked + "，留空不修改"
                                         : "sk-..."
                    }

                    Text {
                        width: parent.width
                        text: "存储位置：" + settingsController.keyStorageLabel
                        color: root.muted
                        font.pixelSize: 11
                    }

                    Text {
                        width: parent.width
                        text: "配置文件：" + settingsController.configPath
                        color: root.muted
                        font.pixelSize: 11
                        elide: Text.ElideMiddle
                    }
                }
            }

            SettingsCard {
                heading: "启动与守护"
                hint: "开机自启通过桌面自启动入口实现；守护由 systemd 在异常退出时自动拉起。两项都只影响当前用户。"

                Column {
                    width: parent.width
                    spacing: 10

                    Row {
                        spacing: 10

                        SettingsButton {
                            label: settingsController.autostartEnabled ? "开机自启：开" : "开机自启：关"
                            primary: settingsController.autostartEnabled
                            onActivated: settingsController.setAutostartEnabled(
                                             !settingsController.autostartEnabled)
                        }

                        SettingsButton {
                            label: settingsController.watchdogEnabled ? "异常拉起：开" : "异常拉起：关"
                            primary: settingsController.watchdogEnabled
                            onActivated: settingsController.setWatchdogEnabled(
                                             !settingsController.watchdogEnabled)
                        }
                    }

                    Text {
                        width: parent.width
                        text: "关闭开机自启会写入当前用户的 autostart 覆盖文件；关闭异常拉起会写 systemd drop-in，下次服务启动生效。"
                        color: root.muted
                        font.pixelSize: 11
                        wrapMode: Text.WordWrap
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

            SettingsCard {
                heading: "版本与 GitHub"
                hint: "这里显示当前安装的包版本。源码、问题反馈与更新说明都在 GitHub 仓库；点击链接会用系统浏览器打开。"

                Column {
                    width: parent.width
                    spacing: 8

                    Row {
                        width: parent.width
                        spacing: 8

                        Text {
                            text: "安装版本"
                            color: root.muted
                            font.pixelSize: 11
                        }

                        Text {
                            text: settingsController.appVersion
                            color: root.ink
                            font.pixelSize: 12
                            font.weight: Font.DemiBold
                        }

                        Text {
                            text: "· 产品线 " + settingsController.productVersion
                            color: root.muted
                            font.pixelSize: 11
                        }
                    }

                    Text {
                        id: githubLink
                        text: "GitHub 仓库 ↗  github.com/yuewanghai/voice-stack"
                        color: "#4D6BFE"
                        font.pixelSize: 12

                        MouseArea {
                            anchors.fill: parent
                            anchors.margins: -4
                            cursorShape: Qt.PointingHandCursor
                            onClicked: Qt.openUrlExternally(settingsController.githubUrl)
                        }
                    }

                    Text {
                        width: parent.width
                        text: "公开仓库提供英文 README、构建说明、变更记录和已知限制。"
                        color: root.muted
                        font.pixelSize: 11
                        wrapMode: Text.WordWrap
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
                            if (settingsController.save(root.selectedTheme, keyField.text,
                                                        recordingHotkeyField.text, settingsHotkeyField.text,
                                                        cancelHotkeyField.text))
                                keyField.text = ""
                        }
                    }

                    SettingsButton {
                        label: "保存并重启"
                        primary: true
                        onActivated: {
                            if (settingsController.save(root.selectedTheme, keyField.text,
                                                        recordingHotkeyField.text, settingsHotkeyField.text,
                                                        cancelHotkeyField.text)) {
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
