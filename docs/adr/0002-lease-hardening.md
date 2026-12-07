---
status: accepted
date: 2026-12-07
deciders: yuewanghai
---

# ADR-0002：租约采用软/硬两阶段 + 独立看门狗

## 背景

宿主（UI）崩溃、卡死或停止续租时，ASR 不能继续无限上传音频。早期做法是“租约到期直接 Reset”，误杀短暂卡顿的 UI；也有“只看墙钟”的方案，但墙钟 300 s 太长，无法覆盖前端崩溃。

## 决策

- UI 每 1 s 发一次 `lease`。
- 软 TTL 3 s：只置 `suspect`、warn，不杀任务、不改状态、不推错误。
- 硬 TTL 4.5 s：flush 残尾、发 `finish-task`、`state=finishing`、`last_error=1012`。
- 硬到期后再等 1.5 s；仍未 finished 则 Reset 回 idle。总上限 6 s。
- 独立 `lease-watchdog` 线程 250 ms 一跳，不依赖 T1；T1 卡住时仍能收尾。
- `finishing` 期间不判租约：松键后停租是正常行为。
- 墙钟 300 s 保留为第二条兜底，解决“UI 活着但松键事件丢失”。

## 后果

- UI 短暂卡顿不会丢当前句；观察窗内补租会清 `suspect` 并累计 `late_count`。
- 硬到期后 `feed_pcm` 可能返回 1012 或 1003；UI 必须以快照 `last_error` 判型。
- `destroy` 必须先停并 join 看门狗，避免销毁后线程仍访问句柄。

## 被否决

- 租约到期直接 Reset：误杀短卡顿。
- 只靠墙钟：300 s 内前端崩溃会一直上传。
- 把看门狗放 T1：T1 卡住时看门狗也停，失去意义。
