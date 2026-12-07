# voice-stack 4.0 开发指导

- 文档版本：**v1.18**（4.1 多订阅 / input_rate / rtt / commit_tail / 重连口径；与《定稿方案》v1.18 配套）
- 日期：2026-12-07
- 读者：实现 `qwen-asr-core`、`qwen-capture` 的开发者，以及接入这两个库的宿主（输入法）开发者
- 分工：定稿方案定“是什么”（契约与取舍），本文定“怎么实现”（模块、接口、时序、验收）

> v1.18（4.1）：新增 `qwen_asr_subscribe`/`qwen_asr_unsubscribe`（主回调 1 号，最多 4 个，超限 1004）；`input_rate` 非 16000 在 `start` 返回 1002；`stats.rtt_ms` 由 Ping→Pong 时差填充；`snapshot_commit_tail` 1–4 生效。版本串 `4.1.0`。矩阵新增 `subs_rate`、`leaseaudio`（停租后 `sent_frames` 不增长），14/14。
>
> v1.17 P0 修复：`feed_pcm` 多帧改单条 `FeedFrames`（整批进/整批拒，拒绝回滚聚合器）；`stop` 残尾改 `FinishTask{tail}`；`end` 的 tail 窗口内 `active` 必须为 1。批帧在命令通道内的积压计入 `queue_depth`/`lag_ms`。对应单测 `feed_frames_is_all_or_nothing`、`snapshot_restores_after_rejected_batch`，矩阵新增 `startedge`（task-started 延迟 300 ms 下 stop/cancel/destroy）。
> v1.16 收尾语义：`pre-roll` 默认 256 ms、`tail_ms` 默认 256 ms（0–640，32 ms 网格）；`end` 同步等 tail、停流后 `flush_ring()` 把残留喂完；`end` 必须早于 `stop`，否则 tail 帧被 `1003` 拒收。
>
> v1.15 补延迟基线：14 次真机 + 真云端（短句/长段/带停顿），首字 P50 405 ms、有效样本 P95 645 ms，末字 P95 ≤ 593 ms，本地 RTF ≤ 1.7%，上行零丢帧。首字用绝对时钟对齐，不再靠“猜开口时刻”。
>
> v1.14 打通掉线路径：采集 `begin` 时按 `wpctl inspect @DEFAULT_AUDIO_SOURCE@` 首行解析节点 id，传入 `pwshim_start(name, target, ...)` 并写入 `PW_KEY_TARGET_OBJECT`；C 垫片监听 registry，目标 `global_remove` 即置 `target_lost`，drain 判定扩为 `state==ERROR || target_lost`，上报 `1014` 并置 `active=0`。踩坑两条：目标传名字返回 2001，必须传节点 id；Rust 侧必须用 `CString`，裸 `&[u8]` 无 NUL 结尾会被 C 解析成垃圾，钉目标静默失效。
>
> v1.11 修正 v1.10 的归因：真正的原因是 `run-task` 里 `intermediate_result_enabled=false`，云端被要求不下发 partial，才有“6 s 无消息”。默认改为 `true` 后，真机实测 `composing` 连续推进；`idle_timeout` 的“只在上行被堵时判死”保留为兜底。
>
> v1.10 由真机实测回填：① `idle_timeout` 不再按“无结果”判死；② 空句尾不提交；③ `preroll_frames` 按快照 `Starting` 计数；④ 新增 `tools/dev_probe/`。
>
> v1.9 落缺陷收敛与回归：任务级鉴权三键拦截（1002 + 日志 `field`）、采集 `dropped_bytes` 统一 16k 字节、`stats` 的 `in_ring_frames`/`preroll_frames` 填真实值、命令门不再用滞后 `raw_states` 误拒、drain 线程失败回滚、快照回调串行化（`pushing/pending`）、2002/1014 落地、松键云端静默归 1009、快照两个节拍键生效。新增 `tools/simtest/` 六条用例。
>
> v1.19 落租约软/硬两阶段：软 3 s 只观察并继续上行，硬 4.5 s 才 flush+finish，收尾宽限 1.5 s，总上限 6 s；`finishing` 期仍不判租约。独立看门狗 250 ms 一跳，覆盖宿主完全不调用库的场景，但不覆盖会话线程死锁。
>
> v1.8 落收尾语义：`max_task_ms` 默认 300 s（60–600 s，全局或任务级 `cfg` 均可设，非法回落 300 s）；命中先发残尾+`finish-task`，进入 `finishing` 后 1500 ms 宽限，超时才 `1013`；`finishing` 期不判租约。
>
> v1.7 只动描述，不动接口：§0 加“现状以《voice-stack 4.0 现状：流水线与状态机》为准”的指向；§7.4 标注 `worker_threads` 键当前不被读取（`runtime.rs` 用默认核数）。

> v1.6 对照 v1.5 的改动：会话层接进 ABI。`abi_v4` 现在真的建链、上行、收结果、推快照；命令键按头文件统一为 `cmd`，补 `sync`；新增 §12.6 三条端到端跑法（mock 冒烟 / 文件喂真云端 / 真设备链路）。
>
> v1.5 对照 v1.4 的改动：把已落地的实现写回文档。① §12.1 补 4.0 骨架的实编命令（`--features abi-v4` 与独立 target 目录、`soname .so.4`）；② §12.2 的 P1 门禁改按事实写——**旧符号不是内部转发，而是 feature 互斥编译**；③ 新增 §12.5，记 ASR 侧聚合 9 项单测、24 项 C 冒烟与协议实测结论；④ 定稿方案 §13.2 的半帧直发由“暂定”改“已决”，本文不再重复论证。
>
> v1.4 对照 v1.3 的改动：接入真实 PipeWire 设备后回填四处。① `feed_pcm` 从白名单放开为任意偶数字节，聚合改为跨调用累积；② 采集层 `stats` 改字节/毫秒口径（`fed_bytes`/`rejected_bytes`/`dropped_bytes`/`preroll_ms`）并补 `neg_channels`/`task`/`last_error`/`diag`；③ §10.4 补 soxr 输出成簇的实测数据与「不攒整块」的理由；④ §12.3 单测表仍为 16 项，另记 `pw_probe` 不进 CI。

## 0. 这份文档管什么

三件事：

1. **两个库的 C 接口全文**——照着抄就能编译。
2. **跨模块契约**——采集层与 ASR 库之间只靠这 9 条约定耦合，任何一方私改都会导致对方静默出错。
3. **里程碑与验收命令**——每阶段结束跑什么、看什么数字。

不覆盖：协议字段语义（见定稿方案 §5）、租约与墙钟的参数依据（§6）、状态机迁移表（§7）。

**现状与描述的差异以《voice-stack 4.0 现状：流水线与状态机》为准**（2026-12-06 代码核对）。已知三处：tokio 未钉死 2 线程（默认核数）、soxr 在采集 RT 回调而非 ASR 线程、快照组装在独立 pusher 线程。

## 1. 模块划分与依赖

<img src="diagrams/stack40v3-modules.svg" alt="4.0 模块划分与依赖方向">

| 模块 | 产物 | 依赖 | 是否必需 |
|---|---|---|---|
| `src/qwen-asr-core` | `libqwen_asr.so.4` | 无系统音频库 | **必需** |
| `src/qwen-capture` | `libqwen_capture.so.1` + `libqwen_capture.a` | `libpipewire-0.3`、`qwen_asr.h` | 可选 |
| `include/` | `qwen_asr.h`、`qwen_capture.h` | — | 必需 |

**三条硬要求：**

1. `libqwen_asr.so.4` 的 `DT_NEEDED` 里**不得出现 `libpipewire`**。验证命令见 §12.1。
2. 依赖方向只有 `capture → asr`，单向。ASR 库不知道采集层存在，`qwen_asr.h` 里不出现 `qwen_capture` 任何符号。
3. 两个库都不得引用 Qt。Qt 只允许出现在宿主的适配层。

第 1 条的理由是部署现实：3.0.6 的 82 项 CI 跑在无 PipeWire 的云主机上，一旦硬链，`dlopen` 直接失败，整个测试矩阵失效。

注意第 2 条说的是**编译期头文件引用方向**，不是“运行时互不相识”。采集层持有 `qwen_asr*` 句柄，当然知道 ASR；不知道采集层的是 ASR。

## 2. 产物、构建与目录

```
work/vs300/
  Cargo.toml                  # workspace
  include/
    qwen_asr.h
    qwen_capture.h
  src/
    qwen-asr-core/
      Cargo.toml              # crate-type = ["cdylib","staticlib"]
      src/...
    qwen-capture/
      Cargo.toml              # crate-type = ["cdylib","staticlib"]
      src/
        lib.rs                # C ABI
        ring.rs               # 1024ms 定容环（单调计数器）
        pw.rs                 # PipeWire 最小 FFI 绑定
        fmt.rs                # negotiate_format() + 可选重采样
  examples/
    pw_demo.c                 # 采集层 + ASR 最小可跑组合
  pkgconfig/
    qwen-asr.pc
    qwen-capture.pc
```

**构建命令**（工具链必须显式指定，系统 cargo 1.81 会报 `feature edition2024 is required`）：

```bash
export PATH=/home/yuewanghai/.cargo/bin:$PATH \
       RUSTUP_HOME=/home/yuewanghai/.rustup \
       CARGO_HOME=/home/yuewanghai/.cargo \
       RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu

cargo build --release -p qwen-asr-core          # 单独构建 ASR 库
cargo build --release -p qwen-capture           # 需要系统已装 libpipewire-0.3-dev
```

**PipeWire 绑定方式**：自己写最小 FFI（约 300 行，只覆盖 `pw_init` / `pw_main_loop` / `pw_context` / `pw_stream` / `pw_stream_connect` 与 `process` 回调），不引入第三方 `pipewire` crate。理由是 crate 版本滞后于 0.3.x 的 API 变动，且我们要的只是一个 capture stream，不值得为它背一个语义漂移的依赖。

**pkg-config**：`qwen-capture.pc` 的 `Requires.private` 里写 `libpipewire-0.3`，`Requires` 里写 `qwen-asr`。这样静态链接时宿主能自动带上 PipeWire，动态链接时不会把 PipeWire 传给不需要它的程序。

## 3. `qwen_asr.h`：4.1 的 9 个符号

4.0 冻结的 7 个不动，4.1 新增 `qwen_asr_subscribe` / `qwen_asr_unsubscribe`；两者失败只返回错误码，不改变主回调语义。

```c
#ifndef QWEN_ASR_H
#define QWEN_ASR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QWEN_ASR_ABI_VERSION 4
#define QWEN_ASR_VERSION "4.0.0"

typedef struct qwen_asr qwen_asr;
typedef qwen_asr QwenAsrSession;   /* 3.0.6 类型名兼容别名 */

/* 快照回调：在 T1 工作线程触发。
 * snapshot 是 UTF-8 JSON，不以 NUL 结尾，长度由 len 给出。
 * 宿主必须在返回前把内容拷贝走，不得保存指针。 */
typedef void (*qwen_asr_snapshot_cb)(void *ud, const char *snapshot, size_t len);

/* 日志回调：可能在任意线程触发，level 见 §9.2。 */
typedef void (*qwen_asr_log_cb)(void *ud, int level, const char *msg, size_t len);

const char *qwen_asr_version(void);
int         qwen_asr_abi_version(void);

/* 返回 0 或错误码；成功时 *out 被赋值。
 * cfg_json 可为 NULL（读全局配置）。
 * snapshot_cb 必须非 NULL；log_cb 可为 NULL。 */
int  qwen_asr_create(const char *cfg_json,
                     qwen_asr_snapshot_cb snapshot_cb,
                     qwen_asr_log_cb log_cb,
                     void *ud,
                     qwen_asr **out);

void qwen_asr_destroy(qwen_asr *h);

/* 唯一控制入口。json 不以 NUL 结尾，长度由 len 给出。
 * 只在 T0 主线程调用；内部只做本地校验与投递，不等锁、不等网络。 */
int  qwen_asr_dispatch(qwen_asr *h, const char *json, size_t len);

/* 唯一数据入口。只在 T1 工作线程调用。
 * bytes 为任意偶数字节，2 <= bytes <= 65536；否则 1002。
 * 不要求对齐上行帧长：库内部跨调用累积，攒满 uplink_frame_ms 才上行。
 * 数据格式由 create 时的 sample_rate/channels 决定，默认 16k/mono/S16。 */
int  qwen_asr_feed_pcm(qwen_asr *h, const void *pcm, size_t bytes);

/* 诊断面。buf 容量由 *len 入参给出，出参为实际写入长度（不含 NUL）。 */
int  qwen_asr_stats(qwen_asr *h, char *buf, size_t *len);

#ifdef __cplusplus
}
#endif
#endif
```

**`feed_pcm` 为什么没有 `frame_ms` 参数**：帧长不是采集层的事。上行帧长只决定 ASR→云端的发包节奏，采集层只负责把 16k/mono/S16 交出来。把 `frame_ms` 放进参数，等于让两个角色共享一个它们本不必共享的数值。

**为什么从“白名单整块”改成“任意偶数字节”**（v1.4 的事后修正）：v1.3 的白名单（`{3200,4096,5120,6144}` 及整数倍）是错的，它把云端发包节奏漏到了采集层，代价有两笔：

1. **时延**：采集层必须攒满一整块才敢喂。实测 soxr 在 48k→16k HQ 下输出按 ~490 样本成簇，攒 128 ms 相当于白加最多一个帧长的等待；改后同一段 2.5 s 采样的 `ring_fill_ms` 从 77 降到 0，多喂进 160 ms 尾巴。
2. **校验假象**：白名单拦住的只是“采集层没按帧长切”，而采集层本来就不该知道帧长；真正该拦的（服务端拒绝变长 chunk）它拦不住。放开后保留的唯一校验是偶数——半样本无法解释。

代价是把 100 ms 当 128 ms 这类帧级错误不再立刻报错，只能从 `stats` 的 `fed_bytes`/`sent_frames` 比值发现。这是有意的取舍。

**`cfg_json` 是唯一以 NUL 结尾的字符串参数**：`dispatch` 与 `feed_pcm` 都用 `(buf, len)` 显式给长度，只有 `create` 例外——它只调一次，配置通常来自配置文件，多一个长度参数收益为零。这条不对称必须在文档里明说，否则接入方会反复确认"到底要不要 `strlen`"。规则：`cfg_json` 传 `NULL` 表示全默认；传非 `NULL` 时**必须**以 NUL 结尾。

**为什么 `create` 用出参而不是返回指针**：`create` 可能因配置非法失败，需要同时给出 handle 和错误码。返回 `NULL` 无法携带原因，出参方案让 7 个符号仍然是 7 个。

**为什么 `snapshot_cb` 在 `create` 时注册**：4.0 一个 handle 一个会话，没有“运行中换回调”的需求。3.0.6 的 `set_callback` / `set_log_callback` 因此退场，把符号位让给了 `stats`。

**线程契约（违反即未定义行为）**

| 函数 | 允许调用线程 |
|---|---|
| `create` / `destroy` | 任意单一线程，但同一 handle 的 create/destroy 不得并发 |
| `dispatch` | T0 主线程 |
| `feed_pcm` | T1 工作线程 |
| `stats` | 任意线程（内部加锁） |
| `snapshot_cb` | T1 工作线程（由库调用） |

**帧长归属与聚合（P2 生效）**

`feed_pcm` 接受任意偶数字节。ASR 内部维护一个聚合缓冲：每来一块就追加，攒够 `uplink_frame_ms`（默认 128，放在 `debug` 子对象里，见 §7.4）就切一帧上行，不足一帧的残留**跨调用保留**，不清零、不丢弃。

**任务的第一块音频不聚合，来多少发多少**，否则首字会多等一个帧长。任务结束时残留按 §13.2 处置（暂定直发）。

聚合层的可测不变量：`sum(收到字节) = sum(上行字节) + tail_bytes`。任何一次调用后这条不成立，说明有块被静默吞掉。

`aggregate` 是运行时开关（默认 `true`）：置 `false` 时回到“一帧一上行”的老路径，用于 A/B 对比与现场降级。

## 4. `qwen_capture.h`：8 个符号

```c
#ifndef QWEN_CAPTURE_H
#define QWEN_CAPTURE_H

#include <stddef.h>
#include "qwen_asr.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QWEN_CAPTURE_ABI_VERSION 1

/* 运行时版本查询：宏只在编译期有效，防不住"加载了别的 .so"。 */
int  qwen_capture_abi_version(void);
typedef struct qwen_capture qwen_capture;

/* cfg_json 省略时的默认值：
 *   {"ring_ms":1024, "preroll_ms":256, "tail_ms":256, "resampler":"sw"}
 * 返回 0 / 2001 CAPTURE_UNAVAILABLE / 2002 CAPTURE_PERMISSION_DENIED。 */
int  qwen_capture_create(const char *cfg_json, qwen_capture **out);
void qwen_capture_destroy(qwen_capture *cap);

/* 绑定目标会话。必须在 begin 之前调用；换 handle 只允许在未录音时，
 * 录音中调用返回 1003（要求宿主先 end、再 bind、再 begin）。 */
int  qwen_capture_bind(qwen_capture *cap, qwen_asr *asr);

/* 按键按下：开麦、定位 pre-roll、开始喂。
 * 可早于 dispatch(start) 调用——被 1003 拒的帧留在 ring 里，不推进读指针。 */
int  qwen_capture_begin(qwen_capture *cap, const char *task);

/* 按键松开：关麦、停喂、清 ring。 */
int  qwen_capture_end(qwen_capture *cap);

/* active=1 恢复（内部先清 ring 再恢复写入）；active=0 失焦暂停写入。
 * 默认创建后即为 active=1。 */
int  qwen_capture_set_active(qwen_capture *cap, int active);

/* 诊断面，字段见 §9.3。 */
int  qwen_capture_stats(qwen_capture *cap, char *buf, size_t *len);

#ifdef __cplusplus
}
#endif
#endif
```

**`begin/end` 而不是 `attach/detach`**：这组函数控制的是麦克风开合，不是“挂到某个对象上”。`attach` 容易被理解成“把采集层接到 ASR 上”，而 `bind` 才是那件事。

**`set_active` 为什么把 suspend/resume 合成一个**：两个动作共享同一份状态，合成一个可以保证“恢复必先清 ring”这个顺序不可能被宿主写错。这是把一个易错的两步操作收成一个不变量。

**`begin` 早于 `dispatch(start)` 是合法的**：见 §5 第 7 条与 §6。

**`begin` 的 `task` 参数**（v1.2 补定义）：UTF-8、NUL 结尾、≤63 字节，只用于日志与 `stats.task`，不参与任何路由；传 `NULL` 等价于 `"default"`。它不是任务类型枚举，也不是 JSON——如果要表达"听写/指令/翻译"这类业务场景，那是 UI 的事，采集层不需要知道。

**`begin` 会钉住当时的默认源节点**（v1.14）：`begin` 内部解析 `@DEFAULT_AUDIO_SOURCE@` 的节点 id，写入 `PW_KEY_TARGET_OBJECT`，避免设备消失后 PipeWire 静默把流挪到别的源、`stream_state` 永远 `running`。钉住不等于独占：仍保留 `AUTOCONNECT` 让会话管理器完成 link。目标节点从 registry 消失时置 `target_lost`，drain 走 `cancel{reason:"capture_lost"}`。真机验证口径：销毁目标节点后 ≤3 s 内 `tasks_failed=1`、`last_error_code=1014`、`fed_bytes` 冻结、`active=0`。

**`bind` 在录音中调用返回 1003**（v1.2 定）：v1.1 原稿写"可重复绑定"，没说正在录音时怎么办。当时的草案是"内部 end → 换 → 恢复 begin"，但这条隐式路径会让宿主以为是无缝的，实际丢了 200 ms 音频加一次 pre-roll，而宿主完全不知道自己该重发 `dispatch(start)`。改成显式拒绝：宿主必须先 `end`、再 `bind`、再 `begin`。多一次调用，少一个只在重建会话时出现的丢音 bug。

**`qwen_capture_create` 的 `ring_ms` 默认 1024**（不是 v1.1 的 640）：640 ms 在 16k/mono/s16 下是 20480 B，不是 2 的幂，无法用 `& (N-1)` 寻址。取 1024 ms（16384 个 i16 样本）既满足 2 的幂，又留出 704 ms 余量覆盖宿主调度延迟。详见定稿方案 §4.1。

## 5. 跨模块契约（9 条）

采集层硬依赖这些行为，ASR 侧不得私改。

| # | 契约 | 违反后的症状 |
|---|---|---|
| 1 | `feed_pcm` 接受任意偶数字节（2–65536），0/奇数/超限返回 `1002` | 返回 `1002` 说明实现仍在按旧白名单校验，或采集层传出半样本 |
| 2 | `state=starting` 时接受 `feed_pcm`，第一帧触发建链 | 首帧被拒，pre-roll 白排 |
| 3 | `state=idle` 时 `feed_pcm` 返回 `1003` | 采集层会以为喂成功，实际全丢 |
| 4 | 快照 `state` 是采集层判断读指针的唯一依据 | 读指针与状态脱节，`idle` 期继续排空 |
| 5 | `cancel` 之后立即拒绝 `feed_pcm` | 取消后半句仍被上行，产生计费与脏文本 |
| 6 | `feed_pcm` 可从单一线程反复调用，同一 handle 必须串行 | 并发喂帧导致帧序错乱 |
| 7 | **`feed_pcm` 返回非 0 时，ASR 侧不得消费该段数据** | 采集层若推进了读指针，pre-roll 就永久丢了 |
| 8 | **`state=starting` 不参与 `idle_timeout` 计时** | 先建任务后开麦时，空等几十毫秒会被误判超时 |
| 9 | **`state=finishing` 之后到达的帧直接拒收，且不影响已攒 tail** | 先 stop 后关麦会把松手后的音频灌进 tail |

第 7 条是这几轮讨论的核心结论：读指针只在 `feed_pcm` 返回 0 时推进。ASR 侧要保证“返回非 0 时确实没吃这段数据”——v1.17 的实现方式是：整批走一条命令，`1004` 时整批拒绝，并把聚合器 `pending/first_direct/received/sent` 回滚到调用前。

**第 3 条的双重含义，采集层必须区分**：

| 时机 | `1003` 的含义 | 采集层动作 |
|---|---|---|
| 首次成功喂帧**之前** | 任务还没 start，正常等待 | 不关麦，继续重试 |
| 首次成功喂帧**之后** | 任务已结束（stop / 超时 / 租约到期） | 立即关麦、清 ring |

采集层内部要有 `has_fed_successfully` 标志。缺了它，先开麦的路径会在第一帧就被自己的止损逻辑掐死——只在“按键极快、dispatch 还没处理完就已经喂了第一帧”时出现，非常难查。

## 6. 三条调用时序

**正常路径**

```
T0: dispatch({"op":"start","task":"t7","cfg":{...}})   → 0，state 变 starting
T0: capture_begin(cap, "t7")                           → 开麦、定位 pre-roll、开始喂
T1: feed_pcm × N                                       （128ms 节拍或聚合块）
T1: snapshot_seq=2 streaming → 回调 → T0 渲染
T0: capture_end(cap)                                   → 关麦、r = w
T0: dispatch({"op":"stop","task":"t7"})                → state 变 finishing → idle
T1: snapshot idle ended_seq=1 → T0 提交文本
```

`dispatch(start)` 与 `capture_begin`、`capture_end` 与 `dispatch(stop)` 的先后**任意**都等价，见 §5 第 7/8/9 条。宿主按“先命令后采集”或反过来都不会出错。

**失焦**

```
T0: capture_set_active(cap, 0)     → RT callback 停
... 200 ms 后（若仍未回焦）
T0: capture_set_active(cap, 1)     → 先清 ring，再恢复写入
```

失焦期间若任务仍在跑，租约照常续（UI 进程活着），`feed_pcm` 停 → 若超过 `idle_timeout_ms×2` 则 ASR 侧判定超时。这是既有行为，不因采集层变化。

**租约软/硬两阶段**

```
（T0 停止续约 3 s）  软到期
T1: lease_suspect=1，warn，仍接受 feed_pcm；不改状态、不推错误快照

（3–4.5 s）          观察窗
T1: 若 lease 恢复 → suspect=0，late_count+1，当前句继续
T1: 若一直没恢复 → 4.5 s 硬到期

（4.5 s）            硬到期
T1: flush 残尾 → FinishTask{tail} → state=finishing → 拒绝新 feed_pcm
T1: snapshot{state:finishing, last_error:{code:1012}}
T1: 等 task-finished ≤1.5 s → Reset → state=idle, finish(false)
```

硬到期后的 `feed_pcm` 可能返回 `1012`（调用自己触发）或 `1003`（看门狗已先推进到 `finishing`/`idle`）。UI 以快照 `last_error.code=1012` 判型；采集层对两者都止损关麦（见 §8.3），止血延迟约一个喂帧周期。

库内 `lease-watchdog` 每 250 ms 读一次原子量，宿主完全不调用库时也能在 4.5 s 触发收尾；`Reset` 仍由会话线程消费，因此它不覆盖会话线程死锁。

## 7. 配置校验规则

### 7.1 三层优先级

```
任务级 dispatch(start).cfg  →  会话级 create.cfg  →  编译期默认
        （最高）                                        （最低）
```

`start.cfg` 是**增量合并**，只覆盖它给出的键，其它字段保持会话级的值。如果按“整体替换”实现，某个任务只写了 `language`，就会把 `uplink_frame_ms`、`endpoint` 全部打回默认——这类 bug 表现为“某些任务莫名变慢”，且只在特定调用路径下出现。

### 7.2 五条拒绝条件

| 情况 | 行为 |
|---|---|
| 键存在、值合法 | 用该值 |
| 键不存在 | 按优先级链回落 |
| 值不在允许集合 / 类型错 / 越界 | `1002`，不启动，状态留在 `idle` |
| 出现未知键 | `1002`（防拼写错误被静默忽略） |
| `starting` 之后带 `sample_rate` / `uplink_frame_ms` / `aggregate` | `1003`（帧长相关字段冻结） |

**非法值不做静默降级。** 反例推演：宿主写了 `"uplink_frame_ms":120`，被静默改成 128。宿主自己按 120 去算延迟预算、去算 `sent_frames` 的期望值，而库里按 128 发包——两边对不上 6.7 %，且**没有任何一处报错指向真正原因**。v1.3 版本这里还能靠白名单兜一层（3840 B 会被 1002 拒），v1.4 放开为任意偶数字节后这层兜底不存在了，所以配置校验必须在这一层做严。

**失败不能改状态。** 返回 `1002` 时状态必须仍在 `idle`，聚合缓冲、ring 读指针一律不动。如果实现成“先切状态再校验”，失败后会留下一个 `starting` 的半死状态，等第一帧来触发建链，然后连不上。

**错误消息必须带键名和合法集合**：

```json
{"code":1002,"msg":"cfg.uplink_frame_ms=120 not in {100,128,160,192}"}
```

### 7.3 必需字段

`model`、`endpoint`、`api_key` 没有合理默认值，缺了就在 `create` 阶段返回 `1002`。不要拖到 `start`——`create` 失败时宿主还没开始按键，用户什么都感知不到。

### 7.4 `debug` 子对象

以下参数不影响契约，但调试时需要改，统一放 `debug`：

```json
{"debug":{"uplink_frame_ms":128, "aggregate":true, "worker_threads":2}}
```

标注为非契约：将来可以删、可以改语义，不视为破坏兼容。

**实现现状**：`worker_threads` 这个键目前**不被读取**，`runtime.rs` 用 `new_multi_thread()` 默认核数；`uplink_frame_ms` 生效（非法值回落 128）；`aggregate` 生效。

## 8. 采集层实现要点

### 8.1 ring：单调计数器 + 2 的幂

```c
struct ring {
    _Alignas(64) uint64_t w;             /* 生产者独占：RT 线程 */
    char _pad1[56];
    _Alignas(64) uint64_t r;             /* 消费者独占；唯一例外见"溢出" */
    char _pad2[56];
    _Alignas(64) int16_t  buf[16384];    /* 16384 样本 = 32768 B = 1024 ms @ 16k/mono/S16 */
};
```

- `w` 只增，由 PipeWire 5.33 ms 回调推进；`r` 只增，由 §8.2 的四个事件推进。
- **单位是样本，不是字节。** 索引 = `counter & 16383`，少一次 `/2`；写指针按样本走，缓冲区按 `i16` 索引。之前文档写"16384 B = 640 ms"是算错的（16384 B 只有 512 ms）。
- 差值 `w - r` 直接就是未读样本数，不需要判空满。
- `w` 与 `r` 必须在不同 cache line。否则 RT 线程每次更新 `w` 都会让 drain 线程那侧失效，表现为偶发几十微秒尖峰。

**溢出时谁推进 `r`**（实现时定下的，必须写进代码注释）：维持不变量 `w - r <= 16384` 的责任落在**生产者**——当 `w_new - r > cap` 时，生产者用 CAS 把 `r` 单向推到 `w_new - cap`，绝不后退。这是"生产者唯一一次碰 `r`" 的例外；正常路径 `r` 完全由消费者掌管。不这么做的话，消费者下一次 `peek` 会读到已被覆盖的旧数据，而 `available()` 还报着超过容量的数字。

**`dropped_bytes` 怎么算**（这里踩过一次坑）：不能写成 `n - available`。生产追上消费时（`n=256, cap=16384, r=0, w=16384`），那个式子算出 0，恰好把真实的 256 个丢音藏起来。正确算法分成两类相加（实现按样本算，对外报字节时 ×2）：

```
covered_old   = min( max(0, w + n - cap - r_before), w - r_before )   /* 覆盖掉的未消费旧样本 */
self_overflow = max(0, n - cap)                                        /* 单次写入自身超容量 */
dropped       = covered_old + self_overflow
```

`r_before` 必须是**推进前**的值。用推进后的 `r` 算，`covered_old` 恒为 0。

### 8.2 读指针的四个事件

| 事件 | 动作 |
|---|---|
| `capture_begin` | `target = (w > 256ms) ? w - 256ms : 0; if (target > r) r = target;` |
| `feed_pcm` 返回 0 | `r += n` |
| `feed_pcm` 返回非 0 | 不动，退避 5–10 ms 后重试同一段 |
| `capture_end` | `r = w` |

`if (target > r)` 是“不倒退”的保护：ring 里有上一轮残留时，直接赋值会把已消费区重新读一遍，症状是“偶尔重复上一句结尾”。

`w > 256ms` 的判断防下溢：`uint64` 相减得到负数会变成一个巨大的数，直接越界。

**drain 循环**：

```
n = ring_peek(ring, buf, 2048);         // 只读内存，r 不变（2048 样本 = 128 ms）
if (n == 0) { wait(5ms); continue; }     // ring 空
rc = qwen_asr_feed_pcm(h, buf, n);
if (rc == 0) ring_commit(ring, n);       // 只有这里 r 才动
else         wait(5ms);                  // 失败：不推进，稍后重试同一段
```

`peek` 不消费，所以失败时不需要“回退指针”——根本没前进过。这比“先取走再看结果、失败回滚”稳，后者容易写出 off-by-one。

### 8.3 从错误码自我止损

采集层必须在每次 `feed_pcm` 失败时检查返回码：

| 返回码 | 含义 | 动作 |
|---|---|---|
| `1003`（已成功喂过帧） | 任务已结束 | 关麦、`r = w`、置 stopped |
| `1012` | 租约到期，ASR 已自毁 | 关麦、`r = w` |
| `1014` | 采集侧异常（设备丢失） | 关麦、上报 |

这是 UI 崩溃场景的保底：UI 死 → 没人续租 → 3 s 后 ASR 自毁 → 采集层下一个喂帧周期拿到 `1003`/`1012` → 关麦。止血延迟约 128 ms（一个喂帧周期），全程不需要 ASR 知道采集层存在。

### 8.4 `begin` 超时保护

`capture_begin` 之后超过 `ring_ms`（默认 1024 ms）仍未收到任何成功的 `feed_pcm` → 自动关麦、置 stopped，日志 `WARN begin without successful feed in 1024ms`。

兜住两种：UI 漏发 `dispatch(start)`；UI 卡在 `begin` 和 `start` 之间。没有这条，ring 会绕一圈把 pre-roll 冲掉，最后表现成“pre-roll 有时候是空的”。

### 8.5 设备与格式

- **当前设备消失**：任务进行中 → `1014`；`idle` → 静默重连到默认设备。
- **出现新设备但当前设备还在**：不动。蓝牙耳机突然连上不应该抢走正在用的麦。
- **输出契约**：对 ASR 交出的永远是 16 kHz / mono / S16_LE，不管转换是谁做的。

### 8.6 已落地的代码（2026-12，step 1–2）

```
src/qwen-capture/
├── Cargo.toml                  # 4.0.0，cdylib + staticlib + rlib，唯一依赖 serde_json
├── include/qwen_capture.h      # 8 符号，冻结
├── src/lib.rs                  # 8 个 extern "C" + Cfg 严格校验 + Capture 状态机
├── src/ring.rs                 # 定容环：w/r 单调计数器 + peek/commit + seek_preroll
└── tests/
    ├── fake_source.rs          # 伪造源：帧守恒、pre-roll、焦点切换、溢出
    ├── abi_smoke.c             # C 侧 ABI 冒烟
    ├── header_smoke.c          # 14 符号引用，仅语法检查
    └── symbol_probe.c          # 空实现，验导出符号面
```

当前构建的**诚实状态**：PipeWire 后端未接，`qwen_capture_begin` 一律返回 `2001`
（`CAPTURE_UNAVAILABLE`），而不是假装成功再让宿主在"没声音也不报错"里查。
`lib.rs` 里 `begin_impl` 留了 `TODO(step 3)`。

`cargo build --release` 产物与符号面：

```bash
export PATH=/home/yuewanghai/.cargo/bin:$PATH RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu
cd src/qwen-capture && cargo build --release
nm -D --defined-only target/release/libqwen_capture.so | grep -c ' T qwen_capture_'   # 必须 8
```

注意 `staticlib` 产物 `libqwen_capture.a` 约 21 MB（静态链接了 Rust std）。若宿主只需要 `.so`，
分发时不必带 `.a`；确实要给静态链接宿主时再单独裁剪。

## 9. 错误传播与日志

### 9.1 三个通道，别混

| 通道 | 载体 | 用途 |
|---|---|---|
| 同步返回码 | `dispatch` / `create` / `feed_pcm` 返回值 | 命令级错误，当场可知 |
| 快照 `last_error` | `snapshot.last_error{code,msg,at_seq}` | 任务级失败，异步 |
| 采集层返回码 | `qwen_capture_*` 返回值（2001/2002） | 设备与权限问题 |

`feed_pcm` 的 `1003`（状态不允许）属于第一类，采集层看到它应当暂停喂，而不是无脑重试。

### 9.2 日志级别

| level | 含义 | 生产环境 |
|---|---|---|
| 0 | ERROR | 必开 |
| 1 | WARN | 必开 |
| 2 | INFO | 默认开 |
| 3 | DEBUG | 默认关 |

日志必须带 `task` 与 `seq`（若适用），否则跨端排查时对不上。禁止在日志里输出 API key、完整 endpoint 凭证、音频内容。

### 9.3 统计字段

`qwen_asr_stats`：

```json
{"lag_ms":42,"sent_frames":312,"fed_frames":312,"dropped_frames":0,
 "in_ring_frames":0,"rtt_ms":38,"preroll_frames":2,
 "queue_dropped":0,"tasks_done":1,"tasks_failed":0}
```

`lag_frames` 改成 `lag_ms`：帧长不再固定后，按帧数算的真实时长会失真。

`qwen_capture_stats`：

```json
{"ring_fill_ms":0,"preroll_ms":256,"fed_bytes":66550,"rejected_bytes":0,
 "dropped_bytes":19200,"xruns":0,"active":1,"stream_state":"running",
 "neg_rate":48000,"neg_channels":1,"resampler":"sw","task":"probe","last_error":"",
 "diag":{"rc_err":0,"zero_out":324,"clipped":0,"cb":467,"frames_in":119552,"frames_max":256}}
```

采集层口径说明（v1.4 起，取代 v1.3 的帧口径）：

| 字段 | 含义 |
|---|---|
| `ring_fill_ms` | ring 当前未读时长（`w - r` 换算） |
| `preroll_ms` | `begin` 时实际排空的 pre-roll 时长，不足 256 ms 时如实报小值 |
| `fed_bytes` | `feed_pcm` 返回 0 承认的字节数 |
| `rejected_bytes` | 被拒（1002/1003/1004）的字节数 |
| `dropped_bytes` | ring 溢出 + `end` 清空丢掉的字节数 |
| `xruns` | **只统计真失败**（soxr 返回错误）。`diag.zero_out` 是 soxr 本次没吐样本的正常现象，不计入 |
| `neg_rate` / `neg_channels` | 设备侧协商结果，不是输出侧 |
| `diag` | 诊断字段，不进契约，可缺席也可增减 |

`diag.zero_out` 的来历值得记一笔：48k→16k HQ 下 soxr 每 5–6 次回调才吐一批 ~490 样本（滤波器长度决定，与块长无关；LQ 则逐次吐 85 个）。第一次接真机看到 324 次“零输出”以为是错误，其实这是 HQ 的正常节律——所以它进 `diag` 不进 `xruns`。

**`neg_rate` 报的是设备侧协商结果，不是输出侧。** v1.1 的示例是 `16000 + "pw"`，只有 `pw` 路径才自洽；换成默认的 `sw` 后，我们跟设备要的是 48000、自己在回调里降到 16000，此字段应为 48000。调试时想看的是"设备到底给了我什么"——如果它其实只有 44100 而我们按 48000 算，混叠会立刻暴露。示例已改成 sw 的真实取值，两种路径各给一行。

`xruns` 与 `dropped_bytes` 任一非零就要查 RT 线程里是不是做了不该做的事（分配、锁、重采样）。

**两个 `stats` 函数的 `buf == NULL` 语义**：返回 0，不写字节，只把 `*len` 回填为完整所需长度。宿主可以"先探长度、再分配、再取"，不必猜。`len == NULL` 才返回 1001。这条对 `qwen_asr_stats` 与 `qwen_capture_stats` 一致。

## 10. 格式转换：结论与复现

定稿方案 §13.1 的待决项**已决**：默认 `sw`（vendored soxr，`SOXR_HQ`）。完整数据见《重采样基准测试报告》。本节保留"怎么测"的可复现路径，以及结论落地后的实现约束。

### 10.1 结论

| 项 | soxr HQ | PipeWire（`resample.quality=4`） |
|---|---|---|
| THD（1 kHz，幅度 0.5） | 0.0023 %（−92.6 dBc） | 0.0080 %（−82.0 dBc） |
| 9 kHz 输入的 7 kHz 镜像 | 零 | 零 |
| 14 kHz 输入的 2 kHz 镜像 | 零 | 零 |
| CPU（45 s 音频） | 5.09 ms / 0.011 % 单核 | 298.9 ms / 0.66 % 单核 |
| RTF | 0.000113 | 0.00664 |

质量打平、性能差 59 倍但都可忽略。**取 `sw` 的理由不是性能，是确定性**：

1. `pw` 的质量取决于系统级 `resample.quality`（`pw-dump` 里 `default: 4`，范围 `0–14`），该值在 `~/.config/pipewire/` 可被改，PipeWire 升级也可能改变映射。
2. 转换发生在 `pipewire-pulse` 进程内——本次测试中 `pw-top` 全程**未出现 `audioresample` 节点**，48k sink 与 16k stream 直连。这条路径我们观测不到、单测不了、无法按任务设参。
3. `resample.prefill` 默认 `true`，启动预填静音抹平瞬态，这段静默直接计入首帧延迟。

### 10.2 复现路径

```bash
# A 组：soxr
cd tools/resample_bench && sh build.sh
./../../../../../tmp/rbench/bench_soxr 4 out.raw src48.raw

# B 组：必须真实 ALSA 设备，禁用 module-null-sink
export XDG_RUNTIME_DIR=/run/user/1000
pactl set-default-sink <真实 sink>
parec --device=@DEFAULT_MONITOR@ --rate=16000 --channels=1 --format=s16le --raw > out.raw &
pacat --playback --rate=48000 --channels=1 --format=s16le --raw src48.raw
```

**陷阱（写进流程，避免复用旧脚本时踩）**：`pactl load-module module-null-sink` 建出来的虚拟 sink 没有硬件时钟，`pw-top` 显示 `QUANT=0 RATE=0`，靠 Freewheel 驱动一次吞 32000 样本。该模式测出的 CPU 偏小、时间轴不真实、首帧延迟完全失真。**任何重采样基准必须挂在真实 ALSA 设备上。**

激励信号三分段设计（1 kHz 测 THD / 9 kHz 测 7k 镜像 / 14 kHz 测 2k 镜像 + 单样本冲激测对齐）保留在 `tools/resample_bench/analyze.py`，可直接复用。

### 10.3 实现约束（结论落地）

```c
int negotiate_format(struct stream_fmt *fmt, const struct capture_cfg *cfg);
```

返回一组 `SPA_PARAM_*`。默认走 `sw`：`Rate = 48000` 从 PipeWire 拿原始数据，在 process 回调后接 soxr 抽取，输出 16 kHz。`cfg->format_convert == "pw"` 时 `Rate = 16000`，直接让 `pipewire-pulse` 转。

**`16000` 这个常量不得出现在 `pw_stream_connect` 的调用点**，否则将来切换要翻遍调用链。

`soxr` 已 vendored 在 `third_party/soxr`，采集层直接链静态库，无需新增外部依赖；`DT_NEEDED` 里仍然不得出现 `libpipewire` 以外的意外项（见 §1）。

性能参考（实测，非估算）：`SOXR_HQ` 每 quantum（256 样本）约 **0.58 µs 均值 / 3.64 µs p99 / 7.36 µs 最大**，占 5.33 ms 预算的 0.14 %（p99）。`SOXR_VHQ` 的 p99 升到 35.21 µs，质量却测不出差异，**不要用 VHQ 作默认**。

非整数比（44.1k → 16k）走 soxr 的通用多相路径，成本高于 3:1 整数抽取但仍远低于 quantum 预算。本档已补测 CPU 与比例：`in=432000 → out=156735`（比例正确），`wall_us=2260.7`、`rtf_local=0.000231`，每输入样本 **5.23 ns vs 48k 的 2.36 ns，约 2.2 倍**；质量未测（激励按 48k 生成，按 44.1k 解释会整体降调 0.919 倍，Goertzel 频率对不上），要测质量需要按 44.1k 重新生成激励。

### 10.4 soxr 的输出节律（v1.4 新增，实测）

接真机后第一次看到 `diag.zero_out=324`，以为是故障，拆开计数后发现是 HQ 滤波器的固有节律：**输出不是每次回调都给，而是攒够一批一起吐**。隔离实验（绕开 PipeWire，直接喂 256 样本块，500 次）：

| 质量 | 每次吐出的样本数 | 出现节律 |
|---|---|---|
| `HQ`(4) | 489–490 | 每 5–6 次回调吐一批 |
| `MQ`(2) | 525–526 | 每 6–7 次 |
| (1) | 300 | 每 3.6 次 |
| `LQ`(0) | 85–86 | **每次回调都吐** |

换块长（64 / 160 / 256 / 480 / 960 / 1600）结果不变——**成簇粒度与输入块大小无关，只由质量档位决定**。HQ 的 490 样本 ≈ 30.6 ms（16 kHz 域），这就是 HQ 给采集链带来的固有抖动粒度。

由此得出两条落地规则：

1. **不要为了让输出变整齐而攒整块**：攒到 128 ms 只会把 30.6 ms 的抖动变成 128 ms 的固定等待，实测 `ring_fill_ms` 从 0 涨到 77，尾部还少喂 160 ms。
2. **不要把 `zero_out` 计成错误**：它进 `diag`，不进 `xruns`。真正的错误只有 `qasr_soxr_process` 返回非 0（`soxr_error_t` 非空），实测 2.5 s 内为 0 次。

如果将来要求更细的输出粒度（比如做逐帧 AEC 对齐），可降到 `LQ`，代价是 THD 从 −92.6 dBc 掉到未知档位——这一条没测，不做承诺。

## 11. 编码约定

| 约定 | 内容 |
|---|---|
| JSON 序列化 | 手写生成，不引入 serde 到 cdylib（二进制体积 + 启动时间）；解析用 `serde_json` 但限制递归深度 |
| `seq` 分配 | 只在快照组装的单一函数里 `fetch_add`，其它任何地方不得改 |
| 锁顺序 | 会话锁 → 文本缓冲锁，反向持有即死锁；快照组装只拿前者 |
| 时间 | 一律 `CLOCK_MONOTONIC`；墙钟只用于日志时间戳 |
| 错误码 | 只用附录 C 表内编号，不新增临时码 |
| 文本截断 | 按 UTF-8 字符边界，禁止切半个汉字；截断即置 `truncated=true` |
| 内存 | 库不返回需要宿主释放的堆指针（`snapshot` 除外，且要求当场拷贝） |
| RT 线程 | 只允许 memcpy 进 ring；不许分配、加锁、重采样、日志 |

## 12. 里程碑与验收

### 12.1 每个阶段都要跑的三条命令

```bash
# 0. 构建 4.0：必须独立 target 目录 + feature，否则覆盖 3.0.6 的 .so
cd src/qwen-asr-core
CARGO_TARGET_DIR=target/abi4 cargo build --release --features abi-v4
ln -sf libqwen_asr.so target/abi4/release/libqwen_asr.so.4

# 1. ABI 符号数必须是 7
nm -D --defined-only target/abi4/release/libqwen_asr.so.4 | grep -c ' T qwen_asr_'

# 2. 不得链接 PipeWire（输出必须为 0）
ldd target/abi4/release/libqwen_asr.so.4 | grep -c pipewire

# 3. 行为等价（3.0.6 的 82 项）
cd src/qwen-asr-core && ./tools/ci.sh

# 4. 采集层符号数必须是 8，且必须链 PipeWire（与上面 ASR 那条正好相反）
cd src/qwen-capture && cargo build --release
nm -D --defined-only target/release/libqwen_capture.so | grep -c ' T qwen_capture_'

# 5. 采集层单测 + C 侧 ABI 冒烟
cargo test
gcc -std=c11 -Wall -Wextra tests/abi_smoke.c -I include -I ../qwen-asr-core/include \
    -L target/release -lqwen_capture -o /tmp/cap_smoke
LD_LIBRARY_PATH=target/release /tmp/cap_smoke
```

### 12.2 阶段门禁

| 阶段 | 交付 | 门禁 |
|---|---|---|
| **P1 契约层** | 7 符号上线；`dispatch` / `snapshot` 可用；**旧符号不转发，与 `abi-v4` feature 互斥编译**（同名 `extern "C"` 无法共存，因此 `.so.3` 只能由不带该 feature 的构建产出）；`feed_pcm` 三参数、偶数校验（帧长仍只由 ASR 侧 `uplink_frame_ms` 决定） | 三条命令全过；schema 单测；`create` 出参语义用例；`abi4_smoke` 24 项 |
| **P2 数据面** | ring 迁到采集层；**帧长归 ASR**（聚合 + 首帧直发 + `aggregate` 开关）；`feed_pcm` 放开为任意偶数字节 | 字节守恒恒等；聚合前后 A/B 数据；首字 p50 ≤ 410 ms |
| **P3 三层锁** | 租约、墙钟、松开下沉、错误码止损 | 四个注入用例全过（定稿方案 §11） |
| **P4 清理** | 删旧符号、删 `struct_size`、出包 | `verify.sh` 通过；`.so.3` 保留作回滚 |

**P1 刻意不改数据面行为**：聚合是新代码路径，混在“ABI 收敛”里，一旦首字变了，分不清是 ABI 改动带的还是聚合带的。所以 P1 只动签名，P2 才动行为。

### 12.3 采集层单测（不依赖真麦克风）

用假 callback 直接驱动 ring，任何 CI 机器都能跑。

已落地（`src/qwen-capture/tests/`，`cargo test` 18 项全绿）：

| 用例 | 位置 | 状态 |
|---|---|---|
| `write_then_read_roundtrip` | `ring.rs` | ✅ |
| `peek_does_not_advance_without_commit` | `ring.rs` | ✅ 喂帧失败三次，读到同一段 |
| `overflow_drops_oldest_and_counts` | `ring.rs` | ✅ 丢最旧且计数准确 |
| `write_larger_than_capacity_keeps_tail` | `ring.rs` | ✅ 单次写入超容量只留尾部 |
| `preroll_cold_start_gives_what_it_has` | `ring.rs` | ✅ 不足 256 ms 按实际长度 |
| `preroll_exact_256ms` | `ring.rs` | ✅ |
| `preroll_never_moves_backward` | `ring.rs` | ✅ 只前不退 |
| `preroll_clamped_by_capacity` | `ring.rs` | ✅ preroll > 容量时夹到 `w-cap` |
| `wrap_around_preserves_order` | `ring.rs` | ✅ 50 圈绕回，顺序不变 |
| `peek_across_boundary_splits_correctly` | `ring.rs` | ✅ 跨 `mod N` 边界分两段拷 |
| `counters_on_separate_cache_lines` | `ring.rs` | ✅ `align_of == 64` 且距离 ≥64 |
| `frame_conservation_with_rejections` | `fake_source.rs` | ✅ 563 quantum、前 20 个喂帧全被 1003 拒 |
| `preroll_cold_and_warm` | `fake_source.rs` | ✅ |
| `inactive_drops_instead_of_buffering` | `fake_source.rs` | ✅ `active=0` 直接丢，恢复先清 ring |
| `overflow_never_loses_more_than_capacity` | `fake_source.rs` | ✅ 丢弃数 = 写入 − 留存 |
| `dropped_bytes_uses_sixteen_k_bytes_not_samples` | `fake_source.rs` | ✅ 门控关时按字节记账（1600 样本 → 3200 B） |
| `dropped_bytes_on_ring_overflow_is_bytes` | `fake_source.rs` | ✅ 溢出只记超出部分，且 ×2 为字节 |
| `abi_smoke`（C 程序） | `tests/abi_smoke.c` | ✅ 8 符号全调、ABI 版本自检、非法配置 1002、未绑 1003、无后端 2001、stats 探长度 |

尚未覆盖（要等 PipeWire 后端或 ASR 侧实现）：

| 用例 | 卡在哪 |
|---|---|
| `begin_before_start`（端到端） | 需要真 ASR 的 `feed_pcm` 返回 1003 |
| `resume_clears_ring`（端到端） | 同上 |
| `end_without_stop` | 同上 |
| `begin_timeout` | 超时监控在后端线程里，`begin` 目前不启动任何线程 |

### 12.4 模拟回归矩阵（mock 云端，无网络无密钥）

宿主侧替身（C++ 程序）直接 `dlopen` `libqwen_asr.so.4`，每条用例单独起一个 `tools/proto_probe/mock_ws.py`，互不污染：

```bash
bash tools/simtest/run_matrix.sh
# 单条：QASR_TEST_ENDPOINT=ws://127.0.0.1:<port> /tmp/sim_matrix lease
```

| 用例 | 注入的故障 | 断言 |
|---|---|---|
| `normal` | — | start→8 帧→stop→idle；`fed_frames=8`、`tasks_done=1`、无错误码、快照 ≤ 2048 B |
| `authreject` | `task.cfg` 带 `api_key`/`endpoint` | 返回 1002、日志含 `"field":"api_key"`、仍 idle |
| `lease` | 停发 `lease` 900 ms（TTL 500 ms） | `feed` 返回 1012、快照 `last_error.code=1012` |
| `nofinish` | mock 不回 `task-finished` | 1.5 s 宽限后返回 1009、快照记 1009 |
| `loop` | 连续 20 次任务 | `seq` 单调、快照峰值 ≤ 2048 B、`tasks_done=20` |
| `sync` | 两线程持续 `sync` + 主线程喂帧 | 宿主回调零并发、`seq` 单调 |

这轮矩阵顺带抓出一个真 bug：`post4` 的入队门用 `raw_states` 快照判定，`start` 刚落队、会话还没消费时 `feed`/`stop` 会被误判 1003。已改为只信 ABI 本地态 + 会话 `feed` 内部状态机（命令 FIFO 保证先后）。

### 12.5 真机联动探针（`tools/dev_probe/`）

比 `e2e_device.c` 更接近真实宿主：会按 UI 的顺序调用、每秒续租、每秒打两份 stats、把快照落 JSONL，并在同目录存一份 48 k wav 供查增益。

```bash
# mock 云端（不烧额度，验证采集↔ASR 联动与门控）
bash tools/dev_probe/run_real.sh 8 mock

# 真云端（需要 QWEN_ASR_API_KEY，脚本自动从 demo/run.sh 取）
bash tools/dev_probe/run_real.sh 15 cloud
```

2026-12-06 实测（DM30，默认源 `echo-cancel-source`，用户口述《木兰辞》约 25 s）：

| 指标 | 实测 |
|---|---|
| 快照 | streaming → finishing → idle，`failed=0` |
| `fed_bytes` / `dropped_bytes` / `xruns` | 768 254 / 0 / 0 |
| `sent_frames` | 188（`intermediate_result_enabled=false` 那次） |
| 识别文本 | `committed_tail[5]` = “唧唧复唧唧，木兰当户织……卷卷有爷名”，`committed_total` 前三条空句已被过滤 |
| wav | 25.9 s、48 kHz、RMS 332、peak 4854 |

结论：真机 + 真云端这条链第一次完整出字；`idle_timeout` 的旧规则是这次实测抓出的唯一阻断性问题。

**延迟基线（v1.15，14 次真机 + 真云端，分三组；绝对时钟对齐）**

| 组 | n（有效） | 首字 P50 / P95 | 末字 P50 / P95 | 本地 RTF 最大 |
|---|---|---|---|---|
| 短句（5 s，答“一二三/短诗”） | 6/8 | **405 / 645 ms** | 430 / 593 ms | 1.7% |
| 长段（13 s，连续口述） | 3/3 | 592 / 1 379 ms | 478 / 504 ms | 1.4% |
| 带停顿（10 s，说—停 2 s—说） | 3/3 | 281 / 495 ms | 154 / 191 ms | 1.5% |

**口径**：首字 = 首个非空 `composing` 的绝对时刻 − wav 中首个持续 4 个 10 ms 窗 RMS>200 的语音起点；两者用宿主 `[t0] epoch_ms` 与 `pw-record` 文件时长对齐（实测偏差 −32…+4 ms）。末字 = 采集 `stop` 调用 → `state=idle` 且 final 已进 `committed_tail`。RTF = 进程 `user+sys` / 墙钟，不含云端。

**两点必须注意**：

- 长段 P95 1 379 ms 来自一次“先沉默 1.7 s 再开口”的样本，不是云端变慢；排除后长段首字 319–592 ms。短句里也有一次用户先轻声应答“对”导致起点判早、样本作废（8 条里 2 条无效：1 条全程未说话 RMS≈34，1 条首词太轻）。
- `dropped_bytes/xruns/lag_ms` 在全部 14 次中恒为 0；128 ms 帧下行稳定。

首字门槛建议按**有效语音样本 P95 ≤ 650 ms** 定，而不是把用户迟疑算进链路；离群样本单独记事件。

复测（v1.11，`intermediate_result_enabled=true`，14 s）：`composing` 从“唧唧复唧唧木兰当户织…”逐帧增长到“…昨夜见军帖”，断句后落 `committed_tail`，`failed=0`。partial 链路确认可用。

### 12.6 性能门槛

| 指标 | 3.0.6 | 4.0 目标 |
|---|---|---|
| 首字 p50 | 397.1 ms | ≤ 410 ms |
| `RTF(local)` | 0.00035–0.00039 | ≤ 0.0005 |
| 单帧 `feed` p99 | 96.9–115.0 µs | ≤ 120 µs |

### 12.5 ASR 侧单测与协议实测（已落地）

**聚合层 `src/qwen-asr-core/src/agg.rs`（9 项，`cargo test` 全绿）**

| 用例 | 验什么 |
|---|---|
| `frame_bytes_arithmetic` | `ms*32`；100→3200、128→4096、160→5120、192→6144。曾把公式写成 `ms*16*2/1000`，整数除法把 100 ms 算成 3 字节，此用例即挡这个 |
| `allowed_set` | `{100,128,160,192}` 之外拒绝 |
| `push_partial_no_take` | 不足一帧不出块 |
| `push_exact_take` | 恰好一帧出块，残余为 0 |
| `push_two_frames` | 一次推两帧的量，出两块 |
| `take_tail_partial` | 残尾按实际字节返回 |
| `reset_drops_backlog` | 新任务清空，不把上句尾巴混进下句 |
| `queued_ms` | 排队毫秒数换算 |
| `drop_tail_counts` | 丢弃尾巴时计数准确 |

**`tests/abi4_smoke.c`（24 项断言，`gcc -std=gnu11`）**

覆盖：`version=="4.0.0"`、`abi_version==4`、`create` 空 cfg 成功 / 非法 cfg 1002 / `cfg_json` NUL 结尾、`start`→`stop`→`cancel` 状态机、非录音态 `feed_pcm` 1003、奇数与 >65536 字节 1002、**4800 字节（150 ms）非整帧块被接受**、940 字节零散块被接受、`stats` 探长度只回填不写、租约到期 1012 且**快照必须推 `state=idle` + `last_error`**、`destroy` 后调用 1001。

> 那个"看门狗杀任务必须补快照"是被冒烟逮出来的：第一版只返回 1012、状态在锁里改成 idle 却不推快照，宿主 UI 会一直显示"录音中"。

**协议实测 `tools/proto_probe/proto_probe.py`（结论已回填定稿方案 §13.2）**

```bash
K=$(sed -n 's/.*QWEN_ASR_API_KEY="\([^"]*\)".*/\1/p' demo/run.sh | head -1)
QWEN_ASR_API_KEY="$K" python3 tools/proto_probe/proto_probe.py --seconds 5
# 单组：--single --chunk-ms 61 --body-ms 4800 --tail-ms 200
```

| 组 | 上行 | 文本 |
|---|---|---|
| A | 100 ms 整块，无尾 | …新版本的上线。 |
| B | 61 ms 块 + 59 ms 残尾 | 与 A 逐字一致 |
| D | 4800 ms 正文 + 200 ms 尾 | …新版本的上线。 |
| E | 4800 ms 正文，丢尾 | …新版本的上。 |

两条都成立：变长块被接受（B≡A），残尾真实进识别（D 有"线"、E 没有）。所以上行侧不做任何攒块，首帧到末帧一律"有多少发多少"。

### 12.6 端到端怎么跑

三条命令，覆盖从"不联网"到"真麦克风"：

```bash
# 1. mock WS + C 冒烟（无网络、无密钥，验 ABI/状态机/租约/sync）
tools/proto_probe/run_smoke.sh

# 2. 文件喂真云端（验线协议 + 会话层 + 快照组装）
K=$(sed -n 's/.*QWEN_ASR_API_KEY="\([^"]*\)".*/\1/p' demo/run.sh | head -1)
gcc -std=gnu11 -O2 -I src/qwen-asr-core/include \
    src/qwen-asr-core/tests/e2e_cloud.c \
    -L src/qwen-asr-core/target/abi4/release -lqwen_asr -o /tmp/e2e_cloud
QASR_SNAP_OUT=/tmp/e2e_snaps.jsonl QWEN_ASR_API_KEY="$K" \
LD_LIBRARY_PATH=src/qwen-asr-core/target/abi4/release \
    /tmp/e2e_cloud tests/data/speech_16k.raw 5 e2e1

# 3. 真设备链路（麦克风 → 采集层 → ASR → 云端）
gcc -std=gnu11 -O2 -I src/qwen-capture/include -I src/qwen-asr-core/include \
    src/qwen-capture/tests/e2e_device.c \
    -L src/qwen-capture/target/release -lqwen_capture \
    -L src/qwen-asr-core/target/abi4/release -lqwen_asr -o /tmp/e2e_device
XDG_RUNTIME_DIR=/run/user/1000 QASR_SNAP_OUT=/tmp/dev_snaps.jsonl \
QWEN_ASR_API_KEY="$K" \
LD_LIBRARY_PATH=src/qwen-capture/target/release:src/qwen-asr-core/target/abi4/release \
    /tmp/e2e_device 8 dev1
```

结果（2026-12-06）：mock 冒烟 25 项全过、7 帧快照；文件端到端 14 帧、末句与探针逐字一致、最大帧 269 B；真设备链路 `fed_bytes=255432`、`dropped_bytes=0`、`xruns=0`、25 帧、状态序列正确，**文本为空**——麦克风 RMS 5.9–24，属于无声，链路本身无错。

采集层 `stats.active` 的语义是"UI 门控是否打开"，不是"是否在录音"。`end` 之后它仍是 1 是正常的；要看录音状态读 `stream_state`。

## 附录 A：21 → 7 符号映射

| 3.0.6 | 4.0 | 说明 |
|---|---|---|
| `qwen_asr_version` | `qwen_asr_version` | 4.1 起返回 `"4.1.0"`；`ABI_VERSION` 仍为 4 |
| `qwen_asr_abi_version` | `qwen_asr_abi_version` | 返回 4 |
| `qwen_asr_session_new` | `qwen_asr_create` | 改为出参 + 返回码 |
| `qwen_asr_session_free` | `qwen_asr_destroy` | — |
| `qwen_asr_session_set_callback` | `qwen_asr_create` | 并入参数 |
| `qwen_asr_session_set_log_callback` | `qwen_asr_create` | 并入参数 |
| `qwen_asr_session_configure` | `dispatch{op:"start",cfg}` | 不再有独立配置入口 |
| `qwen_asr_session_update_config` | `dispatch{op:"start",cfg}` | 增量合并 |
| `qwen_asr_session_update_context` | `dispatch{op:"start",cfg}` | 归入 cfg |
| `qwen_asr_session_start_task` | `dispatch{op:"start"}` | — |
| `qwen_asr_session_finish_task` | `dispatch{op:"stop"}` | — |
| `qwen_asr_session_cancel` | `dispatch{op:"cancel"}` | — |
| `qwen_asr_session_reset` | `dispatch{op:"cancel"}` | **有损**：reset 原意“清空不断链”，cancel 会断链，多付 280–380 ms 建链 |
| `qwen_asr_session_feed_pcm_frame` | `qwen_asr_feed_pcm` | — |
| `qwen_asr_session_feed_pcm_ex` | `qwen_asr_feed_pcm` | 吸收 |
| `qwen_asr_session_flush_and_finish` | `dispatch{op:"stop"}` | 内部等价 |
| `qwen_asr_session_get_states` | `snapshot` 回调 | — |
| `qwen_asr_session_get_state_text` | `snapshot.state` | — |
| `qwen_asr_session_last_error` | `snapshot.last_error` | — |
| `qwen_asr_session_get_stats` | `qwen_asr_stats` | 出 JSON |
| `qwen_asr_session_get_input_info` | `qwen_asr_stats` | 字段并入 |

## 附录 B：宿主迁移步骤

1. 换头文件：`#include "qwen_asr.h"`，`QwenAsrSession*` 可直接沿用（别名）。
2. `session_new()` → `create(NULL, cb, log, ud, &h)`，注意返回值判错。
3. 删掉 `set_callback` / `set_log_callback` 两处调用，回调改到 `create`。
4. `configure` + `start_task` 合成一条 `dispatch(start)`，`cfg` 只写要改的字段。
5. `finish_task` / `flush_and_finish` → `dispatch(stop)`。
6. `cancel` → `dispatch(cancel)`；删掉 `reset` 调用（注意附录 A 那条有损映射）。
7. 事件回调改为消费 `snapshot`：删掉 8 类事件的 switch，改成“读 state / 比对三个计数”。
8. `feed_pcm` 去掉 `frame_ms` 参数，改传 `(pcm, bytes)`，字节数只需为偶数。
9. `get_stats` → `qwen_asr_stats`，按需调用，不要放进渲染循环。
10. 若用采集层：`create` → `bind` → 按键 `dispatch(start)` + `capture_begin`（顺序任意）→ 松手 `capture_end` + `dispatch(stop)`。

第 7、8 步是需要留心的地方，其余是机械替换。

## 附录 C：错误码与统计字段

错误码见《定稿方案》§9 表（0、1001–1014、2001–2002）。本文不重复，避免两处不同步。

## 附录 D：术语

| 术语 | 含义 |
|---|---|
| pre-roll | 按键之前的那段音频，用于避免吞掉句首 |
| 双 pre-roll | 内核启动缓冲与前端 ring 各存一份，导致 `begin_ms` 与续跑帧数算错 |
| 帧守恒 | `w - r` 与 `fed/drained/dropped` 这一组恒等式 |
| 阀门 | 是否把 ring 里的数据喂给会话，与“关闭流”不是一回事 |
| 快照 | 一条 `snapshot` 消息，含 UI 需要的全部状态 |
| 单调计数 | `state_seq` / `last_error.at_seq` / `ended_seq`，用于在快照模型里恢复边沿语义 |
| 首帧直发 | 任务的第一个音频块不参与聚合，来多少发多少，避免首字多等一个帧长 |
