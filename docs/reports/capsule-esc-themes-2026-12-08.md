# 胶囊 Esc 取消与三套主题（Phase 1 / Phase 2）

日期：2026-12-08
分支：`feature/slot-pool`
提交：`9756d09`（Phase 1）、`24e7fb7`（Phase 2）

## Phase 1：Esc 取消，删除鼠标“取消”

- addon 在 `onKeyEvent()` 中拦截 `Escape`：只在 `m_pressed && m_connected` 时消费，发送 `cancel`，并吃掉这一整段 press/release；空闲 Esc 原样放行。
- broker 新增 `cancel` 消息与 `cancelReceived(ticket_id)` 信号。
- `SessionCore::onCancelForTicket()` 只接受当前会话或当前 target 的 ticket，旧取消不会误杀新会话。
- `CapsuleClassic` 删除右侧“取消”文字，`timer` 右边距从 60 px 收回 18 px。
- 正常态胶囊固定为 460×68；Error 540×92。

## Phase 2：三套主题

`Capsule.qml` 退化为 `Loader` 分发器，三套皮肤共享同一个 `voiceController` 和尺寸契约，不复制状态机。

| 主题 | 切换 | 视觉 |
| --- | --- | --- |
| classic | 默认 | 白底细边、状态点、12 格电平 |
| ribbon | `--capsule-theme ribbon` / `VOICE_UI_CAPSULE_THEME=ribbon` | 磨砂白长胶囊、蓝青连续波形 |
| aurora | `--capsule-theme aurora` / `VOICE_UI_CAPSULE_THEME=aurora` | 浅色玻璃面、蓝紫渐变细边、状态圆环、微型频谱 |

非法主题值回退 `classic`。三套均不使用实时高斯模糊。

## 测试

- `ctest --test-dir build/ui`：5/5 通过。
- `voice-ui-broker-tests` 9 个用例，新增 `escapeCancelFlow`、`staleCancelDoesNotKillNewSession`。
- 三套主题分别用 `--demo --snapshot` 渲染 760×150 帧，无 QML 运行时错误；环境变量切换也已验证。
- 非法主题 `foo` 正确回退并打印 warning。

## 仍未覆盖

- 没有替换当前桌面正在运行的 fcitx5 插件；真实 Esc→addon→broker 的端到端按键链路需要安装新 `libvoicebroker.so` 并重启 fcitx5 后才能验收。
- 鼠标“取消”入口已按需求移除，取消只剩 Esc 与失焦/断开路径。
