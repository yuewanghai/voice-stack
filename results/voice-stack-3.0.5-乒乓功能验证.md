# voice-stack 3.0.5 保活（Ping/Pong）功能验证报告

- 日期：2026-12-05
- 被测构建：`qwen-asr-core` 3.0.5（`libqwen_asr.so.3`，stats 152 B，21 符号）
- 云端：`qwen-audio-3.1-asr-flash-message` @ `wss://dashscope.aliyuncs.com/api-ws/v1/inference`
- 目的：验证 `pong_timeout_ms` 独立配置后在真实链路与故障注入下是否按契约工作，而不是只看窗口数值是否写对。

## 1. 结论摘要

**功能层面达到预期，但“判死有多快”与上一轮我给你的口头估算不一致，需要更正。**

| 验证点 | 结果 |
| --- | --- |
| Pong 窗口独立于 Ping 间隔 | 通过（单测 + 黑盒） |
| 正常回 Pong 时不误杀 | 通过（mock 12 s、真云 300 s 均 0 次 `CONN_LOST`） |
| 不回 Pong 时按窗口判死 | 通过（mock 6.99 s = 4 s Ping + 3 s 窗口；真云 30.28 s = 15 s Ping + 15 s 窗口） |
| 迟到 Pong 不判死且计数 | 通过（延迟 5.2 s，`pong_late_count=1`） |
| 上行/对端断链立即判死 | 通过（单测 20 ms 内；黑盒 962 ms） |
| 判死后退避重连、重连后可用 | 通过（mock 重连 1 条新连接并出字；真云恢复后 0.28 s 重连） |
| Ping 禁用时不判死 | 通过（6 s 无 `CONN_LOST`，0 次 Ping） |
| “服务器 2–3 s 没动静就判超时” | **未达成，且在 Pong 路径上做不到**（见 §5） |

## 2. 测试改造

### 2.1 mock 服务端（`tools/mock_ws.py`）

新增两个故障开关，并把写帧串行化（延迟 Pong 会由定时器线程写入，和读循环共用 socket）：

| 开关 | 行为 |
| --- | --- |
| `--no-pong` | 收到 Ping 记录日志但不回 Pong，连接保持打开 |
| `--pong-delay-ms N` | 延迟 N ms 再回 Pong，用于验证“迟到但在窗口内” |
| `--life` | 延长 mock 存活时间，容纳 12–14 s 用例 |
| 连接编号 | `open/ping/close` 日志带 `conn` 序号，可断言是否真的重建了链路 |

### 2.2 黑盒（`tools/blackbox_test.py --slow`）

原 7 条保持默认执行；新增 5 条放入 `--slow` 组（约 45 s），避免日常 CI 变慢。同时补了 `get_stats` / `last_error` 的 ctypes 声明与 `QwenAsrStats` 152 B 布局。

### 2.3 真云半开链路

本机无 root，无法用 `iptables`/`ss -K` 制造半开，改用三层组合：

1. 本地 TCP 转发代理（`127.0.0.1 → dashscope:443`），对代理发 `SIGSTOP`：进程停止转发，内核仍 ACK，客户端看到的是“TCP 连着但对端不响”，不产生 FIN/RST；`SIGCONT` 恢复。
2. 直接用 `127.0.0.1` 做 endpoint 会被服务端按 SNI 拒绝（实测 `openssl -servername 127.0.0.1` 返回 `errno=104`），因此用 `LD_PRELOAD` 钩住 `getaddrinfo`，把 `dashscope.aliyuncs.com` 解析到 `127.0.0.1`，URL 仍用合法域名，SNI 与证书校验均正常。
3. 探针 `prewarm_connection=true`、不建任务：隔离 `idle_timeout`，只让 Pong 窗口参与判定；`ping_interval_ms=15000`、`pong_timeout_ms=15000`（受“窗口 ≤ 间隔”约束，这是能得到的最短判死组合）。

## 3. 单测结果

`cargo test --release`：**67 passed / 0 failed / 3 ignored**（3.0.5 前为 64 passed，新增 3 条）。

| 新增用例 | 验证内容 | 结果 |
| --- | --- | --- |
| `send_error_triggers_connection_lost_without_pong` | `send_binary` 返回 Err 时 1 s 内断链，`last_error` 不含 Pong（窗口拉满 15 s、Ping 30 s 作反证） | 通过（约 20 ms） |
| `pong_timeout_reconnects_once` | 失步后只重连一次，不并发重复建链 | 通过（首连 + 1 次重连） |
| `ping_disabled_ignores_pong_timeout` | `ping_interval_ms=0` 时 1.5 s 内不判死、不发 Ping | 通过 |

## 4. 黑盒结果（mock，进程外）

| 用例 | 实测 | 判据 | 结果 |
| --- | --- | --- | --- |
| 保活判死与重连 | 判死 6990 ms；重连 2 条连接；重连后出字；`pong_late=0` | 7000±1500 ms（4 s + 3 s） | 通过 |
| 正常 Pong 不误杀 | 12 s 无 `CONN_LOST`；Ping 3 次；`pong_late=0` | 0 次判死、0 迟到 | 通过 |
| 迟到 Pong 计数 | 5.2 s 迟到 Pong 未判死；`pong_late=1` | 窗口 6 s 内到达、计数 ≥1 | 通过 |
| 发送失败立即断链 | 962 ms 内 `CONN_LOST`，原因不含 Pong | ≤3.5 s 且不走 Pong 路径 | 通过 |
| Ping 禁用不判死 | 6 s 无 `CONN_LOST`、未发 Ping | 0 次判死 | 通过 |

原 7 条回归全过（握手期喂音 / 收尾顺序 / pending 不跨任务 / 事件与输入信息 / 静默不误判 / 中间结果节流 / 中途断链）。

需要说明一处口径：黑盒“发送失败”用例里，最先报出来的是**读方向**的 `Connection reset`（962 ms），不是写方向错误。写方向 `send_binary → Err` 的独立路径由单测 20 ms 证明，两条路径都收敛到 `CONN_LOST`，没有互相依赖。

## 5. 真云半开结果与“15 s”口径更正

### 5.1 实测

| 时刻 | 事件 |
| --- | --- |
| 0.30 s | 预热建链 `CONNECTED` |
| 4.50 s | `SIGSTOP` 代理，链路静默 |
| 15.0 s | 首个保活 Ping 发出（连接建立后按间隔排期） |
| 30.28 s | `CONN_LOST`，`last_error=network: Ping 后未收到 Pong 应答（连续 2 次）` |
| 40.06 s | `SIGCONT` 恢复代理 |
| 40.34 s | `RECONNECTED`（恢复后 0.28 s） |

静默 5 分钟对照（真云直连、预热、30 s Ping）：59 次采样全部 `CONNECTED`，`pong_late=0`，无 `CONN_LOST`、无 `RECONNECTED`。

### 5.2 更正

我上一轮说“15 s 窗口 ≈ 15 s 判死”，这是错的。实际判死时延是：

\[
T_{detect} \le ping\_interval\_ms + pong\_timeout\_ms
\]

- 本次测试配置 15 s + 15 s → 实测 30.28 s；
- 默认 30 s + 15 s → 最坏 **45 s**，最好 15 s（刚好在 Ping 发出后断）；
- “窗口 ≤ 间隔”的校验决定了**不可能**用 15 s 窗口做出 15 s 以内的判死；
- 首 Pong 实测最慢 4.0 s，窗口压到 3 s 以下会开始误杀，因此“Pong 路径 2–3 s 判死”在这个端点上不可实现。

**你之前说的“服务器 2–3 s 没收到就算很超时”，在库里对应的是另一条路径**：上行写失败或读方向 RST，实测 0.96 s 就判死（黑盒），单测 20 ms。Pong 只负责“链路静默但 TCP 还连着”这一种情况，而它天然是分钟级的慢检测。

### 5.3 一个附带观察（非本次改动引入，文档已有取舍）

用连续无停顿的 70 s 人声喂入时，只要服务端超过约 6 s 不返回任何消息，`idle_timeout` 的 2×窗口会先于 Pong 判死（`last_error=timeout: 服务端静默超过 6000 ms`）。这是 §19 已写明的既有取舍（“连续说话期间服务端不返回消息仍判死”），不是 3.0.5 回归；但它解释了为什么半开测试必须用“预热空闲链路”来隔离，否则测到的是 idle 而不是 Pong。

另外，半开恢复后约 15 s（下一次 Ping 时刻）出现了对端 `peer closed connection without sending TLS close_notify`，1.3 s 内自动重连；**复跑一次完全复现**（两次都在恢复后 15.0 s）。原因不是窗口判定：暂停期间库已发起重连，TCP 被内核接受、TLS 在恢复后才完成，服务端随后回收这条“握手跨暂停”的连接。也就是说，这是代理暂停法引入的边界，生产路径（恢复后新建 TCP）不含这个时序。黑盒已单独验证“重连后新建任务可正常出字”。

## 6. 建议选项

1. **保持 30 s / 15 s（推荐）**：判死最坏 45 s，但 5 分钟零误杀，Ping 流量可忽略。半开是低频事件，慢检测可接受；真正的“按了没反应”由写/读错误在 1 s 内兜住。
2. **改默认 15 s / 15 s**：判死最坏 30 s，代价是 Ping 频率翻倍（控制帧，带宽可忽略，服务端配额影响未实测）。若你在意“链路死了多久才发现”，这是不改协议前提下能做到的最好值。
3. **压窗口换速度（不推荐）**：窗口 6 s + 间隔 6 s → 最坏 12 s，但首 Pong 4.0 s 的余量只剩 2 s，弱网/服务端抖动的误杀概率明显上升，且与 §20.4 用 `pong_late_count` 回退的策略矛盾。

我的意见：选 1 或 2，不要选 3。库的职责是“别把还能用的链路判死”，而不是“尽快发现已经死了的链路”；后者应该由写失败和读错误承担，这两条已经是秒级。

## 7. 未完成 / 待确认

- “恢复后 15 s 再次被 peer close”已两次复现，归因为“握手跨暂停”的连接被服务端回收；未在真实生产时序下复测（需另做“恢复后全新 TCP”的长稳）。
- 任务进行中的半开（带 `idle_timeout`）未单独测：当前会被 idle 先判死，语义上属于 §19 的取舍，不属于 §20 窗口。
- 预热是否计费/占配额仍未实测，默认继续关闭。

## 8. 复现命令

```bash
cd src/qwen-asr-core
cargo test --release
python3 tools/blackbox_test.py --lib target/release/libqwen_asr.so.3 --slow
python3 /tmp/run_halfopen.py          # 真云半开，约 60 s
```

测试脚本与探针：`tools/mock_ws.py`、`tools/blackbox_test.py`、`/tmp/halfopen_proxy.py`、`/tmp/dns_hook.c`、`/tmp/halfopen_probe.c`、`/tmp/run_halfopen.py`。代理与 DNS 钩子仅测试用，未进入交付包。
