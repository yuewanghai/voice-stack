# voice-stack 3.0 设计规范（单库形态）

文档版本 v3.0-draft-3　｜　基线 `voice-stack 2.0.4`　｜　状态：待评审（M2 已动手）

修订记录：draft-2 把重采样从自研 32 taps 换成 soxr，并补入本机实测的延迟、阻带与 CPU 数据（§4.3）；draft-3 修正保活 Ping 计时器（相对 `sleep` 被流量重置 → 绝对时刻，§11.2 IN-14），并拆出独立测试文档 `voice-stack-3.0-测试方案.md`。

本文件取代 `audio-preprocessor-design.md` 的输入层部分与 `qwen-asr-core-README.md` 的库形态部分。2.0.4 的云端实测基线、协议字段、背压与重连策略原样继承，不重写。

---

## 1. 变更摘要

一句话：**删掉本地 VAD 判决层，把剩下的音频规范化并入 ASR 核心库，两个 `.so` 合成一个。**

| 处置 | 内容 |
| --- | --- |
| 删除 | `src/vad/`（Silero / WebRTC / Energy 判决器，706 行）、`models/silero_vad.onnx`（2.2 MB）、`segment.rs`（208 行）、`SPEECH_START` / `SPEECH_END` 事件、`pre_roll` 历史环、三档 `frame_ms` tiling 与切档机制、`infer_budget_ms`、`FRAME_TIER_CHANGED`、`recompute_capacities()` |
| 保留 | 下混 `(L+R)/2`、RMS 事件（3.0.3）、按样本计数的块聚合、残帧 flush、stats / build_info / effective |
| 取消 | 库内门控 `set_emit_gate`（3s 环 + `GATE_OVERFLOW` + ≤2× 补发）——3.0.2 决定交还宿主（§4.6） |
| 替换 | 自研 32-tap 重采样 → soxr 0.1.3（vendored 静态链入），理由与实测见 §4.3 |
| 新增 | `feed_pcm_ex(rate, channels)`、`flush_and_finish()` 原子化、`INPUT_FORMAT_CHANGED` 事件、`queue_ms` / `gate_ms` / `emit_audio_blocks` 配置项、`multi_threshold_mode_enabled` |
| 调整 | 默认 `max_sentence_silence` 由 800 改 400；`queue_capacity`（帧数）被 `queue_ms`（毫秒）取代 |

删除的理由不是“VAD 不好”，而是**断句权已经不在本地**。本库实际调用的模型是 `qwen-audio-3.1-asr-flash-message` / `run-task` 协议，服务端断句由 `max_sentence_silence` 控制（默认 800 ms，范围 200–6000，见 `protocol.rs` 中该字段已直接透传）。本地 VAD 与它不是分工，是竞争：两个控制器同时决定句边界，结果就是重复 final、丢句、上下文断裂。

---

## 2. 职责边界与库形态

3.0 只发布一个动态库：

```
libqwen_asr.so.3        （实体） + libqwen_asr.so（链接期软链）
SONAME = libqwen_asr.so.3
ABI_VERSION = 3
```

职责从“两个库各管一段”改为“一个库管整条从麦克风到云端”：

| 层 | 归属 | 说明 |
| --- | --- | --- |
| 采集回调 | 宿主 | 只做 memcpy 进环形缓冲，不调库 |
| 输入规范化 | 库 | 下混、重采样、分帧、RMS、残帧 |
| 会话与协议 | 库 | 原 core 全部能力，不变 |
| UI / 按键 / preedit | 宿主 | 不变 |

`audio-preprocessor` 不再作为组件发布；其代码迁入 `qwen-asr-core/src/input/`。

---

## 3. 总体数据流

```mermaid
flowchart LR
  A["麦克风采集<br/>48k/44.1k/16k · 1/2ch · i16"] --> B["宿主环形缓冲<br/>只 memcpy"]
  B --> C["feed_pcm_ex(data, len, rate, ch)"]
  subgraph LIB["libqwen_asr.so.3（单库）"]
    direction TB
    C --> D["下混 → 单声道 f32"]
    D --> E["重采样 → 16k"]
    E --> F["RMS 统计<br/>每 32ms 一条事件"]
    E --> G["块聚合<br/>按输出样本计数凑满 1600/2048"]
    G --> H["输出门控<br/>宿主 pre-roll ring · 按下补发"]
    H --> I["上行队列<br/>queue_ms 背压"]
    I --> J["WSS 会话状态机"]
  end
  J --> K["服务端<br/>max_sentence_silence 断句"]
  K --> L["事件回调<br/>中间结果 / 句终 / 任务态"]
  F --> L
  H --> L
```

线程边界不变：库内不建音频线程，`feed_pcm_ex` 在宿主音频线程上同步执行，只做 DSP + 非阻塞入队；网络在 tokio 运行时内。

---

## 4. 输入层设计

### 4.1 输入契约

| 项 | 规定 |
| --- | --- |
| 格式 | 裸 PCM，小端，s16，交织 |
| 采样率 | 8000–48000 Hz，逐次调用传入；实测覆盖 16000 / 44100 / 48000 |
| 声道 | 1 或 2；其他值返回 `1012` |
| 长度 | `len > 0` 且 `len % (2 * channels) == 0` |
| 格式归属 | **逐调用传入，不进配置**。首次调用确立基准；后续不一致按 §4.8 处理 |

把格式放到每次调用，而不是放进 `configure`，是为了消灭 2.0.4 那个“冷配置只给部分字段就回落 48000/2 声道”的坑（`apx_configure` 语义）。设备热插拔换采样率时，宿主不需要重建句柄。

### 4.2 下混

```c
mono = clamp((L + R) / 2, -32768, 32767)
```

单声道直通；其余声道数拒绝（不做 5.1 下混，避免无依据的权重）。

### 4.3 重采样（soxr）

3.0 不再自研滤波器，改用 **soxr**（上游 `chirlu/soxr` 提交 `945b592b`，声明版本 0.1.3），随仓 vendored、静态链入，不链系统 `libsoxr`。原因是自研 32 taps 在 48k 下的过渡带过宽，阻带抑制不足，这一点此前只是估算，本轮已实测确认。

#### 4.3.1 实测对照（48k → 16k，f32，单声道，扫频 3 s）

| 频率 | 2.0.4 自研 32 taps | soxr HQ |
| --- | --- | --- |
| 4.0 kHz | 0.0 dB | 0.0 dB |
| 6.0 kHz | −0.8 dB | 0.0 dB |
| 7.0 kHz | −3.3 dB | 0.0 dB |
| 7.5 kHz | −5.5 dB | −0.4 dB |
| 8.0 kHz | **−28.0 dB** | **−50.9 dB** |
| 9.0 kHz | **−18.6 dB** | **−56.6 dB** |
| 10.0 kHz | −42.3 dB | −54.6 dB |
| 12.0 kHz | −53.1 dB | −58.5 dB |

两点必须说清：

1. 自研那几行在 8–10 kHz 是非单调的（8.5k 只有 −12.8 dB），因为测到的已经是“折回分量 + 残余通带”的叠加，不是纯阻带响应。真实的最差抑制在 8.5 kHz 附近约 **−13 dB**。
2. 语音主能量在 4 kHz 以下，所以这不是“听不清”的问题；受影响的是风声、齿音、桌面敲击、键盘声这类高频能量折进 0–4 kHz。换库把这一段从 −13 ~ −19 dB 提到 −51 ~ −58 dB，等于彻底消除这条劣化路径。

#### 4.3.2 延迟与吞吐

| 项 | 自研 32 taps | soxr HQ |
| --- | --- | --- |
| `soxr_delay()` 上报 | — | 0 |
| 离线脉冲峰值位置 | 延迟 5–6 样本（0.31–0.36 ms） | 与理论位置重合（0） |
| **流式稳态滞后**（10 ms 回调喂入） | ≈ 0 | 48k: **345–602 样本（11–37 ms）**；44.1k: **124–602 样本（8–37 ms）**（输出余量 1024 时） |
| flush 排空量 | 固定补 64 零样本 | 等于当时的稳态滞后（取实测值，不取固定数） |
| 输出缓冲余量的影响 | 无 | 余量 +16 → 滞后 506；+64 → 458；+1024 → 193（单点）。**余量必须给足，否则滞后翻倍** |
| 48k、10 s 素材单核 CPU | 可忽略 | 0.9 ms（约 11000× 实时） |
| 2 s 素材输出样本数 | 与理论差 ≤400 | **严格等于 32000**（48k / 44.1k 均是） |

`soxr_delay()` 报 0 只说明“抽头加权中心对齐”，不代表流式零滞后：soxr 必须攒够未来样本才能输出。

**口径更正（2026-12-05 实测）**：`latency_samples()` 不是常数，而是随时间相位的有界振荡——48k 在 0.5/2/10/30/60/120 s 分别测到 170/193/477/453/417/345，44.1k 测到 202/602/124/245。它与回调粒度无关（10/20/100 ms 回调给同一数值）。因此：

- 文档此前写的「193 样本 ≈ 12 ms」是**单点快照**，不是上界；
- 验收基线应取 **600 样本 ≈ 37 ms 上界**，测试断言 48k ≤ 40 ms、44.1k ≤ 40 ms；
- `get_input_info.resample_latency_samples` 上报的是**当前时刻的实测值**，宿主不得把它当常量缓存。

上表的滞后是按「每次 push 给 soxr 留 1024 个输出样本余量」测的（实现里 `OUTPUT_HEADROOM = 1024`）。soxr 只在输出缓冲还有空位时继续往外吐样本，余量收紧到 +16 时同样条件下的滞后是 506 样本（32 ms）——这不是库的特性差异，是调用方喂法决定的，因此这条必须写进实现约束而不是留给后来人重新发现。8k 升采样路径本轮未测，按同一路径处理，留给 M5 补测。

15–40 ms 的额外滞后相对“按键到首字 258–287 ms”是 5–15%，可以接受但不该更大；这也是最终没有选 libsamplerate Best 档的原因（它的延迟在数十毫秒量级且不可下调）。

#### 4.3.3 档位

固定 **`SOXR_HQ`**（precision 20 bit）。实测 MQ 与 HQ 在本场景抑制深度几乎相同（8 kHz 均 −51 dB），HQ 的额外开销在 1 ms/10 s 量级，没有理由降档。VHQ 只改善相位与通带纹波，对转写无收益，不用。

#### 4.3.4 接口形状

```c
soxr_create(in_rate, 16000, 1, &err, io_f32_f32, quality_HQ, NULL);
soxr_process(h, in, ilen, &idone, out, olen, &odone);   /* ilen 每次可变 */
soxr_process(h, NULL, 0, NULL, out, olen, &odone);      /* 排空 */
soxr_delay(h);
```

`ilen` 可变是选它的首要原因：44.1k 的 441 样本回调、PipeWire 的 1024 帧都能直接喂，库内不需要再攒固定块。这对 §4.4 的输出域计数是必要条件——如果重采样器要求固定块长，44.1k 的分数块问题会以另一种形式回来。

被否掉的候选：

| 库 | 否决理由 |
| --- | --- |
| rubato | `SincFixedIn` / `FftFixedInOut` 要求固定输入块长，为适配它得在库内再加一层凑整缓冲，正好违背上一条 |
| libsamplerate | 变长可用，但 Best 档延迟数十毫秒、Medium 档抑制不如 soxr；列为备选，仅在 soxr 构建受阻时启用 |
| speexdsp | 为电话带宽调优，48k 抗混叠上限低 |

#### 4.3.5 构建与依赖

- 源码 vendored 到 `src/qwen-asr-core/third_party/soxr/`，固定提交，随包分发源码而非 `.a`；
- 由 `build.rs` 用 `cc` 编译 16 个 `.c`（`soxr / data-io / filter / dbesi0 / fft4g64 / cr / cr32 / fft4g32 / cr64 / vr32 / cr32s / pffft32s / util32s / cr64s / pffft64s / util64s`），并加 `-DSOXR_LIB`与预生成的 `soxr-config.h`（`WITH_CR32` / `WITH_CR32S` / `WITH_CR64` / `WITH_CR64S` / `WITH_VR32` / `WITH_PFFFT=1`）；
- **不引入 cmake，也不依赖系统 `libsoxr`**，`cargo build` 仍是单命令；
- 许可：个人使用不涉分发义务，但保留 `licenses/soxr-LGPL-2.1.txt` 与来源、提交号说明，避免以后再说。

#### 4.3.6 残留风险

| 风险 | 处置 |
| --- | --- |
| soxr 内部滞后随采样率变化（15 / 40 / 84 ms） | 实测值写入 `resample_latency_samples`，时间轴口径不变；§11.3 加断言 |
| `soxr_delay()` 报 0 与实际滞后不一致 | 只用它做交叉校验，权威值取“已喂样本 − 已产出样本” |
| 格式热切换时重建 soxr 会丢内部缓冲 | 重建前先 drain 一次，把尾部交付出去，再换句柄（§4.8） |
| vendored 源码与上游漂移 | 记录提交号，源码放 `third_party/`，不手工改 |

### 4.4 分帧聚合

这是 3.0 最容易出错的一处，必须先定死。

**规则：在 16k 输出域按样本计数切块，与输入回调边界完全解耦。**

| `audio_frame_ms` | 块样本数 | 块字节 |
| --- | --- | --- |
| 100 | 1600 | 3200 |
| 128（默认） | 2048 | 4096 |

为什么不能按“每次回调一块”切：

- 48k / 10 ms 回调 = 480 输入样本，128 ms 需要 6144，能整除，看似可行；
- 44.1k / 10 ms 回调 = 441 输入样本，128 ms 需要 **5644.8** 输出样本 —— 非整数。

按输出域计数后，输出恒定 2048 样本/块；输入侧 441、480 多少都无所谓。实现上维护一个 `block_acc: Vec<i16>`，每次 `push` 后 `while len >= block_samples { drain(..block_samples) }`，块时间戳 `begin` 由累计输出样本数推出，不依赖回调时间。

<img src="diagrams/stack30-blocks.svg" alt="输入层块聚合与 44.1k 分数块">

时长对账判据：`abs(总输出样本 - 总输入样本 * 16000 / rate) <= 2`，即 10 秒素材误差不超过 2 个样本（0.125 ms）。

### 4.5 RMS（3.0.3 已实现）

- 周期 `rms_emit_ms`，默认 32 ms，取值 0–1000，0 表示关闭。
- 计算域：16k 输出域，按窗口累积平方和，`level_permille = round(sqrt(mean(x²)) / 32768 * 1000)`，取值 0–1000。
- 事件 `RMS`(9)：`level_permille` 给电平，`sample_begin/end` 给 16k 样本序号（半开区间）；窗口按喂入量切分，不按墙钟，喂得快就发得快。
- 窗口不足时留到下一次喂入继续累积，不补零、不丢尾；任务收尾时剩余不足一窗的样本仍交付一条尾窗 RMS，区间按实际长度给出。

RMS 是删掉 VAD 后唯一即时的“有没有声音”信号，但它只表示能量，不做判决。UI 若要“正在说话”，用 `RMS > 阈值` 点亮电平，以服务端 `SENTENCE_BEGIN` 作权威确认（见 §5）。库不因低电平丢音频。

### 4.6 输出门控（3.0.2 决定：删除库内实现，交还宿主）

原设计把门控放进库：`set_emit_gate` + 3 s 环形缓冲 + `GATE_OVERFLOW` + ≤2× 补发，用来替代被删的 pre-roll。3.0.2 复核后否掉，理由是——

1. **职责错位**：门控的触发权在宿主（按下/松开按键），缓冲区该由知道按键时序的一方持有。库内做，等于把一个按键时序问题变成一个跨线程缓冲问题。
2. **契约自相矛盾**：本节原写"门控是宿主的阀门"，接口却设计成 `qwen_asr_session_set_emit_gate`（库的符号）。名字和归属不一致，说明它从没被想清楚。
3. **收益可由宿主零成本获得**：宿主本来就要采集，按键前把最后 200–300 ms 留在自己的 ring 里，按下时连同新采集一起喂 `feed_pcm_ex` 即可。库不需要知道"门"的存在。
4. **省一个符号、一个状态、一个事件**：ABI 目标从 22 降到 21，状态机少 `Gated` 维，事件少 `GATE_OVERFLOW`。

对宿主的替代做法（写进 README）：采集线程常开，ring 保留最近 `pre_roll_ms`（建议 200–300 ms，上限 1–2 s）；按下时先补 ring 再续实时；库内启动缓冲负责 `run-task` 未就绪那段。**库不再提供门控接口，任何"库内 3 s 环"的说法作废。**

### 4.6.1 AUDIO_BLOCK（3.0.3 已实现）

- 配置 `emit_audio_blocks`，默认 `false`。
- 每交付一个块（含 `flush_and_finish` 的残块）发一次事件 `AUDIO_BLOCK`(8)，字段 `samples`（样本数）、`sample_begin/end`（16k 样本序号，半开区间）。
- 默认关：合并后宿主不再把块喂给第二个库，逐块回调 + 拷贝纯属浪费；只在调试、落盘、回放时打开。

### 4.7 残帧与 `flush_and_finish`

```c
int qwen_asr_session_flush_and_finish(QwenAsrSession* s);
```

语义固定为五步，且**幂等**（第二次调用直接返回 0，不重发 `finish-task`）：

1. drain 重采样器尾部（补 64 个零样本走完最后一段滤波）；
2. 把 `block_acc` 里的残块作为**短块**交付一次（不足 2048 样本不补零）；
3. 发 `finish-task`，等 `TaskFinished`。

不设 `FLUSH_COMPLETED` 事件：宿主本就以 `TaskFinished` 为收尾锚点，再加一个"已排干"事件是重复语义；迟到 `SENTENCE_FINAL` 的窗口由宿主按 1.5 s 处理（§4.10）。

<img src="diagrams/stack30-flush.svg" alt="flush_and_finish 时序">

对比 2.0.4：现在宿主必须自己按顺序调 `apx_flush_tail()` 再 `finish_task()`，顺序错或漏调就丢最后约 1 ms 音频，而且这件事在契约里是“要求”而非“保证”。合并后它是库内一条路径，外部只剩一个调用。

### 4.8 格式热切换（状态：规划，3.0.6 仍未实现）

> 当前实现：`feed_pcm_ex` 每次带 `rate/channels`，与基准不一致直接返回 `1002`；宿主需 `reset` 后重建会话。下列热切换行为尚未实现，本节保留为规划。

`feed_pcm_ex` 每次带 `rate/channels`。与当前基准不一致时：

- `allow_format_change = true`（默认）：**先 drain 旧重采样器并用旧参数交付尾部**，再重建句柄，**保留** `block_acc`、上行队列；发 `INPUT_FORMAT_CHANGED`；累计 `input_format_changes`。soxr 内部缓存的样本必须走这一步，否则切换点会丢 15–40 ms 音频。
- `false`：返回 `1012`，不改变任何状态。

保留队列是关键：2.0.3 修过的 P1 就是“重建静默清零”。这里必须复用同一条原则——**重建不等于 reset**，`qwen_asr_session_reset()` 仍是唯一清零途径。

### 4.9 时间轴

统一到 **16k 输出样本域**，从宿主首次喂入计 0：

- `AUDIO_BLOCK` / `RMS` 的 `begin/end` 均为 16k 样本序号；
- 服务端 `SentenceFinal.begin_ms/end_ms` 是服务端自己的毫秒轴，**不可与本地样本轴混用**；
- `get_input_info()` 暴露 `resample_latency_samples`，该值是**有界振荡的实测快照**（48k 345–602、44.1k 124–602 个 16k 样本），不是固定常量；宿主若要严格对齐需按当次读数减掉，不能写死。

### 4.10 收尾与缓冲契约（2026-12-05 增补）

这一节把“宿主被迫替库做的事”全部收回库内，是 3.0 与 2.0.4 的分界线。

**（1）启动缓冲覆盖握手期。** `start_task` 一旦返回，任务态即为 `Starting`——**包括链路尚未建立、正在 TCP/WS 握手的阶段**。此时 `feed_pcm_ex` 必须接收音频并放入库内启动环缓冲，不得返回 `1003`。容量按帧数计（`queue_capacity`），溢出策略为“保头部、拒新帧”，累加 `queue_rejected`；`TaskStarted` 到达后按 `flush_batch_frames`（默认 16）单批立即排空，仅在积压超过 `flush_backlog_frames` 时按 `flush_catchup_x` 倍实时节流（见 §21.8）。宿主不得自行 sleep 等待握手，也不得丢弃按下瞬间的音频。

实测依据：2.0.4 形态下握手期喂帧返回 `1003`，2× 压频丢 4 帧（0.5 s）、3× 丢 6 帧（0.77 s），表现为开头少“今天”甚至“今天下午”。

**（2）收尾窗口 ≥1.5 s。** `finish-task` 之后，服务端的 final 仍可能迟到。实测：立刻收尾时尾句常丢；等待 0.6 s 不稳定；1.5 s 稳定齐；喂完先静置 1.0 s 再 finish 亦稳定。因此：

- `TaskFinished` 不是“可以立刻 `free`”的信号；
- 库必须在 `TaskFinished` 之后继续派发迟到事件，直到收尾窗口结束（宿主按 1.5 s 处理）；
- 宿主若在 `TaskFinished` 立即释放会话，丢掉的是最后一整句，且不报错。

**（3）残帧由库负责。** `feed_pcm_ex` 内部按 `audio_frame_ms` 聚合，不足一帧的尾部由 `flush_and_finish` 作为短块交付一次，不补零。宿主不再需要自己切帧、自己补尾。

**（4）幂等。** `flush_and_finish` 重复调用直接返回 0，不重发 `finish-task`。

**（5）责任边界。** 契约成立后，宿主的义务只剩四件：采集（含 pre-roll ring，约 240–300 ms）、按键触发补发并把 ring 内历史先喂进 `feed_pcm_ex`、按 16 kHz 整帧喂入、收到文本后渲染。预录只在宿主侧存在，内核不提供该能力（§21.3）。任何“必须由宿主缓冲/切帧/等待”的表述，都视为契约缺陷，需回到本节修订。

---

## 5. 服务端断句

删掉本地 VAD 后，句边界只由服务端决定，参数必须重新调。

| 参数 | 官方默认 | 3.0 默认 | 说明 |
| --- | --- | --- | --- |
| `max_sentence_silence` | 800 ms | **400 ms** | 句末静音判定阈值，范围 200–6000 |
| `multi_threshold_mode_enabled` | false | **true** | 多阈值模式，防断句切得过长；本端点是否接受该参数**待联调确认** |

风险要说清：2.0.4 本地 `speech_pad_ms=96`，句末判定最快 96 ms；换到服务端 800 ms 就是 **+700 ms 的体感退化**。所以 3.0 必须把默认降到 400，并在真实设备上 A/B 400 与 300。这不是可选项，不做就等于重构后“变慢了”。

`vad_model`（`near_meeting_16k` / `far_field_meeting_16k`）是**服务端的 VAD 模型选择**，与本地被删的 Silero 无关，必须保留，不要一起删掉。

UI 的“正在说话”指示改为两级：`RMS` 给即时电平，`SENTENCE_BEGIN` 给权威确认。`SENTENCE_BEGIN` 由服务端 VAD 触发，通常比句终早得多，用来点亮状态是够的。

---

## 6. 状态机

连接态与任务态沿用 2.0.4 双维度矩阵（`state.rs`），**不新增输入层状态**（3.0.2 删除门控后，输入层没有独立状态可表达）。

要点：任务未就绪（`Connecting` / 未 `start_task`）时，`feed_pcm_ex` 仍接受音频，块进启动缓冲或上行队列（受 `queue_ms` 背压）。这一点与 2.0.4 的“握手期拒收 1003、冷启动缓冲归宿主”不同——合并后库有能力自己缓冲，宿主不必再维护一份环形缓冲。**这是宿主可以简化的一处，但也可以保留宿主缓冲做双保险，二者不冲突。**

---

## 7. C ABI v3

### 7.1 符号表（21 个）

| 类别 | 符号 |
| --- | --- |
| 版本 | `qwen_asr_version` / `qwen_asr_abi_version` |
| 生命周期 | `qwen_asr_session_new` / `free` |
| 配置 | `qwen_asr_session_configure` / `update_config` / `update_context` |
| 回调 | `qwen_asr_session_set_callback` / `set_log_callback` |
| 任务 | `start_task` / `finish_task` / `cancel` / `reset` |
| 音频（新） | **`feed_pcm_ex(session, data, len, rate, ch)`** |
| 音频（旧，deprecated） | `feed_pcm_frame(session, data, len)` —— **不等价于 `feed_pcm_ex`**：无启动缓冲、不分块、残帧由宿主负责；握手期仍返 1003。3.2 移除 |
| 尾部（新） | **`flush_and_finish(session)`** |
| 查询（3.0.3） | **`get_input_info(session, out)`**（已实现，第 21 个符号） |
| 查询 | `get_states` / `get_state_text` / `last_error` / `get_stats` |

### 7.2 事件枚举

沿用 0–7（`TASK_STARTED / TASK_FINISHED / TASK_FAILED / CONN_LOST / RECONNECTED / SENTENCE_BEGIN / INTERMEDIATE / SENTENCE_FINAL`），**追加**不重排：

| 值 | 事件 | 默认 |
| --- | --- | --- |
| 8 | `AUDIO_BLOCK` | **关闭**（`emit_audio_blocks=true` 才发）；3.0.3 已实现 |
| 9 | `RMS` | 开（`rms_emit_ms>0`，默认 32 ms）；3.0.3 已实现 |
| 10 | `INPUT_FORMAT_CHANGED` | 规划（随 §4.8 一起） |

3.0.2 取消 `GATE_OVERFLOW`(原 10) 与 `FLUSH_COMPLETED`(原 11)：前者随库内门控删除，后者与 `TaskFinished` 语义重复。枚举值 10 留给已规划的 `INPUT_FORMAT_CHANGED`，不保留空洞。

`QwenAsrEvent` 尾部追加三个字段（3.0.3，仅加法，旧宿主按旧布局读取仍安全）：

```c
uint64_t sample_begin;    /* RMS / AUDIO_BLOCK：16k 样本序号，半开区间 */
uint64_t sample_end;
uint32_t level_permille;  /* 仅 RMS：0–1000 */
uint32_t reserved1;
```

`AUDIO_BLOCK` 默认关是 3.0 的一个实质优化：合并后宿主不再需要拿回块去喂另一个库，每块回调 + 拷贝纯属浪费。只在调试、本地落盘、回放时打开。

### 7.3 结构体

`QwenAsrStats` 保留前 88 字节布局不变，尾部追加：

```c
uint64_t input_samples_native;   /* 原生域累计样本 */
uint64_t output_samples_16k;     /* 16k 域累计样本 */
uint64_t blocks_emitted;         /* 交付块数 */
uint64_t frames_aggregated;      /* 实际聚合块数（含残块）；与 frames_submitted 对账，防"一帧被切成多帧"复发 */
uint64_t resample_us_total;      /* 重采样累计耗时（微秒） */
uint64_t resample_us_max;        /* 单次重采样峰值耗时（微秒） */
uint64_t input_format_changes;   /* 格式变更次数（随 §4.8 规划） */
uint64_t reserved[2];
```

尺寸 88 → 144（追加 6 个 u64，并把原保留区变为独立保留位）。按既有 `struct_size` in/out 契约，旧调用方传 88 仍安全，只是看不到新字段。

`QwenAsrInputInfo`（32 B）：

```c
uint32_t struct_size;        /* in/out */
uint32_t input_rate;
uint32_t input_channels;
uint32_t out_rate;           /* 恒 16000 */
uint32_t frame_ms;
uint32_t block_samples;
uint32_t resample_latency_samples;
uint32_t reserved0;
```

---

## 8. 配置项

| 键 | 默认 | 变化 |
| --- | --- | --- |
| `api_key` / `endpoint` | — | 不变 |
| `audio_frame_ms` | 128 | 白名单 100 / 128 / 160 / 192，默认 128；192 于 3.0.6 进白名单并经真云 A-14 验证（10 s / 17.9 s 正常收尾） |
| `rms_emit_ms` | 32 | 0–1000，0 关闭；3.0.3 |
| `emit_audio_blocks` | false | 打开才发 `AUDIO_BLOCK`；3.0.3 |
| `send_timeout_ms` | 3000 | 本地写阻塞上界，500–60000；3.0.3 |
| `idle_timeout_ms` | 3000 | 服务端静默上界，500–8000，实际判定按 2× 生效；3.0.3 |
| `queue_ms` | 20000 | **新增**，替代 `queue_capacity` |
| `gate_ms` | 3000 | **新增**（原为硬编码 3 s） |
| `rms_emit_ms` | 32 | **新增**，0 关闭 |
| `emit_audio_blocks` | false | **新增** |
| `allow_format_change` | true | **新增（3.0.6 未实现，预留）**；当前切档一律 `1002` |
| `max_sentence_silence` | 400 | **改默认**（原 800） |
| `multi_threshold_mode_enabled` | true | **新增** |
| `intermediate_result_enabled` / `disfluency_removal_enabled` / `keep_dialect` / `vad_model` / `vocabulary` / `vocabulary_id` / `language_hints` / `speech_noise_threshold` / `heartbeat` / `backpressure` / `ping_interval_ms` / `auto_reconnect` / `reconnect_max_attempts` / `connect_timeout_ms` / `task_started_timeout_ms` | 同 2.0.4 | 不变 |
| `pong_timeout_ms` | 15000 | **3.0.5 新增**，Pong 等待窗口，与 `ping_interval_ms` 解耦；3000–30000 且不得大于 `ping_interval_ms` |

删除并返回 `1002`（错误信息点名替代项）：`queue_capacity`（→`queue_ms`）、`frame_ms` 的 160 档、`pre_roll_ms`、`min_speech_ms`、`speech_pad_ms`、`vad_gate_audio`（门控已取消，改用宿主 pre-roll ring）、`vad_backend`、`vad_tier`、`infer_budget_ms`、`silero_model_path`、`ort_*`。

队列容量折算：`capacity = ceil(queue_ms / audio_frame_ms)`，128 ms 档为 157 块（20.1 s），100 ms 档为 200 块（20.0 s）。

---

## 9. 错误码

| 码 | 含义 | 变化 |
| --- | --- | --- |
| 0 | 成功 | — |
| 1001–1011 | 同 2.0.4 | 不变 |
| **1012** | 输入格式不支持（采样率越界 / 声道非 1,2 / 长度非法 / 格式变更被禁） | 新增（吸收原 2004、2006） |
| **1013** | 输入层队列不接受（背压 Reject） | 新增（吸收原 2003、2007） |

原 `2001–2011` 全部作废，不保留映射表——3.0 是新 SONAME，宿主必须重新编译。

---

## 10. 与 2.0.4 的差异与迁移

### 10.1 宿主侧改动清单

| 项 | 2.0.4 | 3.0 |
| --- | --- | --- |
| 加载 | `dlopen` 两个 `.so.1` | `dlopen` 一个 `.so.3` |
| 喂入 | `apx_feed_pcm` → `qwen_asr_session_feed_pcm_frame`（两跳） | `feed_pcm_ex`（一跳，带 rate/ch） |
| 结束 | `apx_flush_tail()` + `finish_task()` | `flush_and_finish()` |
| 预卷 | `pre_roll_ms` + `SPEECH_START` 回补 | 宿主 pre-roll ring，按下时先补 ring 再 feed |
| 说话指示 | `SPEECH_START` / `SPEECH_END` | `RMS` 电平 + `SENTENCE_BEGIN` |
| 门控 | `apx_set_emit_gate` | **取消**：交还宿主 pre-roll ring（§4.6） |
| 版本协商 | `apx_build_info` × `qwen_asr_*` 交叉比对 | 单库 `get_*` + `abi_version`，交叉比对取消 |
| 冷启动缓冲 | 宿主维护 1–2 s 环形 | 可交给库（`queue_ms`），宿主缓冲可保留 |

### 10.2 兼容策略

- `feed_pcm_frame` 保留到 3.2，方便宿主分两批迁移；它内部等价 `feed_pcm_ex(...,16000,1)`，不改变任何统计口径。
- SONAME 从 `.so.1` 直接到 `.so.3`，旧宿主加载会硬失败（133/127），这是有意为之：静默降级比加载失败更难排查。
- 2.0.3 / 2.0.4 的两个 P1 修复在 3.0 自然作废（无切档、无重建路径），但**其修复原则要写进新契约**：“重建 ≠ reset”。

---

## 11. 测试方案变更

### 11.1 作废

原 preprocessor 单测 31 条中约 13 条随 VAD / 段机 / 切档删除（segment 5 + vad 6 + pipeline 切档与轻路径 2），重采样 4 条随迁；集成 25 条中 10 条重写或删除（`default_handle_uses_energy_without_ort`、`webrtc_route_b_produces_100ms_blocks`、`auto_degrades_instead_of_failing_when_adapter_missing`、`route_b_rejects_backend_tier_mismatch`、`build_info_capabilities_are_consistent_with_dependencies`、`light_config_fields_do_not_force_vad_rebuild`、`silence_hold_...`、`flush_clears_pre_roll_and_returns_to_idle`、`gated_pre_roll_respects_gate`、`check_event_counter_smoke`）。

### 11.2 新增（输入层）

| 编号 | 用例 | 判据 |
| --- | --- | --- |
| IN-01 | 下混 `(L+R)/2` 与削波 | 边界值 `[100,300,MAX,MAX]` → `[200,32767]` |
| IN-02 | 16k 直通 | 输出样本数 == 输入，且零延迟 |
| IN-03 | 48k→16k 长度比 | 2 s 输入输出 32000 ± 400 样本 |
| IN-04 | **44.1k 分数块** | 441 样本/次 × 200 次 → 块长恒 2048；总样本误差 ≤2 |
| IN-05 | 100 / 128 双档 | 块数分别 == `ceil(样本/1600)`、`ceil(样本/2048)` |
| IN-06 | 格式热切换 | 切换后队列深度不变、`block_acc` 不清零、发 `INPUT_FORMAT_CHANGED` |
| IN-07 | 格式变更被禁 | 返回 `1012`，状态与统计均不变 |
| IN-08 | `flush_and_finish` 幂等 | 两次调用只发一次 `finish-task` |
| IN-09 | 残块交付 | 尾部 700 样本原样交付，补零数为 0 |
| IN-10 | 宿主 pre-roll 责任边界 | 库不提供门控；宿主 ring 溢出策略自定（建议 DropOldest），库侧不承诺 |
| IN-11 | RMS 时间轴 | 跨格式切换后 `rms_begin` 与块 `begin` 同域单调 |
| IN-12 | `emit_audio_blocks=false` | 全程 0 条 `AUDIO_BLOCK` |
| IN-13 | 非法输入 | 声道 3 / 奇数长度 / 采样率 96000 → `1012` |
| IN-14 | 保活 Ping 与流量 | 连续 8 ms 一帧的输入下，Ping 仍按 `ping_interval_ms` 发出并收到 Pong；`ping_interval_ms=0` 时 0 次且不误判失步 |

### 11.3 验收判据

1. 三种采样率同一素材，`output_samples_16k` 与理论值误差 ≤ 2 样本；
2. 100 / 128 两档块数精确，无 5644/5645 抖动；
3. `flush_and_finish` 后无残块丢失，`finish-task` 恰一次；
4. 真实设备句末延迟 **≤ 550 ms**（服务端 400 + 链路 ~100）；
5. 旧 18 符号行为回归通过：`feed_pcm_frame` 的**时长、块数与事件序列**与 2.0.4 一致；波形不再要求逐样本相同（重采样引擎已换，逐样本一致这条判据作废）。
6. 阻带：8–12 kHz 扫频折回 0–4 kHz 的抑制 **≥ 45 dB**（soxr HQ 实测 51–58 dB，留 6 dB 余量）。

---

## 12. 风险与待实测

| 级别 | 风险 | 处置 |
| --- | --- | --- |
| **P0** | `max_sentence_silence=800` 不调，句末延迟从 96 ms 变 800 ms | 3.0 默认 400，启用多阈值；真实设备 A/B 400 vs 300 |
| **P0** | 44.1k 按回调边界切块 → 块长抖动、时长漂移 | 强制输出域计数（IN-04），代码评审重点 |
| **P0** | `feed_pcm_ex` 内做重活或等待 → 卡音频线程 | 契约写死“DSP + 非阻塞入队，绝不 await”；实测每 128 ms 块耗时应 < 0.2 ms（**待实测**） |
| **P1** | 保活 Ping 计时器被流量重置：`select!` 每轮重建 `sleep(interval)`，活跃说话期间 Ping 永不发出，失步判定退化为等 `send` 报错 | 已改为绝对时刻 `next_ping_at`，发 Ping 后相对本次发送重排；`IN-14` 锁定（旧实现 200 ms 内 0 次 Ping，新实现 ≥3 次） |
| P1 | 格式热切换清空队列（2.0.3 P1 同族） | 保留 `block_acc` / queue / gate，只重建重采样器 |
| P1 | soxr 流式滞后 15 / 40 / 84 ms（48k / 44.1k / 8k） | 实测值经 `get_input_info` 上报，宿主时间轴减该值；44.1k 下若体感明显，退回 libsamplerate Medium 重测 |
| P1 | vendored soxr 编译失败或与 `cc` 版本不兼容 | 备选 libsamplerate（变长、单目录 C、无 cmake）；两条路径接口一致，只换 `resample.rs` 内核 |
| P1 | 时间轴混用（服务端 ms vs 本地样本） | `get_input_info` 暴露延迟；文档写死两套轴 |
| P1 | 宿主 pre-roll ring 溢出丢弃开头 | 宿主侧封顶 1–2 s；库仅保证已收到的不丢 |
| P2 | `QwenAsrStats` 前缀布局被破坏 | 只追加不改序，`struct_size` 语义不变 |
| P2 | MIT 代码并入 Proprietary 缺声明 | 迁移文件头保留 MIT 与来源 |
| P2 | 文档合并遗漏引用（原设计 1170 行 + 测试方案 550 行） | 交付时做引用清单核对 |

---

## 13. 工作量与里程碑

| 阶段 | 内容 | 人日 |
| --- | --- | --- |
| M1 | 删 VAD / segment / 模型 / 切档 / 预算，修编译，`frame_ms` 收敛为 100/128 | 1.0 |
| M2 | 输入层迁入 `src/input/`：下混、soxr 重采样与适配器、块聚合、RMS、flush；vendored soxr + `build.rs` | 2.5（**部分完成**：下混、soxr、块聚合、flush 已落地；RMS 排 3.0.3，门控取消） |
| M3 | 输出域计数改造 + 格式热切换状态保持 | 1.5 |
| M4 | ABI v3：3 个新符号（`feed_pcm_ex`/`flush_and_finish`/`get_input_info`）、事件追加、stats 扩展、config 重构 | 1.5（**进行中**：2 个符号已落地；`get_input_info` 排 3.0.3；事件 8–10 为规划；stats 扩展排 3.0.3） |
| M5 | 测试：IN-01–13 + 原 core 49 回归 + 集成重写 | 1.5 |
| M6 | 文档合并（本文件 + README + 测试方案 + 路线图） | 1.0 |
| M7 | 宿主插件改造与三采样率真机联调 | 1.5 |
| **合计** | | **10.5** |

多出的 0.5 人日全在 soxr 的 vendored 构建与延迟/扫频验证上（M2）。

关键路径是 M3——它同时卡住 M4 与 M5。建议 M1/M2 并行（删与搬互不冲突），M3 单独评审后再动 ABI。

---

## 14. 交付形态

产物从“两个库 + 一个联合包”收敛为“一个库 + 一个包”：

```
voice-stack-3.0.0/
├── lib/libqwen_asr.so.3          # 实体，SONAME=libqwen_asr.so.3
├── lib/libqwen_asr.so            # 链接期软链（不随包分发时由 dist.sh 生成）
├── include/qwen_asr.h            # 21 个符号的全量声明
├── examples/                     # minimal_test.c / abi_smoke.c / feed_ex_probe.c
├── docs/                         # 本文件 + README + 测试方案 + 路线图
├── licenses/                     # soxr-LGPL-2.1.txt + 来源与提交号说明
├── scripts/verify.sh             # 包内自检
├── VERSION                       # product_version=3.0.0 · abi=3 · release_date
├── MANIFEST.sha256
├── CHANGELOG.md
└── README.md
```

`verify.sh` 的断言相应改写：

| 断言 | 2.0.4 | 3.0.0 |
| --- | --- | --- |
| 动态库 | 2 个 | 1 个 |
| 导出符号 | `apx_*` 14 + `qwen_asr_*` 18 | `qwen_asr_*` 22 |
| 结构体尺寸 | `ApxEvent 72` / `ApxStats 96` / `QwenAsrStats 88` | `QwenAsrStats 144` / `QwenAsrInputInfo 32` / `QwenAsrEvent 80`（测试固定断言） |
| 禁止依赖 | 系统 OpenSSL | 同 |
| 模型文件 | 包内 2.2 MB Silero | **无** |

包体积预计从 5.9 MB 降到 2.5–3 MB 区间（去掉 2.2 MB 模型与 ORT 相关文档），**打包后以实际值替换此处**。

第三方依赖只有一项，且是源码级 vendored：

| 依赖 | 形态 | 说明 |
| --- | --- | --- |
| soxr `945b592b`（声明 0.1.3） | `third_party/soxr/` 源码 + `build.rs` 用 `cc` 编译 | 静态链入 cdylib，不链系统 `libsoxr`，不需要 cmake |

包内与 2.0.4 相比新增 `licenses/soxr-LGPL-2.1.txt`；`verify.sh` 增加一条断言：`ldd libqwen_asr.so.3` 不得出现 `libsoxr`。

---

## 15. 待拍板

1. `feed_pcm_frame` 兼容符号保留到 3.2，还是 3.0 直接删？（建议保留）
2. `max_sentence_silence` 默认 400 还是 300？（400 更稳，300 更快，需真机 A/B）
3. `gate_ms` 默认 3000 是否降到 1500？（省内存，但预卷窗口变短）
4. `AUDIO_BLOCK` 默认关，是否保留这个事件本身？（建议保留，调试价值高）
5. 44.1k 下 soxr 稳态滞后约 40 ms，可否接受？若真机联调时体感明显，是否退回 libsamplerate `SRC_SINC_MEDIUM_QUALITY` 重测（延迟更低，但 8 kHz 以上抑制约降 10 dB）。（建议先用 soxr，联调后再定）

---

## 16. 3.0.1 完善项与处置

3.0.1 是 3.0.0 之后的收尾轮，不新增能力，只做三类事：修跨任务残留、把隐含契约写进头文件、删掉多轮迭代留下的死代码。每条都给出"为什么必须做"，因为其中多数在单次会话里看不出来，只在输入法这种长驻进程里以"偶发丢字、卡住、越用越慢"的形态暴露。

### 16.1 P0：跨任务残留（已修）

| 问题 | 症状 | 修法 | 为什么必须修 |
| --- | --- | --- | --- |
| `pending_finish` 跨任务存活 | 上一句握手期松手留下的挂起收尾，会在下一句 `TaskStarted` 时被补发，导致新任务刚开始就被 finish | `start_task` / `reset` / `cancel` / `TaskFailed` / `on_lost` 五处全部清零 | 输入法一个进程连说几十句，任何一次"握手期松手"都会污染后续任务；单测里只起一个任务永远测不出来 |
| `acc` 与 soxr 状态残留 | 上一任务的半块音频和重采样器历史带进下一任务，表现为新句开头多出旧句尾巴、或首字偏移 | `start_task` 清 `acc` 并 `rs.reset()` | 重采样器是有状态滤波器，不重置会带着上一句的滤波器历史，属于隐性串音 |
| `flush_and_finish` 先置 `finished` 再投递 | 投递失败时任务永远等不到 `TASK_FINISHED`，宿主卡在"等结果"状态 | 改为投递成功后才清 `acc`、成功后才置 `finished`；失败可直接重试且幂等 | 网络抖动是常态；"失败但不可重试"等于把一次抖动升级成一次卡死 |

### 16.2 P1：契约缺口（已写进头文件，实现待排期）

| 缺口 | 现在的行为 | 契约怎么写 | 为什么需要 |
| --- | --- | --- | --- |
| 失败后无法直接重试 | `TASK_FAILED` 是终态，必须显式 `reset` 才回 `Idle` | 头文件明确"失败 → reset → 再 start"，不自动回 Idle | 自动回 Idle 会让宿主分不清"任务失败"和"任务正常结束"，错误处理没有锚点；显式 reset 让宿主必须处理一次，反而更难写出静默空跑 |
| 断线后不恢复任务 | `CONN_LOST` 只重连链路，旧任务作废 | 明确"断线即本句作废，宿主清空当前候选" | 半句话续传在协议层无法保证（服务端任务已销毁），承诺恢复只会让宿主叠字 |
| 无写超时 | 发送阻塞时靠 TCP 自身超时，可能几十秒 | 列为已知限制，写入风险表 | 输入法在弱网下会表现为"按住说话没反应"，需要有上界而不是无限等 |
| 回调重入无护栏 | 回调在任务线程同步执行 | 头文件写明：回调内不得阻塞、不得 `free/reset` | 宿主很可能在回调里直接更新 UI 或释放对象，一次误用就是死锁，事后极难定位 |
| 短语音/低电平无事件出口 | <1.2 s 或近静音素材不出字，也没有"无语音"事件 | 记为行为约束，宿主侧以 `TASK_FINISHED` + 空文本处理 | 这是模型侧能力边界，不是 bug；但必须让宿主知道"没字"是正常分支，否则会被当成失败重试 |

### 16.3 P2：工程化缺口（未做，属待排期）

- ~~**文档与代码漂移**：`audio_frame_ms` 白名单~~：已收敛。代码为 `[100,128,160,192]`，本文 §3.4 / §21 同步；192 档经真云 A-14 验证后进白名单，不再是"要扩未扩"的状态。
- **只收 s16le**：模型侧协议即 s16le，f32 入口属于额外能力，暂不做。
- **无长跑与 sanitizer**：61 条单测覆盖功能，但没有 8 小时连说、没有 ASan/TSan。跨任务残留这类问题恰恰是长跑才暴露，建议下一轮加"连续 500 句"压测与 TSan 构建。
- **无 install / pkg-config / CI**：当前交付是源码包 + 构建脚本，够自用，不够分发给别人。

### 16.4 本轮清理（删了什么、为什么能删）

| 删除项 | 位置 | 判断依据 |
| --- | --- | --- |
| `C_ABI_MISMATCH`(1011) + `_abi_mismatch_code()` | `error.rs` | 全仓无引用，ABI 版本不符已由加载期 `soname` 解决，错误码是空壳 |
| `SecretString`（struct + impl + Drop） | `config.rs` | 无构造点、无读取点；密钥只存在于配置 JSON 的解析过程 |
| `backpressure_metrics()` | `session.rs` | 无调用方，指标已由 `get_stats` 承担 |
| `input::ResampleError` 再导出 | `input/mod.rs` | 内部错误统一映射为 `QwenAsrError`，再导出会让外部以为这是稳定 API |
| `mod tests` 缺 `#[cfg(test)]` | `input/resample.rs` | 测试模块被编进 release 产物，白增体积与告警 |
| 宿主侧启动缓冲（`g_ring*`、`ring_push`、`drain_ring_unused`） | `examples/ctrl_talk.c` | 3.0 起库内已有启动缓冲，宿主再攒一份就是双重缓冲，还会掩盖库的丢音问题 |
| 冗余 `unsafe` 块 | `tests.rs` | Rust 1.90 下该 FFI 调用已安全，块多余 |

清理原则：只删"无引用、无外部契约、无测试依赖"三者同时成立的东西；对外符号一个没动（仍是 20 个），所以 ABI 兼容不受影响。

### 16.5 验证

- `cargo test --release`：61 passed / 0 failed / 3 ignored；release 构建零告警。
- demo 自检（16 kHz 直喂）：17.3 s 素材、136 次喂入、握手 493 ms、FTL 493 ms、EUL 1372 ms、本地 14.1 µs/次、RTF(local) 0.00011，文本完整。
- 未闭环项见 §16.2 / §16.3，均已在头文件或风险表留痕，不阻塞"能跑、能出完整文本"。

---

## 17. 3.0.2 契约定稿（文档先行）

本轮只做"把契约说准 + 让缺陷可被机器守住"，不加新功能。四条决定：

| 决定 | 内容 | 影响 |
| --- | --- | --- |
| 删库内门控 | §4.6 整节改写为"交还宿主"，去掉 `set_emit_gate`、3 s 环、`GATE_OVERFLOW` | ABI 22→21；状态机少一维；宿主改用 pre-roll ring（README 给示例） |
| 事件面收敛 | 取消 `GATE_OVERFLOW` / `FLUSH_COMPLETED`；保留 8 `AUDIO_BLOCK`、9 `RMS`（3.0.3）、10 `INPUT_FORMAT_CHANGED`（规划） | 事件编号一次定死，后续不再挪 |
| 超时拆两个 | `send_timeout_ms` 默认 3000（本地写阻塞上界）；`idle_timeout_ms` 默认 3000、上限 8000（服务端无事件静默上界）；**连续两次触发才判失败** | 单次抖动不判死；写成功≠对端收到，两个指标缺一不可 |
| 21 符号 | 只补 `get_input_info`（3.0.3），不再追 22 | 少一个长期包袱 |

实现状态矩阵（3.0.2 时点）：

| 能力 | 文档 | 代码 |
| --- | --- | --- |
| `feed_pcm_ex` / `flush_and_finish` / 启动缓冲 | 已定稿 | 已实现 |
| `pending_finish` / 跨任务清理 | 已定稿 | 已实现（回归用例见 §17.2） |
| RMS 事件（32 ms） | 已定稿 | 3.0.3 已实现 |
| `AUDIO_BLOCK` 事件 | 已定稿 | 3.0.3 已实现 |
| `get_input_info` | 已定稿 | 3.0.3 已实现 |
| stats 扩展（`frames_aggregated` / `resample_us_*`） | 已定稿 | 3.0.3 已实现 |
| `send_timeout_ms` / `idle_timeout_ms` | 已定稿 | 3.0.3 已实现 |
| 格式热切换 | 规划 | 未实现（当前返 1002） |
| 库内门控 | 已删除 | — |

### 17.1 头文件同步

`feed_pcm_frame` 的注释从 2.x 语义改为显式 deprecated，并写明四条差异（无启动缓冲、不分块、握手期 1003、残帧归宿主），避免接入者按旧描述写出双重缓冲。

### 17.2 黑盒回归（进程外 mock）

三条用例必须由独立进程的 mock WS 服务端驱动，不用进程内共享队列：

1. **握手期喂音不丢**：mock 延迟 800 ms 发 `task-started`，期间喂 2 s 音频；断言无 1003、mock 最终收到 ≥ 预期帧数。
2. **握手期收尾不丢**：握手期调 `flush_and_finish`；断言 `task-started` 之后 mock 收到 `finish-task`，且 `TASK_FINISHED` 到达。
3. **`pending_finish` 不跨任务**：任务 A 握手期 flush → `cancel` → 立即起任务 B；断言 B 收到 `task-started`、B 不被立刻 finish、B 能正常出字。

### 17.3 明确不做

库内门控、无语音事件、断线续传、32 位/ARM 适配（仅保留一行"soxr 交叉编译未验证"的边界说明）。

---

## 18. 3.0.3 实现说明

本轮把 §17 的契约全部落地：`get_input_info`（第 21 个符号）、stats 扩展、`RMS`/`AUDIO_BLOCK` 事件、两个超时参数。运行时行为有新增，但既有 20 个符号语义未变。

### 18.1 数据通路

输入管线（`abi.rs` 的 `InputPipeline`）在 `feed_pcm_ex` 内记录：原生样本数、16k 输出样本数、已交付块数、soxr 转换耗时（总/峰）。RMS 与 `AUDIO_BLOCK` 走**独立的无界事件通道**（`SessionShared::input_tx`），由会话任务线程取出后派发回调。不能用命令通道：握手期 2 s 音频会产生约 60 条 RMS，把有界命令通道塞满，`FeedPcm` 随即返回 1004（黑盒第 1 条实测复现过）。无界通道的代价是极端情况下事件积压，因此按“可丢”设计——丢一条 RMS 不影响业务。

### 18.2 事件语义与时间轴

- `sample_begin/end` 是 16k 输出域的半开样本区间，从本任务首次 `feed` 起计 0，`start_task` 清零；与 `sentence.begin_ms`（服务端毫秒轴）不混用。
- RMS 按喂入量切窗，不按墙钟：48 kHz 快喂时事件成串到达，宿主应按 `sample_begin` 排序消费，不要假设到达间隔等于 `rms_emit_ms`。
- `flush_and_finish` 会交付不足一窗的尾窗 RMS（区间长度为实际样本数），避免结尾电平永远不更新；`AUDIO_BLOCK` 的残块也在此时发出。
- 事件 8 默认关闭（`emit_audio_blocks=false`），只有调试/落盘才打开；关闭时 `blocks_emitted` 仍计数。

### 18.3 超时

- `send_timeout_ms`：只包 `send_text` / `send_binary` 两个写点，超时返回 `CoreError::Timeout`，按既有断连路径处理；`send_ping` 未包装（Ping 本身有 `pong_deadline` 兜底）。范围 500–60000。
- `pong_timeout_ms`：自 Ping 发出起的 Pong 等待窗口，3.0.5 起与 `ping_interval_ms` 解耦（旧实现取 `2×interval`，30 s 间隔得到 60 s）。范围 3000–30000，且必须 `<= ping_interval_ms`，否则 `1002`。窗口短于间隔保证“一 Ping 一判”，迟到 Pong 不会与下一轮配对而掩盖失步。
- `idle_timeout_ms`：`TaskStarted` 后武装，每条入站消息重置并清 strikes；首次到点只重新武装，第二次仍无任何入站才判失败，实际窗口 2×（默认 6000 ms）。失败走断连流程（`CONN_LOST`），不是 `TASK_FAILED`；宿主应以连接态而非任务态判断这类失败。
- 两个超时都不含“服务端已收到但未回包”的区分能力，只能归因到链路静默。

### 18.4 stats 与 `get_input_info`

`QwenAsrStats` 88 → 144 字节（追加 7 个 u64：原生样本、16k 样本、块数、聚合块数、转换总耗时、转换峰值、格式变更保留位），按 `struct_size` in/out 契约写入，旧宿主传 88 仍安全。`QwenAsrInputInfo` 固定 32 字节，`resample_latency_samples` 取 `soxr_delay` 的当前输出样本数（16k 域），16 kHz 直通路径为 0。

尺寸以测试固定断言为准：`QwenAsrEvent` 80 B、`QwenAsrStats` 152 B（3.0.4 起）、`QwenAsrInputInfo` 32 B。改结构先改断言，避免宿主布局被静默破坏。

---

## 19. 3.0.4 稳定性与体验

3.0.4 不新增协议能力，修一处会误判断连的缺陷，并把“回调节奏”收进库内可控参数。ABI 只做加法：`QwenAsrStats` 144 → 152 B。

### 19.1 `idle_timeout_ms` 重新定义（修缺陷）

3.0.3 的实现在 `TaskStarted` 后无条件武装静默计时，6 s 无入站即 `CONN_LOST`。但默认 `ping_interval_ms` 是 30 s，Pong 要 30 s 才回一次——用户按下键后思考 6 s 就会被判死，这是输入法最常见的节奏。3.0.4 改为：

- 只有**最近一次成功上行音频**距现在不超过 `idle_timeout_ms` 时才武装/继续计时；
- 到点先看这个条件：不满足就直接解除计时，不记 strike、不判失败；
- 满足时按原规则：第一次只重新武装，第二次仍无入站才失败；连续说话期间服务端 2×`idle_timeout_ms` 不返回任何消息，仍然判死。

这样静默期交给 `pong_deadline`（Ping/Pong 失步）处理，而“正在说话但服务端不回”仍能被抓到。两个计时器职责分开，不再互相误伤。

**3.0.6 修一处退化**：上行每帧成功后会调 `arm_idle()`，而它按 `last_inbound_at + idle_timeout_ms` 重算截止点。首次到点后这个基准已经落在过去，重算会让下一个 tick 立刻二次到点——2× 窗口静默退化成 1×。真云实测：`idle_timeout_ms=3000` 在最后一条入站后 **3.06 s** 就判死，而文案写的是 6000 ms。修法：`idle_strikes > 0` 时 `arm_idle()` 直接返回，只由入站消息清 strike。回归用例 `idle_double_window_survives_continuous_sending`。

**尾帧窗口必须有兜底截止**：`tail_frames > 0` 时 `finish_task` 只挂起、等宿主再补 N 帧。真云验收发现宿主松手后不再喂帧时，任务会永久停在 Streaming——既无 `finished` 也无 `failed`（原设计写的“由 idle 兜底”不成立：idle 只在有音频在途时计时，最后一帧之后 3 s 就不再有音频在途）。修法：开窗时同时设 `tail_deadline = now + min((tail_frames + 3) × audio_frame_ms, 3000 ms)`，到点强制发 `finish-task`；帧提前到齐则清截止。

窗口必须按 `tail_frames` 缩放，第一版写成固定 `2×frame_ms` 是错的：宿主按实时节奏补帧，`tail=8` 需要 1024 ms，256 ms 的窗口会在第 2 帧前掐断，语义上把 8 退化回 2。真云实测（4 s 语料、128 ms 帧、松手后不再补帧）三档呈单调关系，证明窗口已生效：`tail=0 → EUL 248 ms`、`tail=2 → 901 ms`、`tail=8 → 1668 ms`。

代价要写清楚：宿主松手后不再补帧时，`tail=N` 要白等满一个窗口才收尾，EUL 会多出约 `N×frame_ms`。所以 `tail_frames>0` 只适合**宿主手里确实还有 N 帧**（如自带 ring buffer 再补发）的场景，默认 0。回归 `tail_window_times_out_when_host_stops_feeding`、`tail_window_scales_with_tail_frames`。

**`intermediate_result_enabled` 是压测的前提**：库内默认 `false`（3.0 起由宿主显式开启，`ctrl_talk` 即为 `true`）。关闭时不请求中间结果，服务端只会回 `sentence-begin` 与 `sentence-final` 两个事件，句中零消息——这会被 2×idle 窗口正常判死，是配置行为，不是缺陷。压测脚本 `cloud_rate_probe.py` 已改为默认开启（`--no-intermediate` 可关），避免把“没开中间结果”误读成“服务端不出 partial”。开启后 1× 连续 6/10/15 s 实测 partial 间隔 0.35–0.45 s、最大 1.15 s，6 s 窗口余量约 5 倍，长句不需要额外兜底。

**3.0.6 补一处活性缺口（T2 硬阻断实测暴露）**：`arm_idle` 的判据只有“最近一次成功上行音频在 `idle_timeout_ms` 内”，而**上行被阻塞时这个时刻本身也不再前进**。结果是“本端在写、外部不推进”的最坏情况（对端不回 ACK、出口被切断）既不满足 idle、也没有任何别的本地上界，会话可以几十秒不动。T2 用 `nft` 按对端 IP `drop` 实测：切断后 14 s 内零事件。

修法是引入第二个证据 `uplink_stalled()`：**已提交未确认上行的帧数（`frames_submitted - frames_sent`）> 0，且成功上行时刻已超过 300 ms 没前进**（300 ms ≈ 2 个 128 ms 帧的余量，避免正常抖动误判）。判据改为“音频近期在走 **或** 上行被阻塞”，阻塞态下截止点用“此刻 + 窗口”而非 `last_inbound`（否则基准落在过去，每个 tick 立即到点空转）。第二次判定时同样接受阻塞态，失败文案区分两种情况：`服务端静默超过 X ms 且上行积压 N 帧（出口阻塞 / 半开链路）`。

**断链清理本身必须有上界**：同一轮 T2 还发现，`on_lost` 里 `ws.close().await` 会先给对端发 close 帧再等回收；对端不可达时这一步能长时间不返回，而它跑在会话的单线程 `select!` 里——一次 close 就把 idle / tail / starting / reconnect 全部计时器一起冻住，看起来像“库没有任何超时”。修法：`close` 包 500 ms 本地上界，超时即丢链路。T2 复测：切链后 **3.65 s** 出 `TASK_FAILED(CONNECTION_LOST)`（= `send_timeout_ms` 3 s + 0.5 s close 上界），文案为“本地写阻塞超过 send_timeout_ms”。

因此 3.0.6 的断链判死有三级本地上界，谁先到谁负责：单帧写 `send_timeout_ms`（默认 3 s）→ 静默 2×`idle_timeout_ms`（默认 6 s）→ 收尾兜底 `tail_deadline`（≤3 s）。三级都失效才说明配置被改坏了（如 `send_timeout_ms` 与 `idle_timeout_ms` 都调到极大）。

### 19.2 统一 128 ms（撤销首块缩短）

原先设计任务前 2 块按 64 ms 交付，再把首块降到 48–64 ms 试过一轮。两轮真人语料实测都不支持：

- 64 ms vs 128 ms 首块：FTL 配对差 −1.1 ms（95% CI [−5.1, +2.8]）；
- 100/100 vs 128/128：FTL +24–32 ms（剔除异常值后），final p90 从 327 ms 升到 503 ms；
- 100 首块 + 128 稳态：FTL +236 ms；100/160 混合：FTL +62 ms。

服务端按自己的组帧/断句窗口出首个 partial，128 ms 与它对齐；任何短块或混合都会留下残片，反而多等一个窗口。**定稿撤销首块分支，`feed_pcm_ex` 一律按 `audio_frame_ms`（默认 128）聚合，`short_blocks_left` 与相关断言删除。** 数据见 `results/voice-stack-3.0.4-切片交叉对比.md`。

首字优化的正确方向是连接预热（实测按下→TaskStarted 497→221 ms）与事件面，而不是切碎本地块。

**宿主视角端到端首字（3.0.6 实测，A-18）**：用 `tools/host_e2e_latency.py` 按整帧节奏模拟声卡回调，量"开口到首个非空 partial"——冷启动 p50 **397 ms**（376–458，3 轮），`prewarm_connection=true` p50 **361.5 ms**（358–374）。构成里约 280–380 ms 是握手 + `run-task` 往返，再加一个 128 ms 聚合块；单次 `feed_pcm_frame` 耗时 p99 ≤ 0.08 ms（预算 128 ms 的千分之一量级），本地不是瓶颈。

### 19.3 连接预热（默认关闭）

`prewarm_connection`（bool，默认 `false`）：`configure` 后即建立 WSS 连接，但不发 `run-task`；`start_task` 检测到链路已就绪时直接在链路上建任务，把握手约 287 ms 移出按键路径。

失败只记 Debug 日志并清链路状态，不上抛事件、不自动重连；预热连接由既有 30 s Ping 维持。

**默认关闭的原因**：只建链不建任务是否计费、是否占并发配额，尚未实测。默认打开等于替宿主做一个收费决策，因此在确认前保持关闭。

### 19.4 `intermediate_emit_ms`：中间结果节流

| 项 | 值 |
| --- | --- |
| 键名 | `intermediate_emit_ms` |
| 范围/默认 | u32，0–1000；0 = 按服务端节奏逐条上抛 |
| 作用对象 | 仅 `INTERMEDIATE` |
| 合并 | 同一句只留最新 pending，被覆盖的计入 `intermediates_coalesced` |
| 上抛 | 尾沿触发：到点发 pending；最坏额外延迟 = 一个 interval |
| final | 到达即丢弃 pending，直接发 `SENTENCE_FINAL` |

节流是**事件节奏**，不是渲染策略。库不定义 preedit、不做 diff、不决定“稳定前缀”；宿主拿到的是整句假设，怎么画由应用层决定。库只保证：同一句 partial 有序、final 不丢、final 不早于同句 partial。

实现约束：会话任务单线程 `select!` 驱动，节流挂绝对 deadline，禁止在回调或入站处理里 `sleep`。

### 19.5 背压建议

策略枚举已有 `DropOldest / DropNewest / Reject`，不新增取值。听写场景建议 `DropNewest`：丢尾部可感知、可重说；`DropOldest` 丢的是已经说过的音频，表现为句中缺字且用户无法察觉。被拒绝的帧数已由 `queue_rejected` 上报，不需要新计数。

### 19.6 宿主职责边界（写进 README）

- **pre-roll 归宿主**：采集常开，ring 保留 200–300 ms，按下时先补喂。demo 已补 240 ms。
- **preedit 归宿主**：partial 只进 preedit，final 才提交；diff/稳定前缀由宿主做。
- **计时归宿主**：库不埋端到端时间戳；demo 打印 press→首包→首 partial→final 四段。

### 19.7 统计扩展

`QwenAsrStats` 144 → 152 B，新增 `intermediates_coalesced`。尺寸断言同步为 80 / 152 / 32。

---

## 20. 3.0.5 保活窗口与链路失效处理

3.0.5 只做两件事：把 Pong 等待窗口从“派生值”改成“独立配置”，并把“链路怎么判死、判死之后怎么走”写成明确契约。不改协议、不改 ABI 布局、不扩符号。

### 20.1 两层超时必须分清

| 层 | 归属 | 数值 | 作用 |
| --- | --- | --- | --- |
| 远端空闲回收 | DashScope 网关 | 实测约 61–66 s | 不发任何帧的空闲链路会被回收 |
| 本地保活 Ping | 本库 | `ping_interval_ms`，默认 30 s | 越过远端回收点，让链路长期存活 |
| 本地 Pong 窗口 | 本库 | `pong_timeout_ms`，默认 15 s | 判断“Ping 发出后链路是否仍然通” |

前两层是“别被对方掐掉”，第三层是“确认自己这边还活着”。三者混为一谈会得出错误结论：例如把“60 s 断链”当成服务端硬上限，实际那是远端回收；而 15 s 窗口是对**我们自己的**判死阈值。

### 20.2 实测依据

- 直连探针（不经本库）：`101 Switching Protocols` 后于 0/30/60 s 发 Ping，Pong payload 原样回显；首个 Pong 耗时 4.0 s，其后 0 ms；链路挂到 100 s 无 Close 帧、无服务端主动 Ping。
- 库侧探针：`prewarm_connection=true`、`ping_interval_ms=30000`，建链后空转 100 s，每 10 s 采样状态，全程 `CONNECTED + IDLE`，无 `CONN_LOST`、无 `RECONNECTED`。
- 结论：服务端**实现并应答** Pong，且不主动踢有保活的链路；`pong_timeout_ms` 取 15 s 对 4.0 s 的最坏观测留约 4 倍余量。

### 20.3 判死与恢复规则

1. **周期 Ping**：按 `ping_interval_ms` 发送；发出后若 `pong_timeout_ms` 内未收到 Pong，判链路失步，走断连流程。
2. **发送即失败**：`send_text` / `send_binary` 返回写错误（连接不存在、已关闭）时，不等待下一轮 Ping，当场判链路失效。
3. 两条路径收敛到同一状态流转，**不需要额外互斥锁**：连接态本身就是权威，`CONNECTING` 期间新到的发送请求排队，不会并发建链。
4. **重连不区分首次与重试**：状态机只有 `DISCONNECTED / CONNECTING / CONNECTED`（外加 `FAILED` 终止态），首次握手与断后握手走同一套流程、同一份重试配额（`reconnect_max_attempts`，默认 3）。发起原因（`Initial / PingTimeout / SendError`）只用于日志与诊断，不进状态枚举。
5. **每次握手得到的是全新链路**：WebSocket 无续连语义，服务端眼里就是一条新连接。客户端内部可以把它叫重连，但链路层不承载“接续”概念。
6. **补发边界（任务级续跑）**：`TaskStarted` 之前的失败不丢缓冲——新建一条链路、换新 `task_id` 重发 `run-task`，只重放 `seq > sent_seq` 的未上行帧，**旧任务与它的服务端上下文一律作废**（新链路在服务端是全新 task，不会把第一帧续到上一句后面）。续跑只做一次；断链时积压超过 8 帧（约 1 s）则不再续，直接 `TASK_FAILED(code=RESUME_ABANDONED)`。已 `TaskStarted`（`task_announced`）之后再断链一律 `TASK_FAILED`，不重放。详见 §21.5。
7. **重试耗尽**：进入 `FAILED` 终止态，上抛分类错误（认证 / 参数 / 网络 / 超时），由宿主决定提示方式；库不碰 UI，也不缓存用户语音。
8. **Ping 禁用**：`ping_interval_ms=0` 时不做 Pong 判定（`pong_timeout_ms` 配置被忽略），链路失效只依赖发送失败与读错误。

### 20.4 `pong_late_count`

`QwenAsrStats` 新增 `pong_late_count`（占用原 `reserved[0]`，结构仍是 152 B）：自 Ping 发出起超过 5 s 才收到 Pong 的累计次数，只做诊断，不参与判定。

### 20.5 `lag_frames`

`QwenAsrStats` 新增 `lag_frames`（3.0.6，占用原 `reserved[1]`，结构仍是 152 B）：**本任务内**待发帧数的峰值，入队 / 出队经 `refresh_depth` 时采样取最大，`start_task` 归零。

与 `queue_depth` 的分工：`queue_depth` 是快照，抓不到瞬时尖峰；`lag_frames` 回答“排空跟不跟得上”——峰值 2–3 帧属正常，持续接近 `queue_capacity` 说明上行慢于采集或链路拥塞，续跑后该值偏高也提示重放把首字拖慢了。

- 恒为 0：说明 15 s 窗口充裕。
- 非零且接近窗口上沿：说明服务端控制帧处理时延不稳定，应回退到 20–25 s，而不是继续压窗口。

### 20.5 验收用例

| 用例 | 判据 |
| --- | --- |
| `pong_timeout_is_independent_of_ping_interval` | `ping_interval=50 ms` + `pong_timeout=3000 ms` 时，1.2 s 内不得判失步；证明窗口不再派生自间隔 |
| `pong_timeout_emits_connection_lost` | 对端不回 Pong 时按窗口判失步，`last_error` 含 `Pong` |
| 配置校验 | `pong_timeout_ms` 越界（2999 / 30001）或大于 `ping_interval_ms` 时返回 `1002` |
| 空闲 100 s 真云 | 无 `CONN_LOST`、无 `RECONNECTED`，状态恒为 `CONNECTED` |

---

## 21. 3.0.6 任务边界：启动缓冲、续跑、尾帧收尾

3.0.6 只改任务边界，不改协议、不改 ABI 布局、不扩符号。范围：一条启动缓冲带、启动期续跑、尾帧收尾、按帧透传的帧长契约。**预录明确不做，归宿主**。

### 21.1 总纲：只有一条缓冲带，缓冲期从 `start_task` 起算

内核只有一种音频缓冲模型：帧按序进入一条带单调序号的连续序列，任务边界只是这条序列上的标记点。

```
按键 start_task │ 缓冲期（startup_buffer）│ TaskStarted │ 稳态队列 │ 松手 finish_task │ 尾帧 N 帧（tail）│
```

三个观察点：

- **缓冲期 = `start_task` → 收到 `TaskStarted`**，不是“握手完成”。握手、`run-task` 往返、等 `TaskStarted` 都在缓冲期内。
- 缓冲期内收到的帧全部进 `startup_buffer`，不进稳态队列。
- 缓冲期长度由链路状态决定：链路已在，约等于 `run-task` 往返；链路不在，再加一次握手；以为链路在、实际已断，等于一次失败的写 + 握手。

三条路径共用一套代码，差别只在缓冲期内是否多了一次失败发送：

| 路径 | 缓冲期内发生了什么 |
| --- | --- |
| 本地 `DISCONNECTED` | 握手 → `run-task` → `TaskStarted` |
| 本地 `CONNECTED`（真实可用） | `run-task` → `TaskStarted` |
| 本地 `CONNECTED`（实际已断） | `run-task` 写失败 → 判链路不可用 → 握手 → `run-task` → `TaskStarted` |

第三条路径上的那次失败写**不得污染状态**：不清 `startup_buffer`、不丢帧、任务不置终态。缓冲里的帧一帧不少，只是晚到一个握手的时间（约 200 ms，2 帧左右）。

**按键前的音频不归内核**。宿主在按键时自己从本地 ring 里取最近 240–300 ms 先喂进来即可——宿主本来就为采集维护着 ring，内核再存一份纯属重复；而且内核在 `IDLE` 期拿不到“按键了没有”这个信号，只能靠“一直喂”，等于让宿主替内核做预录。

### 21.2 帧序号与已发送水位线

- `recv_seq`：每收一帧 +1，与墙钟无关。帧长固定，N 帧即确定时长。
- `sent_seq`：已成功上行的最大帧号。

唯一用途是**启动期续跑**：重连后重放全部 `seq > sent_seq` 的帧，已上行过的不重复发送。

实现口径：

- `startup_buffer` 的元素是 `(seq, frame)`，**先发后弹**：发送失败时该帧仍留队首，`sent_seq` 停在上一次成功处，重放既不丢帧也不重复。
- 稳态阶段不逐帧维护 `sent_seq`，入队即视为“将上行”并追平 `recv_seq`。稳态帧不需要重放，`DropOldest` 丢掉的帧本来也不该重放，这种近似无害。

水位线只解决“重复上行”，不承担并发控制。

### 21.3 预录：内核不做（3.0.6 决定）

- 内核**不提供**预录环，没有 `preroll_frames` 配置项，`IDLE` 期 `feed_pcm_frame` 一律返回 `1003`，不接收任何音频。
- 宿主侧做法：常驻采集线程维护一个 240–300 ms 的 ring；按键时先按帧把这段历史补喂进 `feed_pcm_frame`（每帧仍是该档整帧），再进入正常流。
- 按键与音频的对齐、ring 容量、丢旧策略全部由宿主决定——这些依赖宿主自己的采集时钟与 UI 事件，内核看不到也不该替它决定。
- 已下发 `start_task` 但链路未就绪时，任务态会短暂回填 `IDLE`；此时帧仍进 `startup_buffer`（判据是 `active_task_id` 已存在），**缓冲期不会因链路没通而丢帧**。

### 21.4 尾帧收尾（`tail_frames`）

- `finish_task` 在 `STREAMING` 且 `tail_frames > 0` 时，置内部 `tail_pending = tail_frames`，对外任务态**仍为 `STREAMING`**，继续收帧、继续上行。
- 每上行一帧 `tail_pending` 减 1，减到 0 时发 `finish-task`，任务态转 `FINISHING`。
- 收尾窗口内调用 `start_task`：清 `tail_pending`，沿用原 `task_id`，**不新建任务、不重抛 `TaskStarted`**。
- 收尾窗口内断链：`tail_pending` 清空，直接 `TASK_FAILED`（该段音频已上行过，不能续跑）。
- 不设独立兜底超时：帧不到齐由 `idle_timeout` 兜底。
- 门禁：`start_task` 在 `STREAMING` 时也放行到内核，由内核判定“是否在尾帧窗口内”，不在窗口内仍返回 `1003`；C 入口的乐观置位只在 `IDLE` 执行。

**尾帧为什么留内核、预录为什么不留**：`finish_task()` 只是入队，真正发 `finish-task` 的是发送泵，宿主**无法观测**“`finish-task` 到底发出去了没有”。而尾帧的作用正是“在窗口内若用户又按键就撤销收尾”，这个判断必须发生在知道 `finish-task` 尚未发出的那一侧。预录没有这种信息不对称，所以归宿主。

`tail_frames > 0` 不再要求任何其他配置；它与预录原有的绑定校验已随预录一起删除。

### 21.5 启动期续跑

触发：任务处于 `STARTING` 且尚未 `task_announced`（`TaskStarted` 未发出），发生写失败或链路失效。

处理：

1. 关链路、清 `active_task_id`，**保留 `startup_buffer` 与 `recv_seq / sent_seq`**；
2. 置 `resume_pending = true`，任务态先置 `FAILED` 对外可见，但不广播 `TASK_FAILED`；
3. 按退避重建链路，成功后用**新 `task_id`** 重发 `run-task`，收到 `TaskStarted` 立即排空缓冲、抛 `TaskStarted`；
4. **只续一次**：`resume_used = true` 之后再次失败，直接 `TASK_FAILED`，不再续。

新链路是服务端上的全新 task，旧 `task_id` 不复用、旧上下文作废——这也是“不补发已识别内容”的根本原因：服务端不会把新 task 的第一帧当成上一句的后半句。

边界：

- 已 `task_announced` 后再断链，一律 `TASK_FAILED`，不重放。
- **积压超过 8 帧（约 1 s）不续跑**：链路断了这么久，说明这一段话已经不完整，硬塞会让服务端从句子中间切入而产出胡话，宁可直接判失败让宿主重来。
- 事件顺序 `CONNECTION_LOST → RECONNECTED → TASK_STARTED`；宿主必须容忍任务内“先报断链、随后自愈”，不得因 `CONNECTION_LOST` 清空输入状态。
- `pending_finish` 在续跑路径上保留：断链前已松手，`TaskStarted` 后先排空再立即 `finish-task`。
- 续跑期间再次 `start_task` 直接返回成功且不做事。
- 配额耗尽时清缓冲并抛 `TASK_FAILED(code=RETRY_EXHAUSTED)`；积压超限时抛 `TASK_FAILED(code=RESUME_ABANDONED)`。

### 21.6 两套重试计数

| 计数器 | 作用域 | 归零时机 | 用途 |
| --- | --- | --- | --- |
| `task_attempts` | 单个任务（`start_task` → 结束） | 任务结束即丢弃 | 判定任务是否放弃 |
| `reconnect_attempts` | 连接 | 握手成功即归零 | 空闲保活重连的退避 |

两者不可合并：空闲期自动重连会污染任务配额；只保留任务级计数则空闲保活失去退避依据。

`task_attempts` 计数规则：

- **计入**：连接超时、写失败、读 RST、Pong 超时、`1006` 异常关闭；
- **不计入，直接失败**：`INVALID_CONFIG` / `INVALID_STATE` / `INVALID_PARAMETER`、`AUTH_FAILED`、对端 close `1008 / 1009 / 4xxx`；
- 上限沿用 `reconnect_max_attempts`（默认 3）；达到上限 → `TASK_FAILED`，已建立的链路保留，宿主可重新按键开新任务；
- **不随握手成功清零**，这是状态机有界性的来源；
- 任务在非缓冲期被判死时，除 `CONNECTION_LOST` 外再抛 `TASK_FAILED(code=CONNECTION_LOST)`。

### 21.7 状态机

```mermaid
flowchart TD
    S([start_task]) --> ST[置 Starting<br/>缓冲期开始：之后每帧进 startup_buffer]

    ST --> Q1{本地连接态}
    Q1 -->|CONNECTED<br/>实际可能已断| SEND[发 run-task]
    Q1 -->|CONNECTING<br/>握手在途| WAITLINK[并入在途握手]
    Q1 -->|DISCONNECTED| HS[握手]

    SEND --> R1{写入结果}
    R1 -->|成功| WAIT[等 TaskStarted]
    R1 -->|失败| FIX[判链路不可用<br/>保留 buffer · 清 task_id<br/>不置 TASK_FAILED]

    WAITLINK --> WAIT
    FIX --> CNT{可续跑? <br/>积压 ≤ 8 帧 · 未续过 · 计数未满}

    HS --> R2{握手成功?}
    R2 -->|否| CNT
    R2 -->|是| SEND2[新 task_id 发 run-task]

    SEND2 --> R4{发送成功?}
    R4 -->|失败| CNT
    R4 -->|成功| WAIT

    CNT -->|是| INC[task_attempts +1<br/>按退避等待]
    INC --> HS
    CNT -->|否| FAIL([TASK_FAILED<br/>RETRY_EXHAUSTED / RESUME_ABANDONED])

    WAIT --> R3{TaskStarted 到达?}
    R3 -->|到达| FLUSH[置 Streaming<br/>排空 startup_buffer<br/>单批 flush_batch_frames]
    R3 -->|之前又断链| FIX
    R3 -->|超 task_started_timeout| FAIL

    FLUSH --> STREAM([稳态流式])
    FLUSH -->|排空中断链| TF

    STREAM --> FIN{宿主 finish_task}
    FIN --> TAIL{tail_frames > 0?}
    TAIL -->|是| TAILW[继续收 N 帧<br/>收齐后发 finish-task]
    TAIL -->|否| FT[立即发 finish-task]
    TAILW --> FT
    FT --> FINISH[FINISHING<br/>等 final]
    FINISH --> DONE([任务成功完成<br/>final 上抛 · 回 Idle])

    STREAM -->|运行中断链| TF([TASK_FAILED<br/>不重放])
    FINISH -->|期间断链| TF
```

三条补充边：

- `Q1` 的 `CONNECTING`：握手期再次 `start_task` 并入在途握手，不新建第二条。
- `FLUSH` 的失败出口：`TaskStarted` 已到、`sent_seq` 已前进，只能 `TASK_FAILED`。
- `cancel` / `reset` 旁路：任意非终态可进，清缓冲、回 `DISCONNECTED`、撤销在途握手与已排定的重连。

### 21.8 防御约束

| # | 约束 | 目的 |
| --- | --- | --- |
| 1 | `feed_pcm_frame` 必须是该档位**整帧**：`len == block_samples × 2 == audio_frame_ms × 32`（100→3200 B，128→4096 B，160→5120 B），否则 `1002` | 按帧透传的契约在入口处一次拦下；错位音频不会静默上行、被服务端判成 1009 而污染重试计数 |
| 2 | 参数 / 状态 / 鉴权 / 格式类错误为 fatal，不重连、不计入 `task_attempts` | 确定性错误不做无用重试 |
| 3 | 对端 close `1008 / 1009 / 1011 / 4xxx` 归类为 fatal（3.0.6 已实现） | 对端明确拒绝时不再硬试。`1006` 不归类——它正是半开链路的主要表现，必须允许重连 |
| 4 | 同一 `code|reason` 连续两次即终止（3.0.6 已实现） | 兜住未归类的确定性错误，避免“重连成功、同因再死” |
| 5 | 启动期排空：默认全量立即发，单批 `flush_batch_frames`（默认 16）让出执行权；仅当积压 > `flush_backlog_frames`（>0 时生效）按 `flush_catchup_x` 倍实时累计节拍 | 常规积压只有 2–3 帧，节流只会拖慢本次话语；长断链恢复时才需要限速，避免一次灌入触发对端限流（倍率待真云实测） |

关于第 1 条：`feed_pcm_frame` 只有 `data + len`，没有采样率与声道参数，因此它**只能校验“整帧粒度”，不能验证内容真是 16 kHz**。4096 B 既可能是 16 kHz 单声道 128 ms，也可能是 48 kHz 立体声约 21 ms。内容正确由宿主保证（宿主按 16 kHz 采集/重采样）；内核这一层只保证“传进来的是一帧，不是一个半帧、不是两帧”。这个分工写进 §5 的 ABI 契约。

关于第 5 条：A-09 真云倍率实测（2026-12-05）已覆盖 2× / 3× / 5× / 10×：8 s 语料 5×(1.56 s)、10×(0.78 s) 完成 62 帧，60 s 语料 10× 在 5.98 s 内推完 468 帧（约 1.9 MB），全部 `task-finished`，`task_failed` 为空、无 close 码。结论：该服务端在这两个量级上不按瞬时速率拒绝，`1004` 未出现。`flush_catchup_x` 仍保持默认 2.0、上限 4.0——它是客户端侧保守闸门（保护宿主队列与 TCP 发送缓冲），不是服务端硬限的拟合；实测余量足够，不需要上调。

### 21.9 配置项

| 参数 | 单位 | 默认 | 范围 | 说明 |
| --- | --- | --- | --- | --- |
| `tail_frames` | 帧 | 0 | 0–8 | 松手后补收的帧数，0 为立即收尾（与 3.0.5 行为一致） |
| `flush_batch_frames` | 帧 | 16 | 4–64 | 排空时单批连发上限，到批即让出执行权 |
| `flush_backlog_frames` | 帧 | 0 | 0–64 | 节流闸门：积压超过该值才按倍率排空；0 = 不限速 |
| `flush_catchup_x` | 倍 | 2.0 | 1.0–4.0 | 闸门触发时的上行倍率（相对实时） |

校验：

- `tail_frames > 8` → `1002`；
- `flush_batch_frames` 不在 4–64 → `1002`；
- `flush_backlog_frames > 64` → `1002`；
- `flush_catchup_x` 不在 1.0–4.0 → `1002`。

预录没有任何配置项。

### 21.10 验收用例

| 用例 | 判据 |
| --- | --- |
| `idle_feed_rejected_1003` | `IDLE` 期喂帧 → `1003`，不投递、不计入 `frames_submitted` |
| `frame_len_mismatch_rejected_1002` | 128 ms 档喂 3200 B / 16384 B → `1002`，零上行 |
| `tail_frames_delay_finish_task` | `tail_frames=2`，第 2 帧上行后 10 ms 内发 `finish-task` |
| `tail_cancelled_by_start_task` | 收尾窗口内 `start_task`：不发 `finish-task`、`task_id` 不变、无新 `TaskStarted` |
| `tail_cleared_on_lost` | 收尾窗口内断链 → `TASK_FAILED`，`tail_pending` 清空 |
| `startup_resume_replays_buffer` | 启动期写失败 → 重连 → 新 `task_id` 重发 `run-task` → 缓冲帧全部上行且顺序不变 |
| `startup_resume_only_once` | 第二次启动期失败 → 直接 `TASK_FAILED`，不再续 |
| `resume_abandoned_when_backlog_exceeds_cap` | 断链时积压 > 8 帧 → 不换 `task_id`、不重放，直接 `TASK_FAILED` |
| `resume_preserves_pending_finish` | 续跑前已 `finish_task`，`TaskStarted` 后立即发 `finish-task` |
| `flush_backlog_throttle_engages` | 积压 6 帧：阈值 0 时 < 150 ms 排空；阈值 2、2× 时总跨度 > 250 ms |
| `fatal_error_no_reconnect` | 对端 close 1009 → 不重连、`task_attempts` 不变 |
| `task_attempts_not_reset_by_handshake` | 握手成功后再次失败，计数继续累加，达上限即 `TASK_FAILED` |

### 21.11 明确不做

- 不做预录（归宿主，见 21.3）。
- 不做整段音频缓存与补偿，只做任务边界前后的启动缓冲与尾帧。
- 默认不做发送速率控制；节流只是可关闸门，倍率待实测。
- 不改 `max_sentence_silence`（服务端句法切分与本地任务边界无关）。
- 不按短指令 / 长听写区分策略，三参数均为全局配置。
- 不打开音频设备、不做采集与 VAD；持续推帧由库外进程负责。

### 21.12 3.0.6 落地清单

| 文件 | 改动 |
| --- | --- |
| `src/config.rs` | 新增 `tail_frames` / `flush_batch_frames` / `flush_backlog_frames` / `flush_catchup_x`，含解析、默认值与校验；删除 `preroll_frames` / `max_frame_bytes` |
| `src/error.rs` | 新增 `CoreError::InvalidParameter`，映射 `1002`（不新增 ABI 码位） |
| `src/session/`（`mod` / `connect` / `task` / `audio` / `fault` / `keepalive` / `shared`） | 原 `session.rs` 已按职责拆分：`connect` 握手与重连、`task` 任务生命周期与尾帧、`audio` 入队与整帧校验、`fault` 断链/close 归类、`keepalive` 双窗口 idle 与 ping、`shared` 共享状态与统计；拆分为纯搬移，无行为变更 |
| `src/abi.rs` | `feed_pcm_frame` 按 `audio_frame_ms × 32` 校验整帧长度；`FeedPcm` 门禁回 `Starting | Streaming`；`start_task` 在 `STREAMING` 放行（尾帧撤销）；乐观置位只在 `IDLE` |

单测：82 passed / 0 failed / 3 ignored，其中 3.0.6 新增 11 条（含 `frame_tier_192ms_accepted_and_len_enforced`）：`idle_feed_rejected_1003`、`frame_len_mismatch_rejected_1002`、`flush_backlog_throttle_engages`、`resume_abandoned_when_backlog_exceeds_cap`、`classify_close_rules`、`close_1009_fails_task_without_reconnect`、`lag_frames_records_peak_backlog`、`idle_double_window_survives_continuous_sending`、`tail_window_times_out_when_host_stops_feeding`、`tail_window_scales_with_tail_frames`；沿留 2 条（`startup_send_failure_resumes_once_with_new_task`、`startup_resume_stops_after_retry_quota`）。黑盒 9 条（新增“帧长契约”“close 1009 判死”）。

单测文件已拆分：`src/tests/mod.rs` 只留 `crate::` 导入与共享设施（Mock 传输层、探针 Mock、录制器），用例分在 `pure`（队列/状态/配置/协议/错误码）、`e2e`（内存 Mock 全链路）、`transport`（本地裸 WS 与握手回归）、`keepalive`（保活/idle/stats/ping）、`task`（3.0.6 任务边界、续跑、close 归类）五个子模块，统一 `use super::*;`。

**已知偏差**

1. 链路失效仍置 `CONN_FAILED`，未改成 §20.3 的 `DISCONNECTED`；改会牵动 4 条既有单测与宿主判定，登记为后续项。
2. §21.8 第 2–4 条：3.0.6 已实现 `1008 / 1009 / 1011 / 4xxx` 一次即 fatal、同 `code|reason` 两次升级 fatal（`CoreError::Fatal` → `1008`，事件码 `CLOSE_<code>`）。剩余未做：格式类错误（`allow_format_change`）本身未实现（见 §4.8）。
3. `lag_frames` 已于 3.0.6 加入 `QwenAsrStats`（占原 `reserved[1]`），见 §20.5。
4. ~~未在真云做 2×/3×/5× 入站倍率压测~~：已完成 2×–10×（含 60 s 大积压），未触发任何 close 或 `1004`；`flush_catchup_x` 维持 2.0（上限 4.0）并已有实测余量依据。


## 附录：与 2.0.4 的文档继承关系

| 2.0.4 文档 | 3.0 处置 |
| --- | --- |
| `qwen-asr-core-README.md` 协议、配置、基线、限制 | 原样继承，仅改库形态与音频入口章节 |
| `audio-preprocessor-design.md` §2 / §3 / §4 / §5 / §7.1 / §8 / §9 | 迁入本文件 §4、§7 |
| 同上 §6（VAD 后端）/ §7.2（段状态机）/ §19.3（能力矩阵） | 废弃 |
| `vad-asr-test-plan.md` | 保留公共用例，替换输入层章节，编号重排 |
| `vad-asr-integration-roadmap.md` | 重写为 3.0 单库路线 |
