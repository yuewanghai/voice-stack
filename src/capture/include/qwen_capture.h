/**
 * qwen_capture.h — PipeWire 采集层 C ABI
 *
 * 定位：把「麦克风 → 1024ms 环形缓冲 → 16kHz/mono/S16 → qwen_asr_feed_pcm」
 * 这一段封成一个库。只做采集；ASR 句柄路由由 `qwen_capture_route` 在录音中原子切换。
 *
 * 依赖方向是**单向**的：本库 include qwen_asr.h 并使用 qwen_asr* 句柄，
 * ASR 库完全不知道采集层的存在，也没有任何回指。链接期的含义是
 * `qwen_capture` 依赖 `qwen_asr`，不是反过来；两者可以同包发布，但不能合并成一个 .so。
 *
 * 职责边界：
 *  - 本库负责：开麦、格式协商、重采样到 16k、ring 缓冲、按时喂帧、自我止损
 *  - 本库不负责：任务状态机、JSON 命令、网络、文本结果、UI 适配
 *  - 本库**不调用** qwen_asr_dispatch。start/stop 由宿主发给 ASR，
 *    采集层的 begin/end 由宿主单独发给本库。两条控制线是独立的，但顺序有契约：
 *    松键时必须先 end() 再 dispatch("stop")，否则尾音会被 ASR 的 finishing 拒绝。
 */
#ifndef QWEN_CAPTURE_H
#define QWEN_CAPTURE_H

#include <stddef.h>
#include "qwen_asr.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QWEN_CAPTURE_ABI_VERSION 4

/**
 * 运行时 ABI 版本查询。
 *
 * 与 `QWEN_CAPTURE_ABI_VERSION` 宏同值。存在的理由：宏在编译期比对，只能防"写代码时
 * 头文件不一致"；同一进程里加载了别的版本 `.so` 时宏帮不上忙。宿主在 `create` 之前
 * 调一次，不等于 1 就直接拒绝加载，比等到 `begin` 报 1011 早得多。
 *
 * 与 `qwen_asr_abi_version()` 对称：两个库都是"版本查询 + 功能符号"，谁都不缺。
 */
int qwen_capture_abi_version(void);

/** 本库的"成功"返回码。与 QWEN_ASR_OK 数值相同（0），单独定义是为了让调用点更易读。 */
#define QWEN_CAPTURE_OK 0

/** 不透明采集句柄。 */
typedef struct qwen_capture qwen_capture;

/* ---------------------------------------------------------------------------
 * 生命周期
 * ------------------------------------------------------------------------ */

/**
 * 创建采集器。**不打开麦克风**——开麦发生在 begin。
 *
 * @param cfg_json  UTF-8 JSON，以 NUL 结尾；传 NULL 表示全默认。
 * @param out       成功时写入句柄；失败写 NULL。不得为 NULL，否则返回 1001。
 *
 * 默认配置：
 *   {
 *     "ring_ms":        1024,     // 环容量；必须是 2 的幂样本数（1024ms=16384 样本）
 *     "preroll_ms":     256,      // begin 回捞长度（0–640，64 ms 网格）；按语音后缀自适应裁切
 *     "tail_ms":        256,      // 松键后最多再采的尾音（0–640，32 ms 网格）
 *     "tail_min_ms":    128,      // 自适应 tail 最短窗口（0–640，64 ms 网格）；0 表示不提前收尾
 *     "resampler":      "sw",     // 5.0 只实现 "sw"；"pw" 返回 1002，不静默降级
 *     "target_rate":    16000,    // 只接受 16000，其他值返回 1002
 *     "target_channels":1,
 *     "target_format":  "s16"     // 只接受 s16
 *   }
 *
 * `resampler` 默认 `"sw"`：基准测试表明两者质量打平（THD 0.0023% vs 0.0080%，
 * 混叠均为零），而 `"pw"` 的质量取决于系统级 `resample.quality` 与 pipewire-pulse
 * 实现，不受我们控制。`"pw"` 保留为未实现选项，启用需宿主显式指定
 * 且保证 `resample.quality >= 10`、`resample.prefill=false`。
 * **5.0 只实现 `sw`**：传 `"pw"` 直接 1002，不做静默降级。
 *
 * @return
 *   0      成功
 *   1001   out 为 NULL
 *   1002   配置非法（字段类型/取值），错误对象带 field/got/expect
 *   2001   采集设备不可用（无 PipeWire、无音频设备）。**create 时探测但不开麦**，
 *          设备在 begin 时才真正打开；此处只排除"连一个 candidate 都没有"的确定性失败
 *   2002   无麦克风权限
 *   1010   内部错误
 *
 * 线程：任意单一线程。
 */
int qwen_capture_create(const char *cfg_json, qwen_capture **out);

/**
 * 销毁采集器。若处于录音中，先隐式 end（停喂、收 tail），再显式关流释放。
 *
 * 阻塞上限约 200ms（等 PipeWire stream 断连）。传 NULL 无操作。
 * destroy 之后句柄立即失效，任何调用返回 1001。
 *
 * 线程：任意单一线程，但不得与同一句柄的 begin/end 并发。
 */
void qwen_capture_destroy(qwen_capture *cap);

/* ---------------------------------------------------------------------------
 * 绑定
 * ------------------------------------------------------------------------ */

/**
 * 绑定目标 ASR 会话。**必须在首次 begin 之前调用**，否则 begin 返回 1003。
 *
 * 可重复调用以更换 handle（例如宿主重建了 ASR 会话），但**只在未录音时允许**：
 * 正在录音时调用返回 1003，宿主必须先 end、再 bind、再 begin。
 * 不做"内部 end → 换 → 自动 begin"的隐式重开——那会让宿主以为是无缝的，
 * 实际丢了约 200 ms 音频加一次 pre-roll，而宿主不知道自己该重发 dispatch(start)。
 *
 * 本库只保存裸指针，**不持有所有权**。宿主必须保证 ASR 句柄在采集器使用期间有效；
 * 若 ASR 先被 destroy，采集器下一次 feed_pcm 会拿到 1001 并自我止损（关麦）。
 *
 * @return 0 / 1001（cap 或 asr 为空）/ 1003（正在录音）
 */
int qwen_capture_bind(qwen_capture *cap, qwen_asr *asr);

/**
 * 录音中切换目标 ASR 会话（双句柄热备用）。
 *
 * 与 `bind` 的区别：**允许在 recording=1 时调用**，不做 end/bind/begin。
 * 采集线程每帧从原子槽读取当前句柄；切换后下一帧起喂新句柄。旧句柄可能还会
 * 收到切换瞬间的一帧，调用方必须保证旧句柄在 `end` 之前不被 destroy。
 *
 * 新句柄尚未 `start` 时 `feed_pcm` 返回 1003，帧留在 ring 不推进读指针；
 * 等 `dispatch("start")` 成功后自然补喂，这正是第二段开头不丢的机制。
 *
 * @return 0 / 1001（cap 或 asr 为空）
 */
int qwen_capture_route(qwen_capture *cap, qwen_asr *asr);

/* ---------------------------------------------------------------------------
 * 录音控制
 * ------------------------------------------------------------------------ */

/**
 * 按下：开麦、定位 pre-roll、开始喂帧。
 *
 * @param task  任务标识，UTF-8、以 NUL 结尾，最长 63 字节；仅用于日志与 stats，
 *              不参与任何路由。传 NULL 等价于 "default"。
 *
 * 行为：
 *  1. 若已有健康的 PipeWire 流则复用；冷启动才打开麦克风
 *  2. 在 ring 里最近 preroll_ms 窗口内选“结束点靠近按键”的连续语音后缀，
 *     按 64 ms 网格裁切后待发送；冷启动不足时能回捞多少算多少。
 *     全静音或只剩上一句远距离尾巴时发 0，见 docs/contracts/capture.md
 *  3. 开始按 uplink 帧长喂 qwen_asr_feed_pcm
 *
 * **可以早于 dispatch("start") 调用**。此时 feed_pcm 返回 1003，帧被拒且不推进
 * 读指针，音频留在 ring 里等任务起来——这正是 pre-roll 存在的意义。
 * 内部用 `has_fed_successfully` 区分"任务还没起"（继续等）与"任务已结束"（关麦）。
 *
 * @return
 *   0      已开始（不代表任务已 start）
 *   1001   cap 为空
 *   1003   已处于录音中，或尚未 bind
 *   2001   设备打开失败（无 PipeWire / 设备消失）
 *   2002   权限被拒
 */
int qwen_capture_begin(qwen_capture *cap, const char *task);

/**
 * 带 per-session trim 的 begin。
 *
 * @param preroll_ms  -1 = 用全局配置；0–ring_ms，按 64 ms 网格取整
 * @param tail_ms     -1 = 用全局配置；0–640，按 32 ms 网格取整
 *
 * 快速重按传 0/0：旧 tail 与新 pre-roll 都按 release/press 截断，不做桥接。
 * 其他场景传 -1/-1 即等同 `qwen_capture_begin`。
 */
int qwen_capture_begin_ex(qwen_capture *cap, const char *task, int preroll_ms, int tail_ms);

/**
 * 松开：停止喂帧、把 tail 内尾音采完；**不关麦、不清 ring**。
 *
 * 幂等：未处于录音中时返回 0。
 *
 * 本函数**不会**替宿主发 dispatch("stop")——stop 是 ASR 侧的动作，由宿主决定。
 * 松键顺序是硬契约：先 end()，让 drain 线程把 tail_ms 内的尾音采完、停喂；
 * 再 dispatch("stop")，让 ASR flush + finish。反过来会丢最后一句的尾字。
 *
 * 流保持热态：下一次 begin 直接复用同一条 PipeWire 流，ring 继续写，
 * 因此 end 期间及空闲期都能保留按键前音频（受 mark_preroll_floor 约束）。
 *
 * @return 0 / 1001
 */
int qwen_capture_end(qwen_capture *cap);

/**
 * 异步结束：tail 由采集库的收尾线程完成，函数立即返回。
 *
 * 返回 0 只表示收尾已排队；真正完成收尾用 `qwen_capture_is_ending` 检查。
 * 收尾只停喂帧，不关 PipeWire 流；下一次 begin 复用同一条流。
 * 收尾窗口内调用 `qwen_capture_begin` 可以取消收尾并接管同一条 PipeWire 流，
 * 用于快速重按：不会清空 ring，复用已开麦的 stream，不重新付 open 成本。
 *
 * @return 0 / 1001
 */
int qwen_capture_end_async(qwen_capture *cap);

/**
 * 带 per-session tail 的异步结束。`tail_ms` 传 -1 表示沿用当前会话 trim；
 * 传 0 表示只投喂 ring 里已有残留，不再额外采尾音。
 * 快速重按可在松键时传 0，不必等下一段 begin 才发现。
 */
int qwen_capture_end_async_ex(qwen_capture *cap, int tail_ms);

/**
 * 立即结束当前 tail：叫醒正在 sleep 的收尾线程，按当前写位置 flush。
 * 仅用于快速重按的切分窗口：下一次 press 已发生，旧段必须在 press 点收尾。
 * 若当前没有正在进行的收尾，调用无副作用。
 */
int qwen_capture_end_now(qwen_capture *cap);

/* 快速重按第二段：把 provisional 语音起点回退到当前写位置前 preroll_ms。 */
int qwen_capture_reset_voice_marker_at(qwen_capture *cap, int preroll_ms);

/* 精确移动读指针到当前写位置前 preroll_ms，不做取整与门控。 */
int qwen_capture_seek_preroll(qwen_capture *cap, int preroll_ms);

/* 上次收尾终点到当前写位置的毫秒数；0 表示还没有收尾终点。 */
int qwen_capture_last_end_preroll_ms(qwen_capture *cap);

/* 精确 pre-roll begin：preroll/tail 不做 64 ms 网格对齐，也不做语音门控裁切。
 * 只用于快速重按第二段，切点由 release/press 事件决定。 */
int qwen_capture_begin_exact(qwen_capture *cap, const char *task,
                             int preroll_ms, int tail_ms);

/** 1 = tail/关麦仍在进行；0 = 已结束或没有收尾。 */
int qwen_capture_is_ending(qwen_capture *cap);

/**
 * ASR 消费使能（焦点/锁屏）。
 *
 * @param active 1 = 恢复喂 ASR，0 = 暂停喂 ASR
 *
 * 三层语义（5.2 起）：
 *  - 流层：PipeWire stream 始终打开，本调用不关麦；
 *  - 写入层：ring **始终写入**，暂停期也保留最近音频，供下一次 begin 的 pre-roll；
 *  - 消费层：active=0 只停 drain 喂帧，已缓冲但还没发出去的积压由内部跳过。
 *
 * active=1 恢复时只移动读指针跳过暂停期积压，**不擦样本**；
 * 之后 begin 的 seek_preroll 仍能回捞最近 N ms。
 * 锁屏等隐私边界请用 `qwen_capture_mark_preroll_floor`。
 *
 * 创建后默认为 active=1。重复设置同值返回 0。
 *
 * @return 0 / 1001
 */
int qwen_capture_set_active(qwen_capture *cap, int active);

/**
 * provisional 等待阀门：defer=1 时 drain 暂停向 ASR 喂帧，但 ring 继续写、
 * 不移动读指针，也不触发“begin 后无成功 feed”的采集看门狗。
 *
 * 用于“按下后尚未检测到首个能量帧、run-task 还没发”的窗口。提交前必须
 * 置回 0，让 drain 从 `qwen_capture_trim_to_voice` 定位的 onset 开始消费。
 * 该接口不清空 ring，不改变 stream 状态。
 *
 * @return 0 / 1001
 */
int qwen_capture_set_defer_consume(qwen_capture *cap, int defer);

/**
 * 隐私边界：把当前写位置设为 pre-roll 下限。
 *
 * 之后 `qwen_capture_begin` 的 seek_preroll 不会回捞这条线之前的音频。
 * 建议在锁屏/会话隐藏时调用一次；不改变 stream 与 ring 写入。
 *
 * @return 0 / 1001
 */
int qwen_capture_mark_preroll_floor(qwen_capture *cap);

/**
 * provisional 起点：以当前写位置为绝对零点，清掉上一轮“首个能量帧”命中。
 *
 * 每次按下只调用一次。它不是 pre-roll，也不改读指针；只让后续
 * `qwen_capture_voice_onset_ms` / `qwen_capture_trim_to_voice` 把本轮新写入的
 * 音频当成候选区间，避免把上一段会话的尾音算进来。
 *
 * @return 0 / 1001
 */
int qwen_capture_reset_voice_marker(qwen_capture *cap);

/**
 * 本轮 provisional 首个有效能量帧距起点的毫秒数。
 *
 * 检测在生产者写入路径完成，按 5 ms 帧扫描；命中点取该帧起点，不向前回溯静音。
 * 尚未检测到有效能量返回 -1。该接口只读，可在控制线程按 10–20 ms 轮询。
 *
 * @return >=0 毫秒 / -1 尚未命中 / 1001 cap 为空
 */
int qwen_capture_voice_onset_ms(qwen_capture *cap);

/**
 * 仅诊断：原始 5 ms 能量起点距起点的毫秒数，不受 VAD 门控影响。
 * 用来区分“用户按下后延迟开口”和“VAD 模型确认慢”。
 *
 * @return >=0 毫秒 / -1 尚未命中 / 1001 cap 为空
 */
int qwen_capture_raw_onset_ms(qwen_capture *cap);

/**
 * 把读指针裁到本轮首个能量帧起点，用于 `run-task` 提交时只送有声区间。
 *
 * `lead_ms` 是帧边界保护，通常传 0；即使传正数，也不会早于 provisional 起点、
 * 隐私 floor 或 ring 可回捞窗口。尚未命中能量时返回 -1 且读指针不变。
 * 该调用只移动读指针，不清样本；应在真正 dispatch `run-task` 前调用一次。
 *
 * @return >=0 onset 毫秒 / -1 尚未命中 / 1001 cap 为空
 */
int qwen_capture_trim_to_voice(qwen_capture *cap, int lead_ms);

/**
 * 带 pre-roll 有声检查的裁剪版本。
 *
 * 先按 `lead_ms` 计算候选回捞点；只有 `[候选点, onset)` 这段 20 ms 帧里
 * 存在 RMS >= `threshold_rms` 的块时才保留 pre-roll，否则直接裁到 onset，
 * 不把按键静音或环境底噪上传。`threshold_rms <= 0` 等价于不检查。
 *
 * @return >=0 onset 毫秒 / -1 尚未命中 / 1001 cap 为空
 */
int qwen_capture_trim_to_voice_gated(qwen_capture *cap, int lead_ms, int threshold_rms);

/**
 * 空闲裁剪：只保留最近 `keep_ms` 毫秒音频，更早的样本在逻辑上丢弃。
 *
 * 用于“空闲只留 1 秒”的隐私策略：`end` 后流仍然常开、ring 继续写入，
 * 但下一次 begin 之前把可回捞窗口收窄到 1 秒，避免 8 秒环境音长期驻留。
 * 本调用只推进读指针，不清零缓冲区，也不关闭流；若之后没有新音频写入，
 * ring 中可回捞的窗口就是 `keep_ms`。
 *
 * 只允许在空闲态调用：录音中或 tail 收尾中返回 1003。
 * `keep_ms` 会被夹到 `[0, ring_ms]`；传 0 等价于清空可回捞窗口。
 *
 * @return 0 / 1001（cap 为空）/ 1003（正在录音或收尾）
 */
int qwen_capture_trim_idle(qwen_capture *cap, int keep_ms);

/**
 * 挂起采集流：停止 PipeWire、清空 ring 与 pre-roll，并进入“未开麦”状态。
 *
 * 用于设置里关闭“实时采集”，或锁屏等需要真正停采的边界。挂起后不会再有
 * 麦克风数据写入；下一次 `qwen_capture_begin` 会重新开麦，首字延迟回到冷启动水平。
 *
 * 只允许在空闲态调用：录音中或 tail 收尾中返回 1003。幂等。
 *
 * @return 0 / 1001 / 1003
 */
int qwen_capture_suspend(qwen_capture *cap);

/**
 * 解除挂起。不会立即开麦；只允许后续 `begin` 走冷启动路径。幂等。
 *
 * @return 0 / 1001
 */
int qwen_capture_resume(qwen_capture *cap);

/* ---------------------------------------------------------------------------
 * 诊断面
 * ------------------------------------------------------------------------ */

/**
 * 读取采集层统计（JSON）。
 *
 * @param buf  输出缓冲。为 NULL 时不写字节、返回 0，只回填 `*len`
 * @param len  in: 容量；out: **成功时**写实际长度（不含 NUL）；**探长度/容量不足时**
 *             写所需容量（含 NUL），两种失败路径口径一致，调用方按 `*len` 分配即可。
 *             len 为 NULL 返回 1001
 * @return 0 / 1001；**容量不足也返回 0**（不写字节、只回填长度），
 *         调用方用 `*len` 与自己的容量比较来决定是否重分配
 *
 * 字段（与开发指导 §9.3 一致）：
 *   ring_fill_ms      当前 ring 中待发送音频时长（v1.4 起为毫秒，不再是帧数）
 *   preroll_ms        本次 begin 时实际回捞到的历史音频时长（冷启动时可能小于配置值，
 *                     并按 64 ms 网格裁掉前导静音/上一句尾巴）
 *   preroll_floor_rms 本次 pre 门控的噪声底（S16 RMS）
 *   preroll_threshold_rms 本次 pre 门控的高门限（S16 RMS）
 *   preroll_voice_gap_ms  末次语音结束点距按键的毫秒数；无语音时为 0
 *   preroll_voiced_blocks 被判为有语音的 64 ms 块数
 *   tail_actual_ms    本次收尾实际等待的 tail 墙钟（ms）
 *   tail_early_cuts   累计触发自适应 tail 提前收尾的次数
 *   fed_bytes         feed_pcm 返回 0 承认的字节数
 *   rejected_bytes    被拒（1002/1003/1004）的字节数
 *   dropped_bytes     ring 溢出 + end 清空丢掉的字节数
 *   xruns             重采样真失败次数（soxr 返回错误）；「本次没吐样本」不计入
 *   active            1 / 0，等同 feed_active，保留兼容
 *   feed_active       1 / 0，drain 是否在喂 ASR（对应 set_active）
 *   write_active      1 / 0，ring 是否在写入（常开模式下恒为 1，流错误时为 0）
 *   stream_state      "running" / "paused" / "idle"
 *   neg_rate          与设备实际协商出的采样率（可能是 48000，不是 16000）
 *   neg_channels      与设备实际协商出的声道数（下混前的值）
 *   resampler         "sw"（5.0 唯一实现）
 *   task              begin 传入的任务名，未在录时为 ""
 *   last_error        最近一次失败的原始原因，成功路径为空串
 *   diag              诊断子对象，不进契约：rc_err / zero_out / clipped / cb / frames_in / frames_max
 *
 * 口径是**字节与毫秒**，不是帧：采集层不知道上行帧长（那是 ASR 与云端之间的事）。
 * 两套 stats 不可混算，详见开发指导 §9.3。
 *
 * xruns 与 dropped_bytes 任一非零，先查 RT 线程里是不是做了不该做的事
 * （分配、加锁、重采样本身跑在 RT 线程时尤其要看 p99）。
 *
 * `resampler:"pw"` 在 5.0 未实现：`create` 时传 "pw" 返回 1002，而不是静默退回 "sw"。
 *
 * 线程：任意线程（内部加锁）。
 */
int qwen_capture_stats(qwen_capture *cap, char *buf, size_t *len);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* QWEN_CAPTURE_H */
