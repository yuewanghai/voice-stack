/**
 * qwen_asr.h — Qwen-Audio-3.1-ASR-Flash-Message 会话核心库 C ABI
 *
 * 5.0 设计要点（唯一权威文档：docs/modules/asr.md）：
 *  - 9 个导出符号。配置、任务控制、续租全部收敛进 dispatch 的 JSON 命令；
 *  - 唯一的控制入口 dispatch(json) 与唯一的数据入口 feed_pcm(pcm, bytes)；
 *  - 音频永远不经过 JSON。JSON 只承载控制与快照；
 *  - 结果推送为「快照流」：库把完整状态作为一份 JSON 推给宿主，
 *    宿主整体替换，不做增量合并；
 *  - 租约采用软/硬两阶段：3 s 只告警，4.5 s 强制收尾，6 s 上限。
 *
 * 内存契约：
 *  - 传入的 cfg_json / json / pcm 由宿主负责生命周期，库在调用期间拷贝所需内容；
 *  - 快照与日志的字符串指针仅在回调调用期间有效，宿主必须拷贝后使用；
 *  - 除句柄本身由 qwen_asr_destroy 释放外，库不导出需要宿主释放的堆指针。
 */
#ifndef QWEN_ASR_H
#define QWEN_ASR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** ABI 主版本。宿主必须在 create 前比对 qwen_asr_abi_version()，不等即拒绝加载。 */
#define QWEN_ASR_ABI_VERSION 4

/** 产品版本（语义化版本，非 ABI）；与 qwen_asr_version() 返回值一致。 */
#define QWEN_ASR_VERSION "5.0.0-alpha.1"

/* ---------------------------------------------------------------------------
 * 错误码
 *
 * 1xxx 属于 ASR 会话域，2xxx 属于采集域。采集层会原样透传 ASR 侧错误码，
 * 因此宿主拿到的错误码集合是 1xxx ∪ 2xxx。
 * ------------------------------------------------------------------------ */

#define QWEN_ASR_OK                        0
#define QWEN_ASR_ERR_INVALID_HANDLE     1001  /* 句柄为空或已销毁 */
#define QWEN_ASR_ERR_INVALID_CONFIG     1002  /* JSON 字段非法；错误对象里带 field/got/expect */
#define QWEN_ASR_ERR_INVALID_STATE      1003  /* 当前状态不接受该操作（详见各函数注释） */
#define QWEN_ASR_ERR_QUEUE_FULL         1004  /* 上行队列满；宿主毫秒级退让后重试，不得硬塞 */
#define QWEN_ASR_ERR_CHANNEL_CLOSED     1005  /* 内部通道已关闭（销毁中或已失效） */
#define QWEN_ASR_ERR_AUTH_FAILED        1006  /* 鉴权失败；不可重试，需宿主换凭据 */
#define QWEN_ASR_ERR_NETWORK            1007  /* 网络错误；库内按策略重连，本次可作为终止原因上报 */
#define QWEN_ASR_ERR_TASK_FAILED        1008  /* 服务端返回任务失败 */
#define QWEN_ASR_ERR_C_TIMEOUT          1009  /* 等待服务端回应超时（C_TIMEOUT） */
#define QWEN_ASR_ERR_INTERNAL           1010  /* 库内部错误，含未归类的 panic 兜底 */
#define QWEN_ASR_ERR_ABI_MISMATCH       1011  /* ABI 版本不匹配 */
#define QWEN_ASR_ERR_LEASE_EXPIRED      1012  /* 租约到期：4.5 s 未续租，强制 flush+finish；6 s 上限 */
#define QWEN_ASR_ERR_WALLCLOCK_EXCEEDED 1013  /* 墙钟上限：单任务超过 max_task_ms(默认 300s) */
#define QWEN_ASR_ERR_CAPTURE_LOST       1014  /* 采集侧故障：设备消失、格式协商失败等 */

#define QWEN_CAPTURE_ERR_UNAVAILABLE       2001  /* 采集设备不可用 */
#define QWEN_CAPTURE_ERR_PERMISSION_DENIED 2002  /* 无麦克风权限 */

/**
 * 日志级别。与 dispatch 里 log.level 取值一致。
 */
#define QWEN_ASR_LOG_DEBUG 0
#define QWEN_ASR_LOG_INFO  1
#define QWEN_ASR_LOG_WARN  2
#define QWEN_ASR_LOG_ERROR 3

/** 不透明会话句柄。 */
typedef struct qwen_asr qwen_asr;

/** 3.0.6 类型名兼容别名。语义上等价于 qwen_asr。 */
typedef qwen_asr QwenAsrSession;

/**
 * 快照回调。在 T1 工作线程触发。
 *
 * @param ud        宿主在 create 时透传的指针，库不释放
 * @param snapshot  UTF-8 JSON，**不以 NUL 结尾**，长度由 len 给出
 * @param len       字节数
 *
 * 宿主必须在回调返回前把内容拷贝走；回调返回后指针立即失效。
 * 回调内不得调用 qwen_asr_destroy（会死锁），也不得长时间阻塞——
 * 它跑在推快照的线程上，阻塞会推迟下一份快照。
 *
 * 快照是**完整状态**，不是增量：宿主整体替换自己持有的那份即可。
 * 同一会话内快照按 seq 单调递增，宿主可据此丢弃乱序的旧快照（理论上不会发生）。
 */
typedef void (*qwen_asr_snapshot_cb)(void *ud, const char *snapshot, size_t len);

/**
 * 日志回调。可能在任意线程触发，包括 PipeWire 的实时线程以外的所有库内线程。
 *
 * @param ud      宿主在 create 时透传的指针
 * @param level   QWEN_ASR_LOG_*
 * @param msg     UTF-8，不以 NUL 结尾
 * @param len     字节数
 *
 * 与快照同一条内存契约：只在本回调期间有效。
 * 实时线程（音频回调）**不会**触发日志；采集层的日志由其自己的日志钩子上报。
 */
typedef void (*qwen_asr_log_cb)(void *ud, int level, const char *msg, size_t len);

/* ---------------------------------------------------------------------------
 * 版本自检
 * ------------------------------------------------------------------------ */

/**
 * 返回库构建版本字符串，静态存储，指针长期有效。
 * 例："5.0.0-alpha.1"。
 */
const char *qwen_asr_version(void);

/**
 * 返回库实现的 ABI 主版本号（当前为 4）。
 * 宿主应比对 QWEN_ASR_ABI_VERSION，不等则不得继续使用该库。
 */
int qwen_asr_abi_version(void);

/* ---------------------------------------------------------------------------
 * 生命周期
 * ------------------------------------------------------------------------ */

/**
 * 创建会话。
 *
 * @param cfg_json   UTF-8 JSON，**不需要** NUL 结尾时的长度无法从这里传入，
 *                   因此约定：传 NULL 或传以 NUL 结尾的字符串。
 *                   传 NULL 表示全部取默认值（此时必然缺少 api_key，create 成功但
 *                   dispatch("start") 会返回 1006）。
 * @param snapshot_cb 快照回调，**必须非 NULL**；为 NULL 返回 1002。
 * @param log_cb      日志回调，可为 NULL（表示不上报日志）。
 * @param ud          透传给两个回调的宿主指针，库不释放。
 * @param out         成功时写入句柄；失败时写 NULL。**不得为 NULL**，否则返回 1001。
 *
 * @return 0 / 1001 / 1002 / 1010。
 *
 * 线程：任意单一线程。同一进程可创建多个会话，彼此独立。
 * 配置错误不会让 create 失败——配置在 dispatch("start") 时按三层优先级重新校验，
 * 那时才知道哪些字段真被用到。create 只校验结构（JSON 能否解析、snapshot_cb 是否为空）。
 */
int qwen_asr_create(const char *cfg_json,
                    qwen_asr_snapshot_cb snapshot_cb,
                    qwen_asr_log_cb log_cb,
                    void *ud,
                    qwen_asr **out);

/**
 * 新增一个快照订阅者（4.1）。返回订阅 id（2–4）；create 的主回调固定为 1 号。
 * 超过 4 个返回 1004；cb 为 NULL 返回 1002。
 */
int qwen_asr_subscribe(qwen_asr *h, qwen_asr_snapshot_cb cb, void *ud);

/** 注销订阅者（4.1）。1 号不允许注销；id 不存在返回 1003。 */
int qwen_asr_unsubscribe(qwen_asr *h, int sub_id);

/**
 * 销毁会话。内部按序：停止接受 dispatch → 收尾在途任务 → 停止采集喂入 →
 * 等待 T1 线程退出 → 释放。
 *
 * 阻塞调用，上限约 1.5s（收尾窗口 tail_deadline_ms）。**禁止在 UI 线程直接调用**；
 * 输入法退出路径应放到后台线程，或先 dispatch("cancel") 再 destroy。
 *
 * 传 NULL 是无操作。destroy 之后句柄立即失效，任何调用返回 1001。
 */
void qwen_asr_destroy(qwen_asr *h);

/* ---------------------------------------------------------------------------
 * 控制面
 * ------------------------------------------------------------------------ */

/**
 * 唯一控制入口。
 *
 * @param json  UTF-8 JSON，**不以 NUL 结尾**，长度由 len 给出。
 *              len 为 0 或 json 为 NULL 返回 1002。
 *
 * 命令集合（v4 冻结）：
 *   {"cmd":"start",   "task":{...}, "lease_ms":3000}
 *   {"cmd":"stop"}
 *   {"cmd":"cancel"}
 *   {"cmd":"lease"}                     // 续租；宿主每 1s 发一次
 *   {"cmd":"sync"}                      // 立即推一帧快照（丢帧后重同步用，幂等）
 *   {"cmd":"config",  "cfg":{...}}      // 仅 idle 态可用
 *
 * 返回值：
 *   0     命令已接受（不代表已生效，效果以快照为准）
 *   1002  命令体非法（未知 cmd、字段类型错、值越界），错误对象带 field/got/expect
 *   1003  当前状态不接受该命令（例如 starting 时再发 start）
 *   1004  内部命令通道满，毫秒级重试
 *   1005  会话正在销毁
 *
 * 线程：**只在 T0 主线程调用**。内部只做本地校验与投递，不等锁、不等网络，
 *       p99 应在 20µs 以内。不要在音频线程里调用。
 *
 * 幂等性：`stop` / `cancel` 在 idle 态返回 0（无操作），不报 1003——
 * 宿主不必在按键松开时判断当前状态。
 */
int qwen_asr_dispatch(qwen_asr *h, const char *json, size_t len);

/* ---------------------------------------------------------------------------
 * 数据面
 * ------------------------------------------------------------------------ */

/**
 * 唯一数据入口。
 *
 * @param pcm    裸 PCM。格式由 create 时的 cfg 决定，默认 16 kHz / mono / S16_LE。
 * @param bytes  任意**偶数**字节数，2 ≤ bytes ≤ 65536，否则返回 1002。
 *               注意是**总字节数**（单声道下即样本数 × 2），不是每声道字节数。
 *
 *               这里刻意**不**要求对齐到上行帧长（100/128/160/192 ms）。
 *               上行帧长只影响本库与云端之间的发包节奏，与采集层无关：
 *               本库内部跨调用累积，攒满一帧才上行，不足一帧的残留留到下次，
 *               因此采集层可以"ring 里有多少喂多少"，不必为了凑块而等待。
 *               唯一的约束是 S16 对齐（偶数字节）——半样本无法解释，故拒绝。
 *
 * @return
 *   0     已接受。**只有返回 0 时采集层才可推进读指针**。
 *   1002  bytes 非法（0、奇数、> 65536）
 *   1003  当前状态不收音频。分两种情况，采集层必须区分：
 *           - 首次成功喂帧之前 → 任务还没 start，正常等待，不要关麦；
 *           - 首次成功喂帧之后 → 任务已结束（stop / 超时 / 租约到期 / cancel），
 *             立即关麦清 ring。
 *   1004  上行队列满。库未消费该段数据，宿主退让后重试。
 *   1010  内部错误。
 *
 * 线程：**只在 T1 工作线程调用**。同一句柄的调用必须串行；
 *       并发调用是未定义行为（不保证帧序，也不保证崩溃可见）。
 *
 * 关键契约（采集层依赖，实现侧不得私改）：
 *   返回非 0 时，库**确实没有消费**这段数据。不允许先塞进聚合缓冲再回头报错——
 *   那样采集层会误以为可以重试，实际已经丢了一段。
 *
 * 首帧特殊处理：任务的第一块音频不参与聚合，来多少上行多少，
 * 否则首字会平白多等一个 uplink_frame_ms。
 */
int qwen_asr_feed_pcm(qwen_asr *h, const void *pcm, size_t bytes);

/* ---------------------------------------------------------------------------
 * 诊断面
 * ------------------------------------------------------------------------ */

/**
 * 读取统计快照（JSON）。
 *
 * @param buf     输出缓冲。**为 NULL 时不写任何字节，返回 0，只回填 `*len` 为所需长度**——
 *                宿主可以"先探长度、再分配、再取"。
 * @param len     in: buf 容量；out: **成功时**写实际长度（不含 NUL）；**探长度/容量不足时**
 *                写所需容量（含 NUL）。len 为 NULL 返回 1001。
 *                容量不足时按 UTF-8 字符边界截断并补 NUL，
 *                *len 仍回填**完整所需长度**，宿主可据此扩容重取。
 *
 * @return 0 / 1001（h 或 len 为空）/ 1010。
 *
 * 统计字段（v4，与开发指导 §9.3 一致）：
 *   lag_ms、sent_frames、fed_frames、dropped_frames、in_ring_frames、rtt_ms、
 *   preroll_frames、queue_dropped、tasks_done、tasks_failed
 *
 * 注：3.0.6 叫 lag_frames，4.0 改为 lag_ms——帧长不再固定后，按帧数算的
 * 真实时长会失真（100ms 帧与 192ms 帧的 lag_frames=2 差了近一倍）。
 *
 * 待补（实现时确认，先不要写进对外文档）：tail_dropped_bytes、last_error。
 *
 * 各字段独立原子读，**不是跨字段强一致快照**。判据以事件与趋势为准，
 * 不要对单点值做断言。
 *
 * 线程：任意线程（内部加锁）。不要在高频路径里反复调用。
 */
int qwen_asr_stats(qwen_asr *h, char *buf, size_t *len);

/**
 * 读取最近一次音频输入的电平，返回 0–10 的显示格数。
 *
 * 这是为 UI 单独开的**无锁读取口**：内部是一个原子值，不经过快照回调、
 * 不产生 JSON、不占 UI 事件队列，因此 60 Hz 轮询不会和文本链路抢线程。
 * 任意线程可调用；句柄失效返回 0。
 */
int qwen_asr_level(qwen_asr *h);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* QWEN_ASR_H */
