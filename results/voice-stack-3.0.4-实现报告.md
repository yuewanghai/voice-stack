# voice-stack 3.0.4 实现报告：稳定性与体验

日期：2026-12-05　范围：`src/qwen-asr-core`（`libqwen_asr.so.3`，ABI v3）

本轮不新增协议能力，修一处会误判断连的缺陷，并把“回调节奏”收进库内可控参数。ABI 仅做加法：`QwenAsrStats` 144 → 152 B。

## 1. 结论

| 项 | 结果 |
| --- | --- |
| 单测 | 63 passed / 0 failed / 3 ignored |
| 黑盒 | 7 条全过（新增静默、节流、中途断链） |
| 长稳 | 10 轮 start→feed→flush→final，10/10 成功，RSS 21.1 → 21.6 MB 后走平 |
| 预热实测 | 按下→TaskStarted 497 ms → 221 ms（同机同素材，延迟 2 s 后按键） |
| 节流实测 | 服务端 10 条 partial → 宿主 2 条，final 1 条 |
| 真实云端 48 kHz 自检 | 本地每块 24.8 µs，RTF(local) 0.00058，EUL 1.30 s |

## 2. 修的缺陷：`idle_timeout_ms` 误判断连

3.0.3 在 `TaskStarted` 后无条件武装静默计时，默认 6 s 无入站即 `CONN_LOST`；而 `ping_interval_ms` 默认 30 s，Pong 要 30 s 才回。用户按下键后思考 6 s 就会断链。

3.0.4 的三层判定：

1. 只在“最近一次成功上行音频不超过 `idle_timeout_ms`”时才武装；静默期直接解除计时；
2. 第一个窗口到点只记 strike 并从**此刻**再给一个完整窗口（不能用 `arm_idle()`，它会以 `last_inbound` 为基准算出已过期的截止点，导致同一 tick 立刻二次判定）；
3. 第二个窗口到点仍要求“当下 300 ms 内仍在出帧”，否则按停顿处理。

第 2、3 条不是设计时想到的，是黑盒用例先失败逼出来的：第一版在 1 s 窗口边界上连续两次判定，仍会误杀。修完后 `case5` 通过。

## 3. 统一 128 ms（撤销首块缩短）

3.0.4 初版把任务前 2 块压到 64 ms。随后两轮真人语料 A/B 否定了这个改动：64 vs 128 的 FTL 差 −1.1 ms（CI [−5.1,+2.8]）；100/100 比 128/128 慢 24–32 ms；100 首块 + 128 稳态慢 236 ms；100/160 混合慢 62 ms。服务端按自己的窗口组帧，短块只会留下残片。

**定稿已删除 `short_blocks_left` 与首块分支，`feed_pcm_ex` 一律按 `audio_frame_ms`（128）聚合。** 单测块数断言回到 7（未 flush），黑盒收尾场景 8 块。

## 4. 连接预热

`prewarm_connection`（默认 `false`）：`configure` 后建链不发 `run-task`；`start_task` 复用已就绪链路。失败只记 Debug、不上抛、不进重连。

实测（48 kHz 自检，`configure` 后等 2 s 再按键）：

| 配置 | 按下→TaskStarted | 按下→首字 | 松手→TaskFinished |
| --- | --- | --- | --- |
| 预热关 | 497 ms | 497 ms | 1 452 ms |
| 预热开 | 221 ms | 221 ms | 1 116 ms |

省下约 276 ms，正好是 TLS/WSS 握手的那一段。

**默认关闭的原因**：只建链不建任务是否计费、是否占并发配额，尚未实测。默认打开等于替宿主做收费决策。本次实测只验证了时延，没有验证计费。

## 5. 中间结果节流

`intermediate_emit_ms`：0–1000，默认 0。仅作用于 `INTERMEDIATE`；同句只留最新 pending，尾沿触发；final 到达即丢弃 pending，立即上抛。

实测：mock 每 40 ms 发一条，共 10 条 partial，配置 150 ms → 宿主收到 2 条，final 1 条，`intermediates_coalesced` 计数增加。最坏额外延迟一个 interval，不影响 final。

## 6. 统计与 ABI

`QwenAsrStats` 152 B，新增 `intermediates_coalesced`；`reserved` 保持 2 个 u64 不变，尺寸断言 80 / 152 / 32。头文件版本宏 3.0.4，21 个符号不变。

## 7. 测试与工具

- `tools/mock_ws.py`：新增 `--silent`、`--result-delay-ms`、`--intermediate-count/--intermediate-interval-ms`、`--close-after-bytes`。
- `tools/blackbox_test.py`：新增
  - `case5` 静默 3.5 s 不误判断连，收尾仍正常；
  - `case6` 10 条 partial 节流到 2 条，final 唯一；
  - `case7` 任务中强制断链，4 s 内上抛 `CONN_LOST`（断链后 `feed` 返回 1003 属正常拒绝）。
- `tools/soak_test.py`：10 轮循环，记录握手/final 时延与 RSS。
- `examples/ctrl_talk.c`：常开采集 + 240 ms ring，按下先补喂；打印按下→首包→首 partial→final；`PREWARM`、`INTERMEDIATE_EMIT_MS`、`SELFTEST_DELAY_MS` 环境开关便于对比。

## 8. 性能与边界

- 本地处理仍在几十微秒/块量级，128 ms 块预算占比 <0.03%；48 kHz 路径 soxr 开销没有因首块缩短而变化。
- 首字 FTL 的真实瓶颈仍是云端首帧返回，不是本地聚合；首块 64 ms 只削掉“等满一块”的那部分。
- `prewarm_connection` 目前只保证“链路已就绪”，不保证“任务已建”；预热连接空闲 30 s 由 Ping 维持。
- 10 轮长稳只能证明没有快速泄漏与状态污染，不能替代小时级 soak。

## 9. 未闭环

- 预热的计费/配额未实测（默认关闭的唯一原因）。
- 192 ms 切片是否进白名单仍未拍板（当前 100/128/160）。
- 渲染层 preedit、diff、稳定前缀仍归宿主；库只保证事件有序与 final 不丢。
- 故障注入目前覆盖静默、断链、节流；重复/乱序事件的下发尚未做成用例。
