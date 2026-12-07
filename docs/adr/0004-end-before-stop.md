---
status: accepted
date: 2026-12-07
deciders: yuewanghai
---

# ADR-0004：`capture_end` 必须先于 `dispatch("stop")`

## 背景

早期文档写“`capture_end` 与 `stop` 任意先后等价”。实际测试发现，先 `stop` 会让 ASR 进入 `finishing`，之后采集层送来的尾音被 `1003` 拒绝，最后一句尾字可能丢失。

## 决策

- 松键路径固定为：`capture_end()` → `dispatch("stop")`。
- `end` 内部先等 `tail_ms`，把松键后的尾音采进来，再停喂、关麦、清 ring。
- 文档、头文件、UI controller 必须一致；不再提供“任意顺序等价”的兼容承诺。

## 后果

- 最后一句更完整；代价是松键后多等最多 `tail_ms`（默认 256 ms）。
- 采集层与 ASR 的控制线仍是独立的，但顺序有契约。
- 旧文档中的“任意先后等价”标记为撤回，归档保留。

## 被否决

- 任意顺序等价：会丢尾音，且无法在测试中稳定复现“有时丢、有时不丢”。
- 由采集层替宿主发 stop：越权，采集层不应知道任务状态机。
