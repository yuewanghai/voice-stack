---
status: current
version: 5.0.0-alpha.1
verified_commit: v5.0.0-alpha.1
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

头文件：`src/capture/include/qwen_capture.h`。ABI 2，SONAME `libqwen_capture.so.2`。导出 9 个符号：

| 符号 | 作用 |
| --- | --- |
| `qwen_capture_abi_version` | 返回 ABI 主版本 |
| `qwen_capture_create` | 创建采集器，不打开麦克风 |
| `qwen_capture_destroy` | 隐式 end、断流、释放 |
| `qwen_capture_bind` | 绑定 ASR 句柄，只在未录音时允许 |
| `qwen_capture_route` | 录音中原子切换目标 ASR 句柄（双句柄热备） |
| `qwen_capture_begin` | 开麦、回捞 pre-roll、开始喂帧 |
| `qwen_capture_end` | 关麦、停止喂帧、清 ring |
| `qwen_capture_set_active` | 焦点变化：暂停/恢复写入 |
| `qwen_capture_stats` | 读采集统计 JSON |

## 3. 默认配置

| 字段 | 默认 | 约束 |
| --- | --- | --- |
| `ring_ms` | 1024 | 16k 下必须是 2 的幂样本数且 ≥100 ms；1024 合法，640 不合法。5.0 UI 默认显式配 8192，给 Finalizing 重按与旧 final 交付留 8 s 余量；库默认仍是 1024，其他调用方不受影响 |
| `preroll_ms` | 256 | ≤ ring_ms；按 32 ms 网格向下取整；0–640 |
| `tail_ms` | 256 | 0–640；按 32 ms 网格向下取整 |
| `resampler` | `"sw"` | 5.0 只实现 `sw`；传 `pw` 返回 1002，不静默降级 |
| `target_rate` | 16000 | 只接受 16000 |
| `target_channels` | 1 | 只接受 1 |
| `target_format` | `"s16"` | 只接受 s16 |

`preroll_ms` 是 begin 时从 ring 回捞的历史音频长度。冷启动 ring 里不足配置值时，能回捞多少算多少；探针冷启动常为 0。

## 4. 生命周期

```text
create（探测设备，不开麦）
  → bind(asr)
  → begin(task)        开麦、回捞 pre-roll、开始喂
  → set_active(0/1)    焦点暂停/恢复，可多次
  → route(asr2)        录音中切到备用句柄；旧句柄仍可继续收尾
  → end()              关麦、停止喂、清 ring
  → destroy()          隐式 end + 释放
```

### 4.1 `bind`

- 必须在首次 `begin` 前调用，否则 `begin` 返回 1003。
- 可重复 bind 更换 ASR 句柄，但只在未录音时允许；录音中 bind 返回 1003。
- 只保存裸指针，不持有 ASR 所有权。ASR 先 destroy 时，采集层下一次 `feed_pcm` 会拿到 1001 并自我止损（关麦）。

### 4.1.1 `route`

- 与 `bind` 的差别：**允许在 `recording=1` 时调用**，不做 `end → bind → begin`。
- 实现只改 `bound` 原子槽；drain 线程下一帧起读新句柄。切换瞬间旧句柄可能还会收到一帧，调用方必须保证旧句柄在 `end` 之前不被 destroy。
- 新句柄尚未 `start` 时 `feed_pcm` 返回 1003，帧留在 ring 不推进读指针；`dispatch("start")` 成功后自然补喂。这是双句柄热备“第二段开头不丢”的基础。
- 返回：0；1001 cap/asr 为空。没有录音中状态机检查，也不做隐式 end/bind/begin。

### 4.2 `begin`

- 可以早于 `dispatch("start")` 调用。此时 `feed_pcm` 返回 1003，帧被拒且不推进读指针，音频留在 ring 里等任务起来。
- 内部用 `has_fed_successfully` 区分“任务还没起”（继续等）与“任务已结束”（关麦）。
- 返回：0 已开始；1001 cap 为空；1003 已录音或未 bind；2001 设备打开失败；2002 权限被拒。

### 4.3 `end` 与 `stop` 的顺序（硬契约）

**必须先 `end()` 再 `dispatch("stop")`。** 旧文档“任意先后等价”已撤回。

原因：`end` 会先等 `tail_ms`，让 drain 线程把松键后的尾音采进来再停喂；如果先 `stop`，ASR 已进入 `finishing`，后续尾音会被 `1003` 拒绝，最后一句的尾字可能丢失。

推荐顺序：

```text
按键松开
  → capture_end()        先收尾音、关麦
  → dispatch("stop")     再让 ASR flush + finish
  → dispatch("lease")    停止；finishing 期不判租约
```

`end` 幂等：未录音时返回 0。`end` 不替宿主发 stop；stop 是 ASR 侧动作。

### 4.4 `set_active`

- `active=0`：停止向 ring 写入，但不关麦、不停止喂帧；已缓冲部分继续送完。
- `active=1`：**先清空 ring 再恢复写入**。这条顺序在库内部完成，避免暂停期间的陈旧音频混进新句子开头。
- 创建后默认 active=1；重复设置同值返回 0。

## 5. 数据面契约

采集层调用 `qwen_asr_feed_pcm(cap->asr, pcm, bytes)`，并按下表处理返回码：

| 返回 | 采集层动作 |
| --- | --- |
| 0 | 推进 ring 读指针，计入 `fed_bytes` |
| 1002 | 不应发生；计入 `rejected_bytes`，丢该段并告警 |
| 1003 首次喂帧前 | 任务未 start，正常等待，不关麦 |
| 1003 首次成功喂帧后 | 任务已结束（stop/超时/租约/cancel），立即关麦清 ring |
| 1004 | 队列满；退让后重试，不推进读指针 |
| 1001 | ASR 已销毁；立即关麦并上报 1014/2001 类错误 |

**关键**：`feed_pcm` 返回非 0 时库确实没有消费该段数据；采集层不能假设“已经塞进去了”。

## 6. 统计口径

`qwen_capture_stats` 字段：

| 字段 | 含义 |
| --- | --- |
| `ring_fill_ms` | 当前 ring 待发送音频时长（毫秒，不是帧） |
| `preroll_ms` | 本次 begin 实际回捞到的历史音频时长 |
| `fed_bytes` | `feed_pcm` 返回 0 承认的字节数 |
| `rejected_bytes` | 被拒（1002/1003/1004）的字节数 |
| `dropped_bytes` | ring 溢出 + end 清空丢掉的字节数 |
| `xruns` | soxr 真失败次数；“本次没吐样本”不计入 |
| `active` | 1/0，对应 set_active |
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

- 没有 `arm` 接口：无法在按键前常开采集流。当前 pre-roll 依赖 begin 时 ring 里已有的历史，冷启动常为 0。
- `resampler:"pw"` 未实现，传 `pw` 直接 1002。
- 物理拔 DM30 无法稳定触发 1014；测试用销毁目标节点方式模拟。本机已验证销毁虚拟 `module-pipe-source` 节点后约 1.2 s 出现 UI 1014，且不提交；但重载该虚拟源后第二次采集仍 1014，虚拟源不能替代物理 DM30 热插拔。
- Wayland 下悬浮窗定位与全局抓键不属于本模块，属于 UI。

## 9. 验收

```bash
cd src/capture
cargo test
```

覆盖：ring 溢出、pre-roll 冷/热、帧守恒、真实设备探针、PipeWire 垫片。`cargo test` 当前 7 条 Rust 用例；`tests/abi_smoke.c`、`header_smoke.c`、`symbol_probe.c` 是 C 侧探针，需单独编译，不计入 7 条。

契约级测试必须覆盖：

1. `begin` 早于 `start`：feed 1003，ring 不推进；start 后 pre-roll 能补上。
2. `end` 先于 `stop`：尾音被采到，final 不被 1003 砍掉。
3. `set_active(0)` 后恢复：ring 被清空，旧音频不混入新句。
4. ASR 先 destroy：采集层下一次 feed 拿到 1001 并关麦。
5. ring 溢出：`dropped_bytes` 增长，不阻塞 RT 线程。
