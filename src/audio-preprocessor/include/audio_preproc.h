/**
 * audio_preproc.h — AudioPreprocessor（转码 + VAD + RMS + 分帧聚合）C ABI
 *
 * 定位：qwen-asr-core 之上的宿主音频接入层。负责采集侧格式归一（重采样 / 混音）、
 * VAD 推理、RMS 音量、ASR 发送块聚合与输出门控；不承担协议会话与网络 IO。
 *
 * 与 qwen-asr-core 的契约：
 *  - 输出块一律 16 kHz / 单声道 / 裸 s16le，样本数 = audio_frame_ms × 16；
 *    直接喂 qwen_asr_session_feed_pcm_frame()，库不校验帧长。
 *  - 握手期音频由本组件的输出门控（apx_set_emit_gate）暂存：任务态处于
 *    Starting / Streaming 时置 1，其余状态置 0。TaskStarted 之后放行也不会错，
 *    但在 TaskStarting 期放行可复用 qwen-asr-core 的启动缓冲，少一次本地搬运。
 *  - finish_task() 之前必须调用 apx_flush_tail()，库不补零、不自动 flush。
 *  - queue_capacity 属 qwen-asr-core 配置；档位变化时组件发 FRAME_TIER_CHANGED，
 *    由宿主在任务边界写回 audio_frame_ms。
 *
 * 内存契约：
 *  - 事件里的 pcm 指针仅在回调执行期间有效，宿主需延用必须拷贝或移交所有权；
 *  - 除不透明句柄由 apx_free 释放外，本库不导出需宿主释放的堆指针。
 *
 * 线程契约：
 *  - 本库不创建线程，所有接口与回调都在调用方工作线程执行；
 *  - apx_feed_pcm / 回调禁止在设备实时采集回调线程调用；
 *  - 回调内禁止阻塞、操作 UI、重入 feed、释放句柄。
 */
#ifndef AUDIO_PREPROC_H
#define AUDIO_PREPROC_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** ABI 主版本：与 qwen_asr.h 的 QWEN_ASR_ABI_VERSION 独立演进。
 *  v1 布局于 2026-12-04 定稿，**尚未对外发布过任何旧布局**；自首次发布起
 *  只允许在结构体尾部追加字段，既有字段名称/顺序/语义不得改动。
 *
 *  struct_size 兼容规则（三个结构体一致）：
 *  - 库产出的 ApxEvent，struct_size 恒等于库自身的 sizeof(ApxEvent)；
 *  - 宿主调用 apx_get_stats / apx_get_build_info 时须先写 struct_size；
 *    库只写到调用方声明的大小（min(传入值, 库 sizeof)），缺失字段不写，
 *    绝不越过调用方声明的边界；
 *  - 传入 struct_size < 4 视为 ABI 不匹配，返回 2011；
 *  - 传入 struct_size > 库 sizeof 不报错：库只写自己 sizeof 的前缀，尾部保持调用方原值
 *    （这样"宿主头文件比库新"仍是前向兼容场景，不会被误判成 ABI 错误）；
 *  - 传中间尺寸（如 20 字节）时按字节前缀写，落在边界上的 64 位字段可能只有一半有效，
 *    宿主应以 struct_size 判断"可见字段"，不要把半截字段当可用值。
 *
 * 配置项见设计规范 §10；高级项 vad_gate_audio 默认 false，仅在内部调试场景开启。 */
#define APX_ABI_VERSION 1

/** 产品版本（发版号，非 ABI）；与包 VERSION 及 apx_version() 返回值一致。 */
#define APX_VERSION "2.0.4"

/* ---- 错误码（2001–2011 独立段，与 qwen-asr-core 的 1001–1011 不重叠） ---- */
#define APX_OK                        0
#define APX_ERR_INVALID_HANDLE        2001
#define APX_ERR_INVALID_CONFIG        2002
#define APX_ERR_INVALID_STATE         2003
#define APX_ERR_UNSUPPORTED_FORMAT    2004
#define APX_ERR_VAD_BACKEND           2005
#define APX_ERR_RESAMPLER             2006
#define APX_ERR_INTERNAL              2007
#define APX_ERR_ABI_MISMATCH          2011

/* ---- 事件类型 ---- */
typedef enum {
    APX_EVT_AUDIO_BLOCK = 0,   /* 16k/mono/s16le，直接喂 feed_pcm_frame */
    APX_EVT_VAD_SPEECH_START,  /* 语音段开始（已包含 pre-roll） */
    APX_EVT_VAD_SPEECH_END,    /* 语音段结束（已包含 speech_pad） */
    APX_EVT_RMS,               /* 音量，节奏 rms_emit_ms（默认 32 ms） */
    APX_EVT_FRAME_TIER_CHANGED,/* 生效 audio_frame_ms 变化，宿主需同步 ASR 配置 */
    APX_EVT_BACKEND_FALLBACK,  /* 已切至降级 VAD 后端 */
    APX_EVT_GATE_OVERFLOW,     /* 输出门控缓冲溢出，已丢最旧 */
    APX_EVT_FLUSH_COMPLETED,   /* apx_flush_tail 完成：仅表示"本次任务音频已全部交付"，
                                  不是"回调批次结束"。若同一批次随后出现 BACKEND_FALLBACK
                                  或 FRAME_TIER_CHANGED，以其最后一条为准；宿主不得在本回调
                                  内固化下一任务的 ASR 配置（详见规范 §9.10）。 */
} ApxEventType;

/* Route B：后端与档位强绑定——Silero 只允许 128 ms，WebRTC 只允许 100 ms。 */
typedef enum {
    APX_VAD_SILERO = 0,
    APX_VAD_WEBRTC = 1,
    APX_VAD_ENERGY = 2,   /* 内置能量兜底，非规范后端；仅降级/无依赖时出现 */
} ApxVadBackend;

/** 事件载荷：生命周期仅限本次回调。 */
typedef struct {
    uint32_t struct_size;      /* 恒为 sizeof(ApxEvent)；向后兼容用，尾字段只增不改 */
    ApxEventType type;
    const uint8_t* pcm;        /* 仅 APX_EVT_AUDIO_BLOCK 有效；回调返回后失效 */
    size_t pcm_len;            /* 字节数；样本数 = pcm_len / 2 */
    uint64_t begin_sample;     /* 全局 16 kHz 输出域样本索引 */
    uint64_t end_sample;
    uint32_t rms_permille;     /* 0–1000；仅 APX_EVT_RMS 有效 */
    int32_t frame_ms;          /* 当前生效档位 100 / 128（Route B：由后端决定，160 已关闭）。
       注意：100 仅当 WebRTC 适配层接线后才可能出现，见 webrtc_adapter_ready */
    int32_t vad_backend;       /* ApxVadBackend */
    uint64_t dropped_samples;  /* AUDIO_BLOCK：自 reset 起累计；SPEECH_END：本段累计 */
    uint32_t reserved[2];
} ApxEvent;

/** 事件回调；user_data 由宿主透传，库不释放。 */
typedef void (*apx_event_cb)(void* user_data, const ApxEvent* evt);

typedef struct ApxHandle ApxHandle;

/* ---- 版本与自检（不依赖句柄） ---- */
const char* apx_version(void);   /* 语义化版本，静态 NUL 结尾，长期有效 */
int apx_abi_version(void);       /* 本头文件对应 1 */

/* ---- 生命周期 ---- */
ApxHandle* apx_new(void);        /* 失败返回 NULL */
void apx_free(ApxHandle* h);     /* 阻塞；禁止在 UI 线程长等待 */

/* ---- 配置 ---- */
int apx_configure(ApxHandle* h, const char* json_config);
int apx_update_config(ApxHandle* h, const char* json_config); /* 仅 Idle，部分 merge */

/* ---- 回调 ---- */
int apx_set_callback(ApxHandle* h, apx_event_cb cb, void* user_data);

/* ---- 数据入口 ---- */
/**
 * 原始 PCM 输入：任意采样率 / 1–2 声道 / s16le，len 为字节数，可为任意长度。
 * 非阻塞；内部自行累积到对齐边界。不支持的输入格式返回 2004。
 */
int apx_feed_pcm(ApxHandle* h, const uint8_t* data, size_t len);

/**
 * 输出门控：0 = 暂存（握手期 / 任务不可接收），1 = 正常输出。
 * 暂存上限 output_buffer_ms（默认 3000 ms，仅兜底握手抖动；等待时限由宿主的
 * session_connect_deadline_ms 控制，不靠加大容量硬扛），超限 DropOldest 并计数。
 */
int apx_set_emit_gate(ApxHandle* h, int enabled);

/* ---- 尾部与复位 ---- */
/**
 * 输出不足一块的残帧（按实际样本数，不补零），跑完 VAD 状态机并发出 SPEECH_END。
 * 必须在 qwen_asr_session_finish_task() 之前调用。
 */
int apx_flush_tail(ApxHandle* h);

/** 全量清理：重采样相位、对齐残块、门控缓冲、VAD 隐状态、计数器。 */
int apx_reset(ApxHandle* h);

/* ---- 状态与统计 ---- */
typedef struct {
    uint32_t struct_size;      /* in: 调用方先写入 sizeof(ApxStats)（<4 直接返回 2011）；
                                  out: 库自身尺寸。memset 后不写该字段调用 get_stats 会拿到 2011。 */
    uint64_t input_samples;
    uint64_t output_blocks;
    uint64_t vad_frames;
    uint64_t speech_segments;
    uint64_t dropped_input_samples; /* 保留字段：恒为 0，已废弃；不参与任何判定 */
    uint64_t dropped_output_samples;
    uint64_t residual_flushes;
    uint32_t backend_switches;
    uint32_t infer_time_avg_us;
    uint32_t infer_time_p95_us;   /* 最近 256 帧滑动窗口 */
    uint32_t infer_overrun_count; /* 单帧推理超预算次数（偶发不降级，只计数） */
    uint32_t reserved[3];        /* reserved[0] = VAD 推理失败次数（vad_error_count） */
} ApxStats;

/** 句柄级生效参数：宿主据此同步 qwen 的 audio_frame_ms 与时间戳补偿。 */
typedef struct {
    uint32_t struct_size;      /* 恒为 sizeof(ApxEffective)；调用方先写此字段 */
    int32_t  frame_ms;         /* 实际生效的分帧档位（与块样本数严格自洽） */
    int32_t  backend;          /* ApxVadBackend；2 = 内置 Energy 兜底 */
    int32_t  vad_samples;      /* 该后端的推理帧样本数（Silero 512 / WebRTC 320 / Energy 512） */
    int32_t  gated;            /* 1 = 本句柄 vad_gate_audio 生效 */
    int32_t  latency_samples;  /* 重采样群延迟（16 kHz 样本数），换算麦克风时间需减去它 */
    uint32_t reserved[2];
} ApxEffective;

int apx_get_effective(ApxHandle* h, ApxEffective* out);

int apx_get_stats(ApxHandle* h, ApxStats* out);

/* ---- 构建信息（不依赖句柄，进程级只读） ---- */
typedef struct {
    uint32_t struct_size;             /* 恒为 sizeof(ApxBuildInfo) */
    const char* version;              /* 库语义化版本，静态 NUL 结尾 */
    const char* silero_model_source;  /* 实际加载成功的模型来源："embedded" / "external" / "none"（未加载） */
    const char* silero_model_sha256;  /* 实际加载模型的 SHA256（小写十六进制）；未加载为空串 */
    int32_t onnxruntime_available;   /* 1 = 运行期能加载到 ORT（不表示模型已加载成功） */
    int32_t webrtc_available;        /* 1 = 运行期能加载 libfvad（不等于 WebRTC 已接线） */
    int32_t silero_adapter_ready;    /* 1 = 编译期接入且运行期 ORT 可加载（两者缺一即为 0） */
    int32_t webrtc_adapter_ready;    /* 1 = 编译期接入且运行期 libfvad 可加载 */
    uint32_t reserved[4];   /* [0] 已满足的 ORT API 版本（0=不满足）；[1]=1 表示本进程确有 Silero 会话建起来过 */
} ApxBuildInfo;

/**
 * 诊断出口：宿主启动时调用一次，决定 UI 是否提示"语音检测已降级"。
 * 字符串生命周期与库相同，宿主不得释放。
 */
int apx_get_build_info(ApxBuildInfo* out);

#ifdef __cplusplus
}
#endif

#endif /* AUDIO_PREPROC_H */
