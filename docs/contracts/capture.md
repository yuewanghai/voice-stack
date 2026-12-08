---
status: current
version: 5.0.0-alpha.1
verified_commit: 8548749
scope: src/capture
---

# 采集层契约（src/capture）

本文定义 `qwen_capture` 与宿主、ASR 之间的边界。实现细节可以改，**契约不能私改**。

## 1. 定位

`src/capture` 把下面这段封成一个库：

```text
真实麦克风 → PipeWire stream → ring（默认 1024 ms，5.0 UI 配 8192 ms） → 16 kHz/mono/S16_LE → qwen_asr_feed_pcm
```

它只做采集与喂帧，不做任务状态机、不做网络、不做文本、不做 UI。

## 2. 公共 ABI

头文件：`src/capture/include/qwen_capture.h`。ABI 4，SONAME `libqwen_capture.so.4`。导出 18 个符号：

| 符号 | 作用 |
| --- | --- |
| `qwen_capture_abi_version` | 返回 ABI 主版本 |
| `qwen_capture_create` | 创建采集器，不打开麦克风 |
| `qwen_capture_destroy` | 隐式 end、断流、释放 |
| `qwen_capture_bind` | 绑定 ASR 句柄，只在未录音时允许 |
| `qwen_capture_route` | 录音中切换目标 ASR 句柄（A/B/C 槽位池） |
| `qwen_capture_begin` | 开麦、回捞 pre-roll、开始喂帧；`ending` 时接管现有流 |
| `qwen_capture_end` | **同步**停止喂帧、收 tail；不关流、不清 ring |
| `qwen_capture_end_async` | **异步**排队收尾，立即返回；tail 在独立线程完成 |
| `qwen_capture_is_ending` | 查询异步收尾是否仍在进行 |
| `qwen_capture_set_active` | 焦点变化：暂停/恢复 ASR 消费（ring 仍写） |
| `qwen_capture_mark_preroll_floor` | 锁屏隐私边界：禁止回捞此前的音频 |
| `qwen_capture_begin_ex` | 带 per-session pre-roll/tail 的 begin |
| `qwen_capture_end_async_ex` | 带 per-session tail 的异步 end |
| `qwen_capture_end_now` | 叫醒正在 sleep 的 tail，按当前写位置立即 flush |
| `qwen_capture_trim_idle` | 空闲裁剪：只保留最近 `keep_ms`，录音/收尾中拒绝 |
| `qwen_capture_suspend` | 真正停采：停 PipeWire、清 ring、置 pre-roll 下限 |
| `qwen_capture_resume` | 解除挂起；不立即开麦，下一次 begin 冷启动 |
| `qwen_capture_stats` | 读采集统计 JSON |

> 5.4 新增 `trim_idle` / `suspend` / `resume`，ABI 主版本从 3 升到 4；5.3 新增 `qwen_capture_end_now`，ABI 从 2 升到 3。`end_async` / `is_ending` 仍是旧符号；新宿主必须用 `is_ending` 或轮询收尾完成，不能假设 `end_async` 返回 0 就已经关麦。`end_now` 只对已经排队的 tail 生效；tail 还没开始时，宿主应先 `end_async_ex(0)` 启动 flush，再等 `is_ending==0`。

## 3. 默认配置

| 字段 | 默认 | 约束 |
| --- | --- | --- |
| `ring_ms` | 1024 | 16k 下必须是 2 的幂样本数且 ≥100 ms；1024 合法，640 不合法。5.0 UI 默认显式配 8192，给 Finalizing 重按与旧 final 交付留 8 s 余量；库默认仍是 1024，其他调用方不受影响 |
| `preroll_ms` | 256 | ≤ ring_ms；按 64 ms 网格向下取整；0–640 |
| `tail_ms` | 256 | 0–640；按 32 ms 网格向下取整 |
| `tail_min_ms` | 128 | 0–640；按 64 ms 网格向下取整，且不超过 `tail_ms`；0 表示不启用提前收尾 |
| `resampler` | `"sw"` | 5.0 只实现 `sw`；传 `pw` 返回 1002，不静默降级 |
| `target_rate` | 16000 | 只接受 16000 |
| `target_channels` | 1 | 只接受 1 |
| `target_format` | `"s16"` | 只接受 s16 |

`preroll_ms` 是 begin 时从 ring 回捞的历史音频长度。2026-12-08 性能实测后默认改为 256：55 条有效录音里，256 ms 在“按键前已开口 200 ms”场景首字中位 242 ms、完全一致率 89.1%；512 ms 首字 499 ms、完全一致率 81.8%。

begin 时不再做“有语音就整段 256 ms”的二值门控，而是按 64 ms 决策网格、16 ms 子窗选一段“结束点距按键不超过 64 ms”的连续语音后缀：

- 前导静音裁掉，pre 长度取 64/128/192/256 ms；
- 首个有声子窗之前再保留 32 ms 护栏，接住爆破音/擦音的弱起始，最终长度仍按 64 ms 网格取整；
- 噪声底取按键前约 1 s 的 20 分位，门限为底噪 +9.5 dB（高门限）与 +5 dB（低门限），并保留绝对下限；
- 峰值路径用于接住 20–30 ms 的短促辅音；
- 末次语音结束点距按键超过 64 ms 时判为上一句尾巴，pre 直接为 0；
- 段内允许最多 32 ms 静音空隙，但不拼接更远的孤立语音块。

用户先按键、后开口时，256 ms 空白会把首字从 586 ms 拖到 742 ms；新逻辑会裁到 0，且不会出现“32 ms 孤立首帧”。冷启动 ring 里不足配置值时，能回捞多少算多少；探针冷启动常为 0。

tail 使用同一套 64 ms 网格/16 ms 子窗：松键后至少等 `tail_min_ms`，之后每 5 ms 检查一次最近的语音后缀；若末次语音距当前已超过 64 ms，说明尾音已经收完，提前进入 flush。`tail_min_ms=0` 恢复“始终等满 `tail_ms`”。提前收尾只改变墙钟等待，不改变“先 flush 再 stop”的顺序。

2026-12-08 固定 pre 长度对照（同一批 55 条真人录音、同一参考文本）：128 ms 首字 P50 231.1 / P90 261.8 ms、CER 均值 3.72%；192 ms 首字 P50 170.9 / P90 206.2 ms、CER 均值 3.64%。192 ms 是当前 64–256 ms 区间内首字与质量较平衡的点；256 ms 的旧数据首字 P50 242.8 ms（参考文本不同，不与前两行直接做质量对比）。

## 4. 生命周期

```text
create（探测设备，不开麦）
  → bind(asr)
  → begin(task)        冷启动开麦；已有健康流则复用；回捞 pre-roll、开始喂
  → set_active(0/1)    焦点暂停/恢复 ASR 消费，可多次；ring 始终写
  → route(asr2)        录音中切到备用句柄；旧句柄仍可继续收尾
  → end_async()        立即返回；tail 在独立线程完成，**不关流、不清 ring**
  → begin(task)        复用同一条流；ring 继续写，pre-roll 直接回捞
  → end() / destroy()  同步收尾；destroy 才显式关流
```

### 4.1 `bind`

- 必须在首次 `begin` 前调用，否则 `begin` 返回 1003。
- 可重复 bind 更换 ASR 句柄，但只在未录音时允许；录音中 bind 返回 1003。
- 只保存裸指针，不持有 ASR 所有权。ASR 先 destroy 时，采集层下一次 `feed_pcm` 会拿到 1001 并自我止损（关麦）。

### 4.1.1 `route`

- 与 `bind` 的差别：**允许在 `recording=1` 时调用**，不做 `end → bind → begin`。
- 实现只改 `bound` 原子槽并 `feed_generation+1`；drain 线程**每一轮都重读 `bound`**，不是启动时缓存。切换瞬间旧句柄可能还会收到一帧，调用方必须保证旧句柄在 `end` 之前不被 destroy。
- 新句柄尚未 `start` 时 `feed_pcm` 返回 1003，帧留在 ring 不推进读指针；`dispatch("start")` 成功后自然补喂。这是槽位池“第二段开头不丢”的基础。
- 返回：0；1001 cap/asr 为空。没有录音中状态机检查，也不做隐式 end/bind/begin。
- `route` 不负责旧句柄的 tail 归属：切走后旧句柄若还没 `stop`，它收不到新帧。宿主需要先决定“旧尾字”和“新开头”哪个优先；5.0 的选择是新会话接管时立即 `stop` 旧槽。

### 4.2 `begin`

- 可以早于 `dispatch("start")` 调用。此时 `feed_pcm` 返回 1003，帧被拒且不推进读指针，音频留在 ring 里等任务起来。
- 内部用 `has_fed_successfully` 区分“任务还没起”（继续等）与“任务已结束”（关麦）。
- 返回：0 已开始；1001 cap 为空；1003 已录音或未 bind；2001 设备打开失败；2002 权限被拒。

### 4.2.1 `begin` 在 tail 窗口内接管

- 条件：`ending=1`，且收尾线程还没拿到 `end_gate` 完成收尾；`backend` / `drain` 仍存在。
- 动作：代际 +1、`ending=0`、取走并 detach 收尾线程（不 join）、`feed_generation+1`、`recording=1`、`stop_drain=0`。
- ring **不清空**，从当前写指针 `seek_preroll(preroll_ms)` 重新定位。这样第二次按下前的 pre-roll（包括 prearm 期间已经写入的音频）不会丢。
- 返回 0，不重新开麦。流在 end 后本来就保持常开，因此不再依赖 tail 窗口；只有设备错误导致 `backend` 缺失时才走冷启动重开。
- 快速重按走 `begin_ex(..., 0, 0)`：新会话 pre-roll/tail 都为 0，按 release/press 截断，不做桥接。
- `begin` 接管和 `end_async` 的收尾线程用 `end_gate` 互斥；谁先拿到 gate 谁决定“复用流”还是“真正关麦”。

### 4.3 `end`、`end_async` 与 `stop` 的顺序（硬契约）

**逻辑顺序仍是先收尾采集、再 `dispatch("stop")`。** 但 `end_async` 允许宿主立即返回：

```text
按键松开
  → capture_end_async()   立即返回；tail 在独立线程采
  → 宿主轮询 is_ending() / 或等下一次 begin 接管
  → tail 完成 / 被接管后
  → dispatch("stop")      再让 ASR flush + finish
  → dispatch("lease")     停止；finishing 期不判租约
```

原因：如果先 `stop`，ASR 已进入 `finishing`，后续尾音会被 `1003` 拒绝，最后一句的尾字可能丢失。`end_async` 只是把“等 tail”从 UI 线程挪走，不改变这个顺序。

- `end()` 是同步兼容接口：内部调用 `end_async` 后 `join` 收尾线程。
- `end_async()` 幂等：未录音时返回 0；已在 ending 时返回 0，不重复起线程。
- `end_async()` 返回 0 **只表示收尾已排队**，不代表流已关；必须用 `is_ending()` 确认。
- `end` 不替宿主发 stop；stop 是 ASR 侧动作。UI 的 `AsrCaptureBackend` 在 tail 完成后才补 `stop`；若新会话先接管，则在接管时立即补旧 `stop`。
- 快速重按的切分路径调用 `end_now`：旧段 flush 到调用时写位置后立即 `stop`，新段 `begin_ex(0,0)`。这是串行 flush，不是 press 样本位置的精确切分；press→begin 之间的音频可能落在两段之外，详见 `docs/design/rapid-repress-tail-window.md`。

### 4.4 `set_active`

- `active=0`：只停 drain 喂 ASR；**ring 继续写**，PipeWire 流不关。
- `active=1`：恢复喂帧；只移动读指针跳过暂停期积压，**不擦样本**，后续 begin 的 pre-roll 仍能回捞。
- 三层语义分别由 stream（常开）、`active` 写阀门（恒真）、`feed_enabled` 消费阀门控制；锁屏隐私边界用 `mark_preroll_floor`。
- 创建后默认 active=1；重复设置同值返回 0。

## 5. 数据面契约

采集层调用 `qwen_asr_feed_pcm(cap->asr, pcm, bytes)`，并按下表处理返回码：

| 返回 | 采集层动作 |
| --- | --- |
| 0 | 推进 ring 读指针，计入 `fed_bytes` |
| 1002 | 不应发生；计入 `rejected_bytes`，丢该段并告警 |
| 1003 首次喂帧前 | 任务未 start，正常等待，不关麦 |
| 1003 首次成功喂帧后 | 任务已结束（stop/超时/租约/cancel），立即关麦清 ring；**`ending=1` 的 tail 窗口例外：只 backoff，不提前关麦** |
| 1004 | 队列满；退让后重试，不推进读指针 |
| 1001 | ASR 已销毁；立即关麦并上报 1014/2001 类错误 |

**关键**：`feed_pcm` 返回非 0 时库确实没有消费该段数据；采集层不能假设“已经塞进去了”。

## 6. 统计口径

`qwen_capture_stats` 字段：

| 字段 | 含义 |
| --- | --- |
| `ring_fill_ms` | 当前 ring 待发送音频时长（毫秒，不是帧） |
| `preroll_ms` | 本次 begin 实际回捞到的历史音频时长（64 ms 网格） |
| `preroll_floor_rms` | 本次 pre 门控噪声底（S16 RMS） |
| `preroll_threshold_rms` | 本次 pre 门控高门限（S16 RMS） |
| `preroll_voice_gap_ms` | 末次语音结束点距按键的毫秒数；无语音为 0 |
| `preroll_voiced_blocks` | 判为有语音的 64 ms 块数 |
| `tail_actual_ms` | 本次收尾实际等待的 tail 墙钟（ms） |
| `tail_early_cuts` | 累计触发自适应 tail 提前收尾的次数 |
| `fed_bytes` | `feed_pcm` 返回 0 承认的字节数 |
| `rejected_bytes` | 被拒（1002/1003/1004）的字节数 |
| `dropped_bytes` | ring 溢出 + end 清空丢掉的字节数 |
| `xruns` | soxr 真失败次数；“本次没吐样本”不计入 |
| `active` | 1/0，等同 `feed_active`，保留兼容 |
| `feed_active` | 1/0，drain 是否在喂 ASR（对应 set_active） |
| `write_active` | 1/0，ring 是否在写入；常开模式下流健康时恒为 1 |
| `stream_state` | `running` / `paused` / `idle` |
| `neg_rate` | 与设备实际协商的采样率（可能是 48000） |
| `neg_channels` | 协商声道数（下混前） |
| `resampler` | 当前实现，5.0 只有 `sw` |
| `task` | begin 传入的任务名，未录时为 `""` |
| `last_error` | 最近一次失败原因，成功路径为空串 |
| `diag` | 诊断子对象，不进契约 |

采集层与 ASR 的 stats **不可混算**：采集层按字节/毫秒，ASR 按帧/毫秒。排障时先看 `dropped_bytes/xruns`，再看 ASR 的 `queue_dropped/lag_ms`。

## 7. 错误与自止损

- 2001：无 PipeWire、无设备、设备消失；UI 提示“未找到麦克风”。
- 2002：权限被拒；UI 提示“请在系统设置允许麦克风”。
- 1014：采集侧故障透传到 ASR 快照；UI 必须提示用户重按，不得静默继续。触发条件包括 `PW_STREAM_STATE_ERROR`、目标节点 registry 消失、已喂过帧后连续 1.2 s 无新帧，以及 `begin` 后 1.2 s 一帧都没喂进去；采集层统一发 `cancel` + `reason:"capture_lost"`。
- `xruns` 或 `dropped_bytes` 非零：先查 RT 线程是否做了分配、加锁或重活。重采样在 RT 线程时尤其要看 p99。

## 8. 已知限制

- 首次使用前没有独立 `arm` 接口：`create` 仍不开麦，所以进程启动到第一次 `begin` 之间没有按键前音频。第一次 `begin` 之后流保持常开，后续按键都能回捞 pre-roll；冷启动 pre-roll 仍可能为 0。
- 锁屏隐私 floor 已提供 `qwen_capture_mark_preroll_floor`，但 UI 尚未接系统锁屏信号；未调用时，锁屏期间的音频仍可能被下一次 pre-roll 回捞。
- tail 窗口内接管会优先保第二段开头；旧句柄的 release→press 尾音可能被截，旧尾字损失需要在产品层明确取舍。
- `resampler:"pw"` 未实现，传 `pw` 直接 1002。
- 物理拔 DM30 无法稳定触发 1014；测试用销毁目标节点方式模拟。本机已验证销毁虚拟 `module-pipe-source` 节点后约 1.2 s 出现 UI 1014，且不提交；但重载该虚拟源后第二次采集仍 1014，虚拟源不能替代物理 DM30 热插拔。
- Wayland 下悬浮窗定位与全局抓键不属于本模块，属于 UI。

## 9. 验收

```bash
cd src/capture
cargo test
```

覆盖：ring 溢出、pre-roll 冷/热/floor、暂停仍写、帧守恒、真实设备探针、PipeWire 垫片。`cargo test` 当前 unit 12 + integration 8；`tests/abi_smoke.c`、`header_smoke.c`、`symbol_probe.c` 是 C 侧探针，需单独编译，不计入这 19 条。

契约级测试必须覆盖：

1. `begin` 早于 `start`：feed 1003，ring 不推进；start 后 pre-roll 能补上。
2. `end` 先于 `stop`：尾音被采到，final 不被 1003 砍掉。
3. `end_async` 后立即 `begin`：同一条流被接管，不重新开麦，pre-roll 仍可用。
4. `end_async` 的 tail 窗口内 `feed_pcm` 返回 1003 时不提前关麦。
5. `set_active(0)` 后恢复：只跳过旧积压，ring 样本仍在，pre-roll 可回捞；floor 之后不可回捞。
6. ASR 先 destroy：采集层下一次 feed 拿到 1001 并关麦。
7. ring 溢出：`dropped_bytes` 增长，不阻塞 RT 线程。
