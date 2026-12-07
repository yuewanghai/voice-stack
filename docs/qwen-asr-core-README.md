> **随 2.0.4 双库包发布**：本文是 `voice-stack 2.0.4` 包内文档，描述 `libqwen_asr.so.1`（18 符号、ABI v1）。3.0 单库（`libqwen_asr.so.3`、21 符号）的权威说明见 `src/qwen-asr-core/README.md`，两者不可混用。

# qwen-asr-core

Qwen-Audio-3.1-ASR-Flash-Message 云端 ASR 会话核心库。路线：**Rust 内核 + 稳定 C ABI 包装层**，交付 `cdylib` 动态库供 Fcitx5 插件等宿主进程内加载。

> 2.0.0 起与 `audio-preprocessor 2.0.4` 同一发行包（`voice-stack-2.0.4`）交付；两个 `.so` 独立，ABI 仍为 1。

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
- `audio_frame_ms`：宿主分帧时长，**默认 `128`**，允许 `100` / `128` / `160`；其他值返回 `INVALID_CONFIG`。库不校验实际帧长（按帧透传），该值只用于折算队列容量与诊断日志；选型依据见设计文档 §9.2。
- `queue_capacity`：音频队列容量，单位是**帧数**。未显式配置时按 `20000 / audio_frame_ms` 折算（100 / 128 / 160 ms → 200 / 156 / 125 帧），保持约 20 s 积压窗口；显式配置后不再随档位变化。
- `ping_interval_ms`：传输层 Ping 间隔（ms），0 为禁用；**默认 30000（30 s）**。实测本端点空闲约 61–66 s 关闭，30 s ping 可越过断点且 pong 无丢失；20 s 余量更厚，60 s 余量过薄。`heartbeat`（应用层静音保活）**默认关闭**，配置插槽保留，静音帧是否计费待账单核对；`auto_reconnect` / `reconnect_max_attempts`：断连后指数退避重连（1/2/4/封顶 8s），鉴权失败不自动重连；`connect_timeout_ms`：握手超时；`task_started_timeout_ms`：等待 `task-started` 超时，超时归一化为 `TIMEOUT` 任务失败。

上下文（`update_context` 入参）：

```json
{ "context": [ { "role": "user", "input_text": "前文" }, { "role": "assistant", "text": "上一轮结果" } ] }
```

每类最多保留最近 5 条，整批合计不超过 400 字符，超长从尾部截断。

## 调用最小流程

1. `qwen_asr_session_new()` 创建句柄；
2. `qwen_asr_session_configure()` 注入配置（含 `api_key`、`endpoint`）；
3. `qwen_asr_session_set_callback()` 注册事件回调；
4. `qwen_asr_session_start_task()` 启动任务；
5. `qwen_asr_session_feed_pcm_frame()` 持续喂入 16k / mono / 裸 s16le PCM；
6. 语音结束 `qwen_asr_session_finish_task()`，等待 `TaskFinished` 回调；
7. 结束后 `qwen_asr_session_free()` 优雅关闭。

## 错误码

| 码 | 含义 |
| --- | --- |
| 0 | 成功 |
| 1001 | 句柄为空或已释放 |
| 1002 | 配置 JSON 解析失败或字段越界 |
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

- **冷启动缓冲归宿主**：`Connecting` 握手阶段库门禁拒收帧（返回 1003），握手期与按键前音频由宿主本地环形缓冲自持；库内 `TaskStarting` 启动缓冲只保 `run-task` 就绪后的头部帧。
- **预滚动缓冲**：宿主可保留按键前 150–250 ms 音频；前置段建议先经本地 VAD / 静音裁剪。
- **补发节奏**：历史缓冲补发 ≤2× 实时，就绪后约 200–300 ms 内平滑发完，不做瞬时 burst；节流节拍在宿主侧，库内 flush 为循环直发。
- **缓冲上限**：本地环缓存建议封顶 1–2 s，超时按 FIFO 丢最旧或提示。
- **优化杠杆**：链路预热 / 复用 ＞ 本地缓冲控制 ＞ 调整喂入速率；缓冲补发找回开头音频，不压缩握手 RTT。

## 已知限制与待加固项

- 已在 x86_64 Linux 完成 `cargo check --all-targets`（零告警）、`cargo clippy --all-targets`（0 告警）、`cargo test --lib`（49 passed + 1 ignored；ignored 为 `QWEN_ASR_KEY` 门控的真实 wss 冒烟）与 `cargo build --release`：动态导出仅 `qwen_asr_*` 符号（18 个，含 2.0.0 新增 `qwen_asr_session_get_stats`），soname `libqwen_asr.so.1`，无 `libssl` / `libcrypto` 动态依赖（rustls + `ring` 静态内置，`webpki-roots` 静态根证书）。C 示例以 `-Wall -Wextra` 编译链接通过。工具链兼容下限 `rust-version = 1.85`；本机 rustc 1.100.1 构建通过，其他工具链版本未复现验证；跨平台（macOS/Windows）符号收口与编译路径尚未验证。
- 测试含本地裸 `ws://` 回归：真实 TCP + WS 握手成功、401 归一化为鉴权失败且不重连、握手超时进入 Failed；另有握手期 `cancel()` 抢占在途握手、非法端点配置阶段拒绝、配置类连接错误复位 Failed 不残留 Connecting、`cancel()` 撤销已排定退避重连的回归；明文 `ws://` 仅回环地址放行，公网端点强制 `wss://`。真实 `wss://` 云端链路已跑通全链路并完成空闲保活、长音频、3/6 路并发、预热链路、鉴权失败 / 握手超时、任务边界复测（见上“云端实测基线”）；golden 事件样本固化于 `samples/golden_samples.jsonl`。另有 1 个 `#[ignore]` 门控真实 `wss://` 冒烟用例：由环境变量 `QWEN_ASR_KEY` 门控，缺失即跳过，运行 `cargo test -- --ignored` 执行，验证真实握手建链、任务就绪，以及不喂音频直接 finish 后服务端 `task-failed` 终态到达与错误字段非空。覆盖边界需注意：该 Rust 用例经 `TestHandler` 直达事件结构，不穿越 C ABI 字符串层（`AbiHandler::on_event` / `fill_event` / `CString`）；事件字符串 NUL 结尾的 C 侧受控读取由 `examples/abi_smoke.c` 在 ASan 环境下承担，`task-failed` 协议字段解析由单元测试 `parse_task_failed_header_error_fields` 覆盖。仍待补：弱网抖动、真实断网重连成功路径、多区域端点、长压测与“握手期缓冲 + ≤2× 补发”对照测量。
- 协议字段名（握手 URL、鉴权头、`run-task / continue-task / finish-task` 与四类服务端事件的确切嵌套）已经真实服务端接受验证；golden 样本见 `samples/golden_samples.jsonl`，可作为 Mock 脚本对齐字段结构的依据。
- 端点 URL 需按官方实时语音识别 WebSocket API 填入，仓库不内置云端地址。
- 密钥环（Secret Service）对接、密钥落盘持久化不在本期；`api_key` 仅在 `configure()` 调用期从内存接收。`config.rs` 内的 `SecretString` 为内存清零封装占位，待接入 `zeroize` 加固。
- 队列丢帧 / 拒绝 / 命令通道满计数、pong 失步判定、close code / reason 已落地；其中帧账与队列深度自 2.0.0 起通过 `qwen_asr_session_get_stats` 跨 C ABI 上抛（`QwenAsrStats` 88 B）。usage token 上抛、空闲链路回收、预热链路仍为后置项。
- 音频采集、重采样、本地 VAD、preedit / commit 等 UI 适配由上层模块实现。
