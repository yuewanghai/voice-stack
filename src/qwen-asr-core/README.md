# qwen-asr-core

Qwen-Audio-3.1-ASR-Flash-Message 云端 ASR 会话核心库。路线：**Rust 内核 + 稳定 C ABI 包装层**，交付 `cdylib` 动态库供 Fcitx5 插件等宿主进程内加载。

> 2.0.0 起与 `audio-preprocessor 2.0.2` 同一发行包（`voice-stack-2.0.2`）交付；两个 `.so` 独立，ABI 仍为 1。

本期范围：WSS 协议会话、双维度状态机、命令通道、事件归一化、task_id 归属路由、分阶段背压、错误归一化、C ABI 全量接口。
音频采集 / 重采样 / 本地 VAD、输入法 UI 适配、密钥持久化均为上层预留插槽，本期不实现。

## 目录结构

```
qwen-asr-core/
├── Cargo.toml              # crate-type = ["cdylib", "rlib"]；rustls + ring 锁死，不链系统 OpenSSL
├── CHANGELOG.md            # 版本变更记录（语义化版本；ABI_VERSION 不随补丁版本递增）
├── build.rs                # Linux ELF 链接期注入 version script（符号白名单）
├── version-script.map      # 仅导出 qwen_asr_*，其余符号 local 隐藏
├── scripts/
│   └── dist.sh             # release 构建并整理 .so.1 实体 + .so 软链布局
├── include/
│   └── qwen_asr.h          # 全量 C ABI 头文件（与 src/abi.rs 对齐）
├── src/
│   ├── lib.rs              # crate 入口与模块声明
│   ├── runtime.rs          # 全局单例 Tokio Runtime
│   ├── session.rs          # 会话任务：权威状态机、命令处理、事件路由、背压
│   ├── transport.rs        # 传输层抽象（生产 WSS / 测试 Mock 可注入）
│   ├── connection.rs        # WSS 握手、Bearer 鉴权、帧收发封装
│   ├── protocol.rs          # 协议 JSON 编解码与服务端事件解析
│   ├── channel.rs          # 命令通道 mpsc 与有界音频队列
│   ├── state.rs             # 连接 / 任务双维度状态与组合回填矩阵
│   ├── event.rs             # 归一化事件枚举与用量快照
│   ├── config.rs            # 配置结构、参数校验、上下文裁剪
│   ├── error.rs             # 内部错误类型与 C 错误码映射
│   ├── abi.rs               # C 导出层：句柄、回调桥接、panic 隔离
│   └── tests.rs             # 单元 / 并发 / Mock 端到端测试
├── samples/
│   └── golden_samples.jsonl # 真实端点抓取的 golden 事件样本（15 条）
└── examples/
    ├── minimal_test.c       # 最小 C 调用示例（编译命令见下）
    └── abi_smoke.c          # C ABI 层云端冒烟骨架（ASan 下本地跑，门控见下）
```

## 构建

```bash
# 方式一：直接构建（cargo 裸产物为 libqwen_asr.so；ELF 内嵌 SONAME = libqwen_asr.so.1）
cargo build --release

# 方式二：发布脚本，构建并按 soname 约定整理产物布局（推荐用于链接 / 分发）
bash scripts/dist.sh
#   target/release/libqwen_asr.so.1  实体库（SONAME = libqwen_asr.so.1）
#   target/release/libqwen_asr.so    链接期软链 -> libqwen_asr.so.1
```

> 注意：动态链接器运行时按 SONAME 查找 `libqwen_asr.so.1`；若只保留 cargo 裸产物 `libqwen_asr.so` 而没有 `.so.1` 实体或软链，加载会失败（127）。分发 / 链接前请走 `scripts/dist.sh` 整理布局。

编译 C 示例：

```bash
gcc examples/minimal_test.c -Iinclude -Ltarget/release -lqwen_asr -o minimal_test
LD_LIBRARY_PATH=target/release ./minimal_test
```

C ABI 层云端冒烟骨架（`examples/abi_smoke.c`）：由环境变量 `QWEN_ASR_KEY` 门控，
缺失即打印 skip 并以 0 退出；回调内对 `text / error_code / error_msg` 做 `strlen`
+ 拷贝到本地缓冲的受控读取，用于在 AddressSanitizer 下验证事件字符串 NUL 结尾、
不产生越界读。建议在本地带 ASan 编译运行：

```bash
gcc examples/abi_smoke.c -Iinclude -Ltarget/release -lqwen_asr \
    -fsanitize=address -g -o abi_smoke
LD_LIBRARY_PATH=target/release ASAN_OPTIONS=detect_leaks=0 ./abi_smoke
```

> 该骨架依赖真实密钥与 ASan 环境，当前不纳入无密钥的 CI 常规用例。

## 配置 JSON（`configure` 入参）

```json
{
  "api_key": "sk-...",
  "endpoint": "wss://<按官方 WebSocket API 填入>",
  "intermediate_result_enabled": true,
  "disfluency_removal_enabled": false,
  "keep_dialect": false,
  "vad_model": "far_field_meeting_16k",
  "vocabulary": { "示例热词": 3 },
  "vocabulary_id": "",
  "language_hints": ["zh"],
  "max_sentence_silence": 800,
  "speech_noise_threshold": null,
  "heartbeat": false,
  "backpressure": "DropOldest",
  "audio_frame_ms": 128,
  "tail_frames": 0,
  "flush_batch_frames": 16,
  "flush_backlog_frames": 0,
  "flush_catchup_x": 2.0,
  "queue_capacity": 156,
  "ping_interval_ms": 30000,
  "auto_reconnect": true,
  "reconnect_max_attempts": 3,
  "connect_timeout_ms": 10000,
  "task_started_timeout_ms": 15000
}
```

约束（库内校验，越界返回 `INVALID_CONFIG`）：

- `vad_model`：`near_meeting_16k` / `far_field_meeting_16k`；
- `max_sentence_silence`：`[200, 6000]` ms；
- `speech_noise_threshold`：`[-1.0, 1.0]`；
- `language_hints`：最多 4 种；`vocabulary`：最多 50 条，权重 `1–5` 或 `50`；
- `api_key` / `endpoint` 为鉴权参数，不可热更；`update_config` 携带时返回 `INVALID_STATE`。
- `audio_frame_ms`：宿主分帧时长，**默认 `128`**，允许 `100` / `128` / `160` / `192`；其他值返回 `INVALID_CONFIG`。库不校验实际帧长（按帧透传），该值只用于折算队列容量与诊断日志；选型依据见设计文档 §9.2。
- `queue_capacity`：音频队列容量，单位是**帧数**。未显式配置时按 `20000 / audio_frame_ms` 折算（100 / 128 / 160 / 192 ms → 200 / 156 / 125 / 104 帧），保持约 20 s 积压窗口；显式配置后不再随档位变化。
- `ping_interval_ms`：传输层 Ping 间隔（ms），0 为禁用；**默认 30000（30 s）**。实测本端点空闲约 61–66 s 关闭，30 s ping 可越过断点且 pong 无丢失；20 s 余量更厚，60 s 余量过薄。`heartbeat`（应用层静音保活）**默认关闭**，配置插槽保留，静音帧是否计费待账单核对；`auto_reconnect` / `reconnect_max_attempts`：断连后指数退避重连（1/2/4/封顶 8s），鉴权失败不自动重连；`connect_timeout_ms`：握手超时；`task_started_timeout_ms`：等待 `task-started` 超时，超时归一化为 `TIMEOUT` 任务失败。

上下文（`update_context` 入参）：

```json
{ "context": [ { "role": "user", "input_text": "前文" }, { "role": "assistant", "text": "上一轮结果" } ] }
```

每类最多保留最近 5 条，整批合计不超过 400 字符，超长从尾部截断。

## 3.0.3 新增（事件与配置）

| 配置 | 默认 | 说明 |
| --- | --- | --- |
| `rms_emit_ms` | 32 | RMS 事件周期，0 关闭，上限 1000 |
| `emit_audio_blocks` | false | 打开才发 `AUDIO_BLOCK`（每块一次，调试/落盘用） |
| `send_timeout_ms` | 3000 | 本地写阻塞上界，超时走断链 |
| `idle_timeout_ms` | 3000 | 服务端静默上界，按 2× 判定（6000 仍无任何事件才失败），上限 8000 |

事件 8 `AUDIO_BLOCK`、9 `RMS` 的载荷在 `QwenAsrEvent` 尾部：`sample_begin/end`（16k 样本序号，半开区间）、`level_permille`（0–1000，仅 RMS）。时间轴每个任务从 0 起，`start_task` 清零。

新增查询：

- `qwen_asr_session_get_input_info(s, &info)`：`input_rate / input_channels / out_rate / frame_ms / block_samples / resample_latency_samples`（`soxr_delay` 的当前快照，不是常量）。
- `QwenAsrStats` 扩到 152 B（3.0.4 起；144 B 为 3.0.3 中间态）（`struct_size` in/out 仍兼容旧宿主）：新增 `frames_aggregated`、`resample_us_total`、`resample_us_max`、`input_samples_native`、`output_samples_16k`、`blocks_emitted`、`input_format_changes`。

## 3.0.5 新增（保活窗口可配）

- `pong_timeout_ms`：Pong 等待窗口，默认 **15000**，范围 3000–30000，且必须 `<= ping_interval_ms`。旧实现取 `2 × ping_interval_ms`（30 s 间隔 → 60 s 窗口），与远端约 61–66 s 的空闲回收数值重合，容易误判。
- `QwenAsrStats.pong_late_count`：>5 s 才应答的 Pong 次数，结构仍 152 B（占用原 reserved 位）。恒为 0 说明 15 s 窗口充裕；接近上沿则应放宽到 20–25 s。
- 链路判死有两条独立入口：Pong 超时、发送即失败（连接已关闭）。两者收敛到同一状态流转，不需要额外互斥——连接态本身是权威。重连不分首次/重试，共用一套握手流程与重试配额；每次握手都是全新链路，WebSocket 没有续连语义。

## 3.0.4 新增（稳定性与体验）

| 配置 | 默认 | 说明 |
| --- | --- | --- |
| `intermediate_emit_ms` | 0 | 中间结果节流，0–1000；0 = 按服务端节奏。尾沿合并，final 丢弃 pending |
| `prewarm_connection` | false | `configure` 后先建链、不建任务；把握手移出按键路径 |

- **`idle_timeout_ms` 语义修正**：只在“最近一次成功上行音频不超过该时长”时计时；静默期不判连，交给 Ping/Pong。连续说话但服务端 2× 时长不回才失败。
- **统一 128 ms**：撤销首块短帧分支，一律按 `audio_frame_ms` 聚合；真人语料 A/B 表明 64/100/混合均无 FTL 收益。
- **背压建议**：听写照写用 `DropNewest`（丢尾可感知）而非默认 `DropOldest`（丢已说过的音频）。
- **统计**：`QwenAsrStats` 152 B，新增 `intermediates_coalesced`。

### 3.0.6 新增

- **预录不做**：删 `preroll_frames`，内核不接收空闲期音频，预录归宿主 ring。
- **帧长契约**：`feed_pcm_frame` 必须是该档位整帧，`len == audio_frame_ms × 32`（100→3200、128→4096、160→5120、192→6144 B），否则 `1002`。该检查只保证“粒度是一帧”，不验证内容是否真 16 kHz（入口拿不到采样率）。
- **启动期续跑**：`TaskStarted` 前断链 → 新链路 + 新 `task_id` 重放未上行帧，只续一次；断链时积压 > 8 帧则 `TASK_FAILED(code=RESUME_ABANDONED)`。
- **尾帧**：`tail_frames` 0–8（默认 0，行为同 3.0.5），松手后补收 N 帧再发 `finish-task`。
- **排空节流**：`flush_batch_frames`（4–64，默认 16）、`flush_backlog_frames`（0–64，默认 0 = 不限速）、`flush_catchup_x`（1.0–4.0，默认 2.0，待真云实测后定）。
- **对端拒绝归类**：close `1008 / 1009 / 1011 / 4xxx` 一次即 fatal；其余码同一 `code|reason` 连续两次也升级 fatal。fatal 不重连、不续跑，直接 `TASK_FAILED`，事件码 `CLOSE_<code>`（对外错误码仍是 `1008`）。`1006` 不归类——半开链路就是它。
- **`QwenAsrStats.lag_frames`**：本任务内待发帧数峰值（占原 `reserved[1]`，结构仍 152 B），`start_task` 归零。`queue_depth` 是快照，抓不到瞬时尖峰；`lag_frames` 用来判断排空跟不跟得上。

### 宿主职责边界

- **pre-roll 归宿主**：采集常开，ring 200–300 ms；按下先把 ring 内历史按整帧补喂，再续实时。内核不提供预录配置项，`IDLE` 期 `feed_pcm_frame` 一律 `1003`。demo 已做 240 ms。
- **preedit 归宿主**：partial 只进 preedit，final 才提交；diff 与稳定前缀由应用层决定，库只保证事件有序与 final 不丢。
- **计时归宿主**：库不埋端到端时间戳；demo 打印 press → 首包 → 首 partial → final。

## 调用最小流程

1. `qwen_asr_session_new()` 创建句柄；
2. `qwen_asr_session_configure()` 注入配置（含 `api_key`、`endpoint`）；
3. `qwen_asr_session_set_callback()` 注册事件回调；
4. 按下：`qwen_asr_session_start_task()`，随后（可立即）开始喂音频；
5. `qwen_asr_session_feed_pcm_ex(s, data, len, rate, channels)` 持续喂**原生**音频——任意采样率/声道，库内下混、soxr、分块；
6. 松开：`qwen_asr_session_flush_and_finish()`，等 `TaskFinished`；
7. 收尾窗口（1.5 s）后再 `qwen_asr_session_free()`。

### 标准状态循环（输入法必读）

`TASK_FAILED` 是终态，不会自动回 `Idle`。长驻进程照下面写，否则第二次按下会拿到 1003：

```c
/* 按下 */
if (st_task == QWEN_ASR_TASK_FAILED) {      /* 上一句失败 */
    while (qwen_asr_session_reset(s) != QWEN_ASR_OK) usleep(1000);
}
qwen_asr_session_start_task(s);
/* …喂音… */
/* 松开 */
qwen_asr_session_flush_and_finish(s);
/* 回调里收到 TASK_FINISHED 后仍等 1.5 s，再复用或释放会话 */
```

握手期（`start_task` 刚返回、`TaskStarted` 未到）喂入的音频进库内启动缓冲，不会丢；宿主不需要再攒一份。

## 错误码

| 码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 1001 | 句柄为空或已释放 |
| 1002 | 配置 JSON 解析失败、字段越界，或 `feed_pcm_frame` 的帧长与该档整帧不符 |
| 1003 | 当前状态不允许该操作 |
| 1004 | 命令通道已满：喂帧 / 控制命令未能入队 |
| 1005 | 命令通道关闭 / 会话已释放 |
| 1006 | 鉴权失败 |
| 1007 | 网络 / 连接失败 |
| 1008 | 任务被服务端拒绝 |
| 1009 | 等待协议事件超时 |
| 1010 | 内部错误 / panic 已被捕获隔离 |
| 1011 | ABI 版本错配（预留） |

> `qwen_asr_session_get_state_text` / `qwen_asr_session_last_error` 成功时返回非负的完整文本所需字节数（不含末尾 NUL）；失败时返回负错误码，取绝对值对照上表，避免长度与错误码在同一非负值域内歧义。
>
> 关于 1004：一级命令通道（mpsc，64 槽）为无回执 `try_send`，同步返回的 1004 仅表示命令 / 音频帧未能进入命令通道；二级音频发送队列（`queue_capacity`，默认按 `audio_frame_ms` 折算，128 ms 档为 **156 帧**）按背压策略（`DropOldest` / `DropNewest` / `Reject`）在会话任务内处理，`Reject` 下队列满只记录到 `last_error` 与日志，不通过同步返回码回传给喂帧调用方。宿主收到 1004 应毫秒级退让后重试，不硬塞，且不得重复上行已确认入队的帧。

## 音频分帧档位（默认 128 ms）

宿主分帧按 **128 ms（4096 字节 / 2048 采样点）**，可选 100 ms（3200 B）与 160 ms（5120 B）。同一端点 / 模型 / 素材实测（短 2.97 s × 8 轮、中 7.80 s × 5 轮，严格 1× 节奏）：

| 指标 | 100 ms | 128 ms | 160 ms |
| --- | --- | --- | --- |
| 首字（音频起） | 303.6 ms | **258.6 ms** | 322.9 ms |
| 帧数（7.80 s 素材） | 79 | 61 | **49** |
| 7.8 s 极速灌入 `1004` | 1 次 | 0 | 0 |
| 折算 `queue_capacity`（≈20 s） | 200 | **156** | 125 |

- 128 ms 首字最优（较 100 ms 快约 45 ms、较 160 ms 快约 64 ms），与“服务端内部窗口接近 2048 采样点”的观测一致；160 ms 越窗后首字反而比 100 ms 更慢；
- 代价：128 ms 在 10 ms 采集回调下是 12.8 个，宿主需维护余数；单帧载荷 +28%；`finish_task` 前必须 flush 残帧（库不补零、不自动 flush）；
- 上述为单区域 / 单端点 / 当前模型版本的环境快照，换模型或区域须复测；128 ms 偏离官方“约 100 ms”推荐时长（4096 B 仍在 1 KB～16 KB 区间内）。

## 云端实测基线（环境快照，非 SLA）

真实 `wss://dashscope.aliyuncs.com/api-ws/v1/inference`、`qwen-audio-3.1-asr-flash-message`、16k/mono/s16le、100ms 分帧、每轮新建会话、各 3 次取中位数。样本仅单区域 / 单密钥 / 两段音频，数值不作对外性能承诺。（分帧档位对比见上节。）

**实时节奏（1×）**

| 音频 | 握手 | 首字(音频起) | 首字(总) | 尾延迟 | RTF |
| --- | --- | --- | --- | --- | --- |
| 2.97 s | 299 ms | 275 ms | 577 ms | 232 ms | 0.92 |
| 7.80 s | 341 ms | 285 ms | 626 ms | 311 ms | 0.95 |

**加速喂入**

| 音频 / 倍速 | 首字(音频起) | 尾延迟 | RTF |
| --- | --- | --- | --- |
| 2.97 s / 极速 | 85 ms | 348 ms | 8.5× |
| 7.80 s / 2× | 179 ms | 326 ms | 1.82× |
| 7.80 s / 极速 | 121 ms | 489 ms | 15.9×（尾延迟 489–869 ms） |

- **首字**：麦克风节奏音频起算约 0.27–0.29 s，总起算约 0.58–0.63 s；握手 + 就绪占总首字约 52%–55%。
- **尾延迟**：短句 0.18–0.24 s，长句 0.31–0.34 s；极速灌入升到 0.49–0.87 s 且方差增大。
- **吞吐**：1× 的 RTF 0.92–0.95 是喂入节奏下限；引擎吞吐约 9–16× 实时，2× 上行稳定（RTF 1.82）。
- **喂音建议**：实时链路 ≤2× 实时喂入；极速灌入仅用于离线批量转写。

**空闲保活与复测（2026-12-04）**

- 服务端空闲约 **61–66 s** 以 1000 / `Bye` 优雅关闭；间隔禁用（`ping=0`）下任务结束约 1 分钟断链，自动重连开启时出现一次 `ConnectionLost → Reconnected`。
- 传输层 ping 被计为活跃流量并重置空闲计时器：20 / 30 / 40 / 50 / 60 s 均可越过断点，60 s 余量过薄；默认间隔取 **30 s**，20 s 余量更厚，可按场景调整。
- 应用层 `heartbeat=true` + 静音 BINARY 帧在 Idle 期被接受，可存活 90 s 以上，是与 ping 独立的第二条保活路径；静音是否计入计费秒数待账单核对。
- 长音频 62.42 s：首字(音频起) 288 ms、RTF 0.993、末句尾延迟 313 ms，RSS 均值 8.0 MB 平稳；3 / 6 路并发首字 272–286 ms，无可测退化；预热链路较冷启动总耗时少 70–237 ms，首字差异不明显。
- 鉴权失败（401）归一化 1006 不重连；握手超时归一化 1009；连续两任务无帧泄漏、无陈旧事件。

**第二轮分档基线与用量口径（2026-12-04，环境快照，非 SLA）**

实时节奏（1×，单轮样本）：

| 音频 | 握手 | 首字(音频起) | 尾延迟 | RTF |
| --- | --- | --- | --- | --- |
| 2.97 s ×2 | 301 / 348 ms | 272 / 287 ms | 277 / 196 ms | 0.905 / 0.928 |
| 7.80 s | 293 ms | 271 ms | 380 ms | 0.941 |
| 31.21 s | 299 ms | 275 ms | 329 ms | 0.986 |
| 62.42 s | 299 ms | 276 ms | 264 ms | 0.994 |

- **并发**：3 / 6 / 10 路全部成功；首字均值 307 / 278 / 280 ms，10 路内首字无退化；尾延迟在 10 路出现分化（6 路 185–229 ms、4 路 472–490 ms，RTF 降到 0.85 档），样本量小，不归因于库侧缺陷。
- **长音频**：187.26 s 音频首字 272 ms、末句尾延迟 407 ms、RTF 0.997；RSS 2.4 → 12.1 MB、均值 11.9 MB，采样平稳，无 1004 / 丢帧。
- **背压**：7.8 s 极速灌入 ×2，每轮触发 1 次 1004，1 ms 退让重试后完整识别；未重发已确认帧。
- **usage / token 观测（非账单结论）**：`usage.duration` 四舍五入到整秒（2.97→3、7.80→8、31.21→31、62.42→62）；input 约 12.2–12.7 token/s，output 约 0.67–1.20 token/s；热词 3 条使 input 38→49（+11）；`continue-task` 上下文本轮 usage 无变化（是否单独计费待账单）；关闭中间结果 usage 不变，但结果帧 11→2、首字退化到句终约 3.24 s。
- **Token 对账**：测试前当日累计总量 4127（输入 3629 / 输出 498），测试后 6707，净增 2580；裸 WS 路径可采集 input+output 2412，差额约 168 推断来自库层路径，待账单闭环。

- **计费口径（待账单核对，勿作对外结论）**：同类 ASR 通常按输入音频秒数计费、输出文本不计费，发送速率一般不进计费公式；RPM 一般按连接 / 请求次数统计。上述均未经本轮账单验证，最终以百炼官方计费文档与实际账单为准。ping 帧、Idle 静音帧是否计入计费秒数尚未核对；本模型单价、并发槽位与限流阈值以百炼控制台为准。

## 宿主集成要点

- **握手缓冲归库**：`start_task` 返回后即可喂音；`Connecting` / `TaskStarting` 期间音频进库内启动缓冲，不返回 1003。宿主不要再维护第二份"冷启动缓冲"。
- **pre-roll 归宿主**：库不提供门控（3.0.2 决定删除 `set_emit_gate`）。按键前的 200–300 ms 想保住，由采集线程的 ring 自己做：按下时先补 ring，再续实时；ring 封顶 1–2 s，溢出建议丢最旧。
- **补发节奏**：`TaskStarted` 后内核立即排空启动缓冲，单批 `flush_batch_frames`（默认 16）即让出执行权；只有积压超过 `flush_backlog_frames`（>0 时）才按 `flush_catchup_x` 倍实时节流。常规积压只有 2–3 帧，宿主无需自己节拍。
- **收尾窗口**：`TASK_FINISHED` 之后仍可能迟到 `SENTENCE_FINAL`（实测 1.0–1.5 s）；会话对象不能在 `TASK_FINISHED` 当场释放。
- **失败分支**：`TASK_FAILED` 之后必须 `reset` 才能再 `start_task`；`CONN_LOST` 即本句作废，清空当前候选后再重连。
- **优化杠杆**：链路预热 / 复用 ＞ 喂入节奏控制 ＞ 缓冲上限；缓冲只能找回开头音频，压不了握手 RTT。

## 已知限制与待加固项

- 已在 x86_64 Linux 完成 `cargo test --release`（82 passed / 3 ignored；ignored 为 `QWEN_ASR_KEY` 门控的真实 wss 冒烟与长跑）、字母零告警与 `cargo build --release`：动态导出仅 `qwen_asr_*` 符号（3.0.3 为 21 个，含 `get_input_info`），soname `libqwen_asr.so.3`，无 `libssl` / `libcrypto` 动态依赖（rustls + `ring` 静态内置，`webpki-roots` 静态根证书）。C 示例以 `-Wall -Wextra` 编译链接通过。工具链兼容下限 `rust-version = 1.85`；本机 rustc 1.100.1 构建通过，其他工具链版本未复现验证；跨平台（macOS/Windows）符号收口与编译路径尚未验证。
- 测试含本地裸 `ws://` 回归：真实 TCP + WS 握手成功、401 归一化为鉴权失败且不重连、握手超时进入 Failed；另有握手期 `cancel()` 抢占在途握手、非法端点配置阶段拒绝、配置类连接错误复位 Failed 不残留 Connecting、`cancel()` 撤销已排定退避重连的回归；明文 `ws://` 仅回环地址放行，公网端点强制 `wss://`。真实 `wss://` 云端链路已跑通全链路并完成空闲保活、长音频、3/6 路并发、预热链路、鉴权失败 / 握手超时、任务边界复测（见上“云端实测基线”）；golden 事件样本固化于 `samples/golden_samples.jsonl`。另有 1 个 `#[ignore]` 门控真实 `wss://` 冒烟用例：由环境变量 `QWEN_ASR_KEY` 门控，缺失即跳过，运行 `cargo test -- --ignored` 执行，验证真实握手建链、任务就绪，以及不喂音频直接 finish 后服务端 `task-failed` 终态到达与错误字段非空。覆盖边界需注意：该 Rust 用例经 `TestHandler` 直达事件结构，不穿越 C ABI 字符串层（`AbiHandler::on_event` / `fill_event` / `CString`）；事件字符串 NUL 结尾的 C 侧受控读取由 `examples/abi_smoke.c` 在 ASan 环境下承担，`task-failed` 协议字段解析由单元测试 `parse_task_failed_header_error_fields` 覆盖。真云补测（3.0.6 第二轮）：上行 2×–10× 倍率（含 60 s 大积压）未被拒；192 ms 帧档 10 s / 17.9 s 正常；代理层半开 / close 1008 / 0.5× 慢上行三例通过；1 h 连续浸泡见 `docs/voice-stack-3.0-验收报告.md`。仍待补：弱网抖动量化、多区域端点、真实 fcitx5 宿主上机首字延迟。**soxr 的 vendored 构建只在 x86_64 + glibc 验证过，交叉编译（含 ARM）未验证**——这是已知边界，不是缺陷。
- 协议字段名（握手 URL、鉴权头、`run-task / continue-task / finish-task` 与四类服务端事件的确切嵌套）已经真实服务端接受验证；golden 样本见 `samples/golden_samples.jsonl`，可作为 Mock 脚本对齐字段结构的依据。
- 端点 URL 需按官方实时语音识别 WebSocket API 填入，仓库不内置云端地址。
- 密钥环（Secret Service）对接、密钥落盘持久化不在本期；`api_key` 仅在 `configure()` 调用期从内存接收。`SecretString` 占位已在 3.0.1 删除（无引用）；若后续要防内存残留，直接接 `zeroize`，不要再加空壳类型。
- 队列丢帧 / 拒绝 / 命令通道满计数、pong 失步判定、close code / reason 已落地；其中帧账与队列深度自 2.0.0 起通过 `qwen_asr_session_get_stats` 跨 C ABI 上抛（`QwenAsrStats` 152 B）。usage token 上抛、空闲链路回收、预热链路仍为后置项。
- 音频采集、重采样、本地 VAD、preedit / commit 等 UI 适配由上层模块实现。
