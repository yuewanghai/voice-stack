# voice-stack 3.0.5 实现报告

**主题：Pong 等待窗口从派生值改为独立配置，并把链路判死规则写成契约。**

## 1. 为什么要改

旧实现里 `pong_timeout()` 返回 `2 × ping_interval_ms`。默认 30 s 间隔 → **60 s 窗口**。这个数值和实测的“远端约 61–66 s 回收空闲链路”几乎重合，导致一个很容易犯的归因错误：看到“60 秒断”，就以为是我们自己的判活缺陷，实际上是两层完全不同的超时。

改完之后三个数值各归各位：

| 层 | 归属 | 数值 | 作用 |
| --- | --- | --- | --- |
| 远端空闲回收 | DashScope 网关 | 实测 61–66 s | 不发任何帧就被回收 |
| 本地保活 Ping | 本库 | `ping_interval_ms` = 30 s | 越过远端回收点 |
| 本地 Pong 窗口 | 本库 | `pong_timeout_ms` = 15 s | 确认 Ping 之后链路还通 |

## 2. 实测依据

**直连探针**（不经本库，裸 socket 手写 WS 帧）：

| 发送时刻 | 收到 Pong | 往返 |
| --- | --- | --- |
| 0.0 s | 4.0 s | 4004 ms |
| 30.0 s | 即时 | ~0 ms |
| 60.1 s | 即时 | ~0 ms |

挂到 100 s：无 Close 帧、无服务端主动 Ping、无断开。首个 Pong 慢 4 s，说明服务端对控制帧的处理有惰性（可能批量），这是把窗口下限放在 3000 ms 的直接依据。

**库侧探针**（3.0.5 正式构建，预热 + 30 s Ping，空转 100 s，每 10 s 采样）：

```
[ 30000 ms] conn=2 task=0 pong_late=0
[ 60001 ms] conn=2 task=0 pong_late=0
[100001 ms] conn=2 task=0 pong_late=0
```

全程 `CONNECTED`，无 `CONN_LOST`、无 `RECONNECTED`。`pong_late=0` 说明 4 s 那次也没越过 5 s 的迟到阈值，15 s 窗口有充裕余量。

## 3. 代码变更

- `config.rs`：新增 `pong_timeout_ms: u64`，默认 15000，范围 3000–30000；新增校验“不得大于 `ping_interval_ms`”，违反返回 `1002`。
- `session.rs`：`pong_timeout()` 改为读配置；收到 Pong 时若 `sent_at.elapsed() > 5 s` 累加 `pong_late_count`。
- `abi.rs` / `qwen_asr.h`：`QwenAsrStats` 增加 `pong_late_count`，占用原 `reserved[0]`，**结构仍是 152 B**，ABI 符号数不变（21）。
- 版本：`3.0.4` → `3.0.5`，三处一致由 `check_version.sh` 断言。

## 4. 测试

| 用例 | 结果 |
| --- | --- |
| 单测（64 passed / 3 ignored） | 通过 |
| `config_303_keys_parse_and_validate`（补 `pong_timeout_ms` 默认、解析、2999/30001 越界、窗口>间隔） | 通过 |
| `pong_timeout_is_independent_of_ping_interval`（50 ms 间隔 + 3000 ms 窗口，1.2 s 不得判死） | 通过 |
| `pong_timeout_emits_connection_lost`（不回 Pong 时按窗口判死） | 通过 |
| 黑盒 7 条（握手期喂音、收尾、pending 不跨任务、事件与 info、静默、节流、断链） | 全部通过 |
| `ci.sh` 全量 | 通过 |

窗口独立性用例是关键：旧实现下 50 ms 间隔会在 100 ms 就判死，这条用例会立刻失败；改成配置值后 1.2 s 仍存活，证明派生关系已断开。

## 5. 判死与恢复契约（已写入设计规范 §20）

1. 周期 Ping 发出后窗口内无 Pong → 判失步，走断连。
2. 发送 `send_text`/`send_binary` 直接返回写错误（连接不存在/已关闭）→ 当场判失效，不等下一轮 Ping。
3. 两条入口收敛到同一状态流转，**不需要额外互斥**：连接态本身是权威，`CONNECTING` 期间新发送请求排队。
4. 状态只有 `DISCONNECTED / CONNECTING / CONNECTED`（+`FAILED` 终止态）。首次握手与断后重连共用同一套流程与重试配额（默认 3 次）；发起原因只进日志，不进状态枚举。
5. 每次握手得到的是全新链路；WebSocket 无续连语义。补发只覆盖“未成功上行、且该任务未收到任何识别结果”的报文；已上行过音频的任务直接 `TASK_FAILED`。
6. 重试耗尽 → `FAILED`，上抛分类错误（认证/参数/网络/超时），由宿主决定提示方式；库不碰 UI，不缓存语音。

## 6. 风险与回退

- 15 s 比旧 60 s 激进 4 倍。若真实网络出现 Pong 常在 10–14 s 才回，会开始误重连。`pong_late_count` 就是为此准备的探针：恒为 0 说明 15 s 安全；非零且接近上沿，应放宽到 20–25 s。
- 回退方式：把 `pong_timeout_ms` 调到 25000 即可，无需改代码。

## 7. 未做

- 静止链路 1 小时以上的长时间冒烟（下一轮）。
- 休眠/唤醒后的半开链路验证（下一轮）。
- 预热是否计费/占配额仍未实测，因此 `prewarm_connection` 默认仍关闭。
