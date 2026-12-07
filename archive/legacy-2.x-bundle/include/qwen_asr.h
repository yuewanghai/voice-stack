/**
 * qwen_asr.h — Qwen-Audio-3.1-ASR-Flash-Message 会话核心库 C ABI
 *
 * 定位：云端 ASR 协议会话核心。只负责协议会话、状态机与事件归一化；
 * 音频采集 / 重采样 / 本地 VAD、输入法 UI 适配均为上层插槽。
 *
 * 内存契约（见设计文档 §7.4）：
 *  - 传入字符串由宿主负责生命周期，库在调用期间拷贝所需内容；
 *  - 事件输出字符串仅在回调调用期间有效，宿主必须拷贝后使用；
 *  - 除不透明句柄由 qwen_asr_session_free 释放外，库不导出需要宿主释放的堆指针。
 */
#ifndef QWEN_ASR_H
#define QWEN_ASR_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** ABI 主版本：头文件侧版本号，预留用于对外分发阶段的双向 ABI 比对。 */
#define QWEN_ASR_ABI_VERSION 1

/** 产品版本（发版号，非 ABI）；与包 VERSION 及 qwen_asr_version() 返回值一致。 */
#define QWEN_ASR_VERSION "2.0.4"

/* ---- 错误码（§7.3） ---- */
#define QWEN_ASR_OK                       0
#define QWEN_ASR_ERR_INVALID_HANDLE       1001
#define QWEN_ASR_ERR_INVALID_CONFIG       1002
#define QWEN_ASR_ERR_INVALID_STATE        1003
/* 1004：一级命令通道（mpsc，64 槽）已满，喂帧 / 控制命令未能入队。二级音频发送队列
   （queue_capacity，默认 200 帧）按背压策略在任务内处理；Reject 下队列满不通过同步
   返回码回传（命令通道为无回执 try_send）。宿主收到 1004 应毫秒级退让后重试，不硬塞，
   且不得重复上行已确认入队的帧。 */
#define QWEN_ASR_ERR_QUEUE_FULL           1004
#define QWEN_ASR_ERR_CHANNEL_CLOSED       1005
#define QWEN_ASR_ERR_AUTH_FAILED          1006
#define QWEN_ASR_ERR_NETWORK              1007
#define QWEN_ASR_ERR_TASK_FAILED          1008
#define QWEN_ASR_ERR_TIMEOUT              1009
#define QWEN_ASR_ERR_INTERNAL             1010
#define QWEN_ASR_ERR_ABI_MISMATCH         1011

/* ---- 事件类型（§6.2，与 Rust AsrEvent 一一对应） ---- */
typedef enum {
    QWEN_ASR_EVT_TASK_STARTED = 0,
    QWEN_ASR_EVT_TASK_FINISHED,
    QWEN_ASR_EVT_TASK_FAILED,
    QWEN_ASR_EVT_CONN_LOST,
    QWEN_ASR_EVT_RECONNECTED,
    QWEN_ASR_EVT_SENTENCE_BEGIN,
    QWEN_ASR_EVT_INTERMEDIATE,
    QWEN_ASR_EVT_SENTENCE_FINAL,
} QwenAsrEventType;

/* ---- 连接状态（§4.1） ---- */
typedef enum {
    QWEN_ASR_CONN_DISCONNECTED = 0,
    QWEN_ASR_CONN_CONNECTING,
    QWEN_ASR_CONN_CONNECTED,
    QWEN_ASR_CONN_FAILED,
} QwenAsrConnState;

/* ---- 任务状态（§4.1） ---- */
typedef enum {
    QWEN_ASR_TASK_IDLE = 0,
    QWEN_ASR_TASK_STARTING,
    QWEN_ASR_TASK_STREAMING,
    QWEN_ASR_TASK_FINISHING,
    QWEN_ASR_TASK_FAILED,
} QwenAsrTaskState;

/* ---- 诊断日志级别 ---- */
typedef enum {
    QWEN_ASR_LOG_DEBUG = 0,
    QWEN_ASR_LOG_INFO,
    QWEN_ASR_LOG_WARN,
    QWEN_ASR_LOG_ERROR,
} QwenAsrLogLevel;

/**
 * 事件载荷：生命周期仅限本次回调。
 * text / error_code / error_msg 指针在回调返回后不再保证可用。
 */
typedef struct {
    QwenAsrEventType type;
    uint64_t         sentence_id;
    const char*      text;
    int64_t          begin_ms;
    int64_t          end_ms;
    const char*      error_code;
    const char*      error_msg;
} QwenAsrEvent;

/** 事件回调；user_data 由宿主透传，库不释放。 */
typedef void (*qwen_asr_event_cb)(void* user_data, const QwenAsrEvent* evt);

/** 诊断日志回调；message 字符串仅回调期间有效。 */
typedef void (*qwen_asr_log_cb)(void* user_data,
                                QwenAsrLogLevel level,
                                const char* message);

/** 不透明会话句柄。 */
typedef struct QwenAsrSession QwenAsrSession;

/**
 * 只读统计快照（2.0.0 新增，加法式 ABI 扩展；不改变既有结构体布局与枚举取值）。
 *
 * 用途：让宿主把「本地喂入 / 缓冲 / 上行 / 丢弃 / 拒绝」四本账对上，并把服务端
 * `usage.duration` 折算的音频时长与本地音频时长对账，暴露 core 内部音频队列
 * （DropOldest / Reject）的静默丢样——这些计数此前只在库内累加，未导出。
 *
 * 版本化前缀：调用方先把 `struct_size` 填成自身结构的字节数，库按
 * `min(struct_size, 库自身尺寸)` 写入，并把 `struct_size` 回填为库自身尺寸；
 * 旧宿主用更小的结构调用也安全，不会越界写。`struct_size < 8` 返回 1002。
 */
typedef struct {
    uint32_t struct_size;       /* in: 调用方结构字节数；out: 库自身尺寸（2.0.3 为 88） */
    uint32_t reserved0;         /* 保留，必须为 0 */
    uint64_t frames_submitted;  /* 已投递到一级命令通道的音频帧数（1004 未投递不计） */
    uint64_t frames_buffered;   /* 成功进入待发缓冲（启动缓冲 / 稳态队列）的帧数，含 DropOldest 替换后的新帧 */
    uint64_t frames_sent;       /* 成功上行（WS binary 发送返回 Ok）的帧数 */
    uint64_t queue_dropped;     /* DropOldest 累计丢弃的最旧帧数（静默丢样主指标） */
    uint64_t queue_rejected;    /* 缓冲满被拒绝的新帧数（启动缓冲 / 稳态队列） */
    uint64_t channel_full;      /* 一级命令通道满（返回 1004）的次数 */
    uint64_t queue_depth;       /* 快照：当前待发帧数（稳态队列 + 启动缓冲） */
    int64_t  last_task_audio_ms;/* 上一任务服务端 usage.duration 折算毫秒；-1 = 服务端未提供，或新任务尚未结束 */
    uint64_t reserved[2];       /* 保留，必须为 0 */
} QwenAsrStats;

/* ---- 版本与 ABI 自检（不依赖句柄） ---- */

/** 返回库构建版本字符串（语义化版本）；静态 NUL 结尾，指针长期有效。 */
const char* qwen_asr_version(void);

/** 返回库实现的 ABI 版本号；仅反映 .so 侧，双向比对为分发阶段预留。 */
int qwen_asr_abi_version(void);

/* ---- 生命周期 ---- */

/** 创建会话句柄。失败返回 NULL。 */
QwenAsrSession* qwen_asr_session_new(void);

/** 优雅关闭并释放句柄；阻塞调用方线程，禁止在宿主 UI 线程长等待。 */
void qwen_asr_session_free(QwenAsrSession* session);

/* ---- 配置 ---- */

/**
 * 注入配置（JSON 字符串）。鉴权参数（api_key、endpoint）只在调用期从内存接收，
 * 库不落盘、不查找、不解锁密钥。
 */
int qwen_asr_session_configure(QwenAsrSession* session, const char* json_config);

/** 空闲态下更新部分任务级参数；鉴权类参数不可热换（见 §7.5）。 */
int qwen_asr_session_update_config(QwenAsrSession* session, const char* json_config);

/* ---- 回调注册 ---- */

int qwen_asr_session_set_callback(QwenAsrSession* session,
                                  qwen_asr_event_cb cb,
                                  void* user_data);

/** 注册诊断日志回调（可选）；按级别过滤。 */
int qwen_asr_session_set_log_callback(QwenAsrSession* session,
                                       qwen_asr_log_cb cb,
                                       void* user_data);

/* ---- 会话控制（协议动作） ---- */

int qwen_asr_session_start_task(QwenAsrSession* session);
int qwen_asr_session_finish_task(QwenAsrSession* session);
int qwen_asr_session_update_context(QwenAsrSession* session, const char* json_context);

/** 中止当前启动尝试（Connecting / TaskStarting），保留可复用链路，回到 TaskIdle。 */
int qwen_asr_session_cancel(QwenAsrSession* session);

/** 全量清理：关闭链路、清空队列缓冲，回到初始态；已注册回调保留至会话释放。 */
int qwen_asr_session_reset(QwenAsrSession* session);

/* ---- 音频帧入口（预留插槽） ---- */
/**
 * 16 kHz / 单声道 / 裸 s16le PCM，不含 WAV 头；非阻塞投递。
 *
 * 分帧档位：默认 128 ms（4096 字节 / 2048 采样点），可选 100 ms（3200 字节）与
 * 160 ms（5120 字节）。三档实测对比与选型依据见设计文档 §9.2。库不校验帧长、
 * 不分块，按帧透传；`audio_frame_ms` 仅用于折算 `queue_capacity` 默认值与诊断日志。
 *
 * 接收门禁：仅 TaskStarting / TaskStreaming 可入队；Connecting 等其余状态返回
 * 1003（INVALID_STATE），握手期音频需由宿主本地环缓存自持，任务可接收后再补发。
 * 喂帧节奏：实时链路维持接近 1× 自然喂入，历史缓冲补发 ≤2× 实时；返回 1004 时
 * 毫秒级退让重试。采集 / 重采样 / 分块 / VAD / 预滚动缓冲均由宿主音频接入层负责。
 * 残帧：`finish_task` 前宿主须把不足一帧的尾段立即喂入，库不补零、不自动 flush。
 */
int qwen_asr_session_feed_pcm_frame(QwenAsrSession* session,
                                     const uint8_t* data,
                                     size_t len);

/* ---- 状态与错误查询 ---- */

/**
 * 双维度状态查询。读取的是原子快照，非强一致读，命令在途时可能滞后；
 * 状态判据以回调事件为准。
 */
int qwen_asr_session_get_states(const QwenAsrSession* session,
                                QwenAsrConnState* out_conn,
                                QwenAsrTaskState* out_task);

/** 状态可读字符串（非状态判据，不用于逻辑分支）。成功返回完整文本所需字节数（非负，不含末尾 NUL）；
 *  缓冲区不足时按 UTF-8 字符边界截断并补 NUL，返回值仍为完整所需长度，宿主可据此扩容。
 *  失败返回负错误码，取绝对值对照错误码表。 */
int qwen_asr_session_get_state_text(const QwenAsrSession* session, char* out, size_t buf_len);

/** 最近一次错误的可读文案，写入宿主缓冲区。成功返回非负所需字节数；缓冲区不足按 UTF-8
 *  边界截断并补 NUL；失败返回负错误码，取绝对值对照错误码表。 */
int qwen_asr_session_last_error(const QwenAsrSession* session, char* out, size_t buf_len);

/**
 * 只读统计快照（2.0.x）。契约：
 *  - `out` 为空 → 1001；`out->struct_size < 8` → 1002；句柄无效 → 1001；
 *  - 各字段独立原子读，不是跨字段强一致快照；判据以事件与统计趋势为准，不做单点断言；
 *  - 静默丢样判定：`queue_dropped == 0 && queue_rejected == 0`，且任务结束后
 *    `|last_task_audio_ms - 本地上行音频毫秒| <= 500 + frame_ms + 残帧`
 *    （-1 表示不可用）。容差取 500 ms 而非 1 帧：服务端 `usage.duration`
 *    四舍五入到整秒，秒级取整误差最大 500 ms。
 *    两者任一不满足即判失败，不得因“识别结果看起来正常”报绿。
 */
int qwen_asr_session_get_stats(const QwenAsrSession* session, QwenAsrStats* out);

#ifdef __cplusplus
}
#endif

#endif /* QWEN_ASR_H */
