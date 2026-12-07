---
status: accepted
date: 2026-12-07
deciders: yuewanghai
---

# ADR-0003：UI 由单一 VoiceSessionController 持有 ASR/capture 句柄

## 背景

UI 需要同时操作 ASR 与 capture。如果 HUD、Workbench、Fcitx 面板各自调用库，会出现多个 writer、重复 start、lease 定时器多个、销毁顺序混乱。

## 决策

- `VoiceSessionController` 是唯一持有 ASR/capture 句柄的对象，无界面。
- HUD 与 Workbench 只消费 controller 的信号，不直接调用 C ABI。
- controller 管 writer epoch、lease 定时器、状态机、错误文案。
- 多订阅只用于“主控制器 + 日志旁路”，不用于多任务。

## 后果

- 一个句柄一个 writer，帧序与状态一致。
- UI 组件可替换（Fcitx 面板/测试壳），不影响库契约。
- controller 成为唯一需要处理线程切换的地方：快照回调只拷贝，投递到 UI 线程。

## 被否决

- 视图直接调库：多 writer、生命周期不可控。
- 每个视图各自 create：多会话、多 lease、资源翻倍。
