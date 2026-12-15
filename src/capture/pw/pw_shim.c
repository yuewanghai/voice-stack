/*
 * pw_shim.c — PipeWire 采集垫片
 *
 * 为什么存在：Rust 侧只需要"开麦 → 拿到 float 单声道帧"这一个动作，而 PipeWire 的
 * `pw_stream_events` / `spa_buffer` / `spa_pod` 布局全在 C 头文件里。与其手抄结构体，
 * 不如让 C 编译期去对（版本一变就编译报错，而不是运行时踩脏内存）。
 *
 * 职责边界（与本库整体一致）：
 *   - 负责：建 thread loop / context / core / stream、协商格式、把缓冲解成 f32 单声道、
 *           在 RT 线程里回调 Rust
 *   - 不负责：重采样（Rust 侧调 soxr）、ring、喂 ASR、状态机
 *
 * 格式策略：**请求 F32 + 单声道 + 不指定采样率**。
 *   - 不指定采样率 → 拿到设备原生率（44.1k/48k/96k），由我们自己的 soxr 降采样；
 *     如果指定 48k，graph 会先替我们转一次，等于把"谁在转"又交回系统。
 *   - 单声道 → 交给 graph 下混（下混不是重采样，无损于我们关心的频段）；
 *     万一它还是给了多声道，这里也做了下混兜底。
 *   - F32 → 我们的 soxr 本来就吃 f32，省一次整数转换。
 *
 * 线程模型：`pw_thread_loop` 自建一条线程；process 回调在该线程上跑
 * （PW_STREAM_FLAG_RT_PROCESS）。回调里不 malloc、不加锁、不打印。
 */

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/raw.h>
#include <spa/param/audio/raw-utils.h>

#include "pw_shim.h"

#define MONO_CAP 16384 /* f32 单声道暂存：覆盖 48k 下 341 ms 的 quantum，绰绰有余 */

struct shim {
    struct pw_thread_loop *tl;
    struct pw_context *ctx;
    struct pw_core *core;
    struct pw_stream *stream;
    struct spa_hook listener;

    pwshim_cb cb;          /* Rust 侧回调 */
    void *ud;

    volatile int rate;     /* 协商出的采样率，0 = 还没协商完 */
    volatile int channels;
    volatile int fmt;      /* spa_audio_format，仅诊断 */
    volatile int state;    /* pw_stream_state */
    volatile int running;

    char err[256];         /* 最近一次错误，state_changed 写入 */
    unsigned long long callbacks;
    unsigned long long missed;     /* dequeue 拿不到 buffer：RT 侧掉队 */
    unsigned long long overflow;   /* 单次帧数超过 MONO_CAP，丢弃 */

    float mono[MONO_CAP];
};

static struct shim g;

static void set_err(const char *msg)
{
    if (msg == NULL)
        return;
    snprintf(g.err, sizeof(g.err), "%s", msg);
}

static void on_state_changed(void *data, enum pw_stream_state old,
                             enum pw_stream_state state, const char *error)
{
    (void)data;
    (void)old;
    g.state = (int)state;
    if (state == PW_STREAM_STATE_ERROR && error != NULL)
        set_err(error);
}

static void on_param_changed(void *data, uint32_t id, const struct spa_pod *param)
{
    (void)data;
    if (param == NULL || id != SPA_PARAM_Format)
        return;

    struct spa_audio_info_raw info;
    memset(&info, 0, sizeof(info));
    if (spa_format_audio_raw_parse(param, &info) < 0) {
        set_err("spa_format_audio_raw_parse 失败");
        return;
    }
    g.rate = (int)info.rate;
    g.channels = (int)info.channels;
    g.fmt = (int)info.format;
}

static void on_process(void *data)
{
    struct shim *s = data;
    struct pw_buffer *b = pw_stream_dequeue_buffer(s->stream);
    if (b == NULL) {
        s->missed++;
        return;
    }

    struct spa_buffer *sb = b->buffer;
    struct spa_data *d = &sb->datas[0];
    uint8_t *base = d->data;
    struct spa_chunk *ch = d->chunk;

    if (base == NULL || ch == NULL || ch->size == 0) {
        pw_stream_queue_buffer(s->stream, b);
        return;
    }

    /* 只认 F32：我们请求的就是它。真给了别的格式说明协商没按约定走，
     * 宁可记错误并丢这段，也不要拿 float 去解释 s16 缓冲——那会输出噪声。 */
    if (s->fmt != SPA_AUDIO_FORMAT_F32) {
        set_err("协商到的不是 F32，垫片拒绝解释该缓冲区");
        pw_stream_queue_buffer(s->stream, b);
        return;
    }

    uint32_t nch = (uint32_t)(s->channels > 0 ? s->channels : 1);
    uint32_t stride = ch->stride ? (uint32_t)ch->stride : (uint32_t)sizeof(float) * nch;
    size_t frames = ch->size / stride;
    if (frames > MONO_CAP) {
        s->overflow += frames;
        pw_stream_queue_buffer(s->stream, b);
        return;
    }
    if (frames == 0) {
        pw_stream_queue_buffer(s->stream, b);
        return;
    }

    const uint8_t *p = base + ch->offset;
    float *out = s->mono;
    if (nch == 1) {
        memcpy(out, p, frames * sizeof(float));
    } else {
        for (size_t i = 0; i < frames; i++) {
            const float *src = (const float *)(p + i * stride);
            float acc = 0.0f;
            for (uint32_t c = 0; c < nch; c++)
                acc += src[c];
            out[i] = acc / (float)nch;
        }
    }

    s->callbacks++;
    if (s->cb.on_pcm != NULL)
        s->cb.on_pcm(s->cb.ud, out, (unsigned)frames, (unsigned)s->rate);

    pw_stream_queue_buffer(s->stream, b);
}

static const struct pw_stream_events stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .process = on_process,
};

#define PWSHIM_TARGET_LEN 256

static volatile int g_target_lost_flag;
static volatile uint32_t g_target_id;
static char g_target[PWSHIM_TARGET_LEN];

static int target_matches_registry(uint32_t id, const struct spa_dict *props)
{
    if (g_target[0] == '\0')
        return 0;

    if (props != NULL) {
        const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        if (name != NULL && strcmp(name, g_target) == 0)
            return 1;

        const char *serial = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL);
        if (serial != NULL && strcmp(serial, g_target) == 0)
            return 1;
    }

    /* 兼容数字目标：PipeWire 现在把数字解释为 object.serial；旧调用方可能传 global id。
     * 注册表回调里的 id 是 global id，因此这里额外按 id 匹配，保证拔插检测仍有效。 */
    char *end = NULL;
    unsigned long numeric = strtoul(g_target, &end, 10);
    if (end != g_target && end != NULL && *end == '\0' && numeric == id)
        return 1;

    return 0;
}

static void on_registry_global(void *data, uint32_t id, uint32_t perm, const char *type,
                               uint32_t version, const struct spa_dict *props)
{
    (void)data; (void)perm; (void)type; (void)version;
    if (g_target_id == 0 && target_matches_registry(id, props))
        g_target_id = id;
}

static void on_registry_global_remove(void *data, uint32_t id)
{
    (void)data;
    if (g_target_id != 0 && id == g_target_id) {
        g_target_lost_flag = 1;
        g_target_id = 0;
    }
}

static const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = on_registry_global,
    .global_remove = on_registry_global_remove,
};

int pwshim_target_lost(void)
{
    return g_target_lost_flag ? 1 : 0;
}

int pwshim_start(const char *name, const char *target, pwshim_cb cb, int *out_err)
{
    memset(&g, 0, sizeof(g));
    g.cb = cb;
    g.state = PW_STREAM_STATE_UNCONNECTED;
    if (out_err)
        *out_err = 0;

    pw_init(NULL, NULL);

    g.tl = pw_thread_loop_new("qwen-capture", NULL);
    if (g.tl == NULL) {
        set_err("pw_thread_loop_new 失败");
        goto fail;
    }
    if (pw_thread_loop_start(g.tl) < 0) {
        set_err("pw_thread_loop_start 失败");
        goto fail;
    }

    pw_thread_loop_lock(g.tl);

    g.ctx = pw_context_new(pw_thread_loop_get_loop(g.tl), NULL, 0);
    if (g.ctx == NULL) {
        pw_thread_loop_unlock(g.tl);
        set_err("pw_context_new 失败（没有 PipeWire 服务？）");
        goto fail;
    }
    g.core = pw_context_connect(g.ctx, NULL, 0);
    if (g.core == NULL) {
        pw_thread_loop_unlock(g.tl);
        set_err("pw_context_connect 失败");
        goto fail;
    }

    g_target_lost_flag = 0;
    g_target_id = 0;
    g_target[0] = '\0';
    if (target != NULL && target[0] != '\0')
        snprintf(g_target, sizeof(g_target), "%s", target);

    struct pw_registry *reg = pw_core_get_registry(g.core, PW_VERSION_REGISTRY, 0);
    if (reg != NULL) {
        static struct spa_hook reg_hook;
        pw_registry_add_listener(reg, &reg_hook, &registry_events, NULL);
    }

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Communication",
        PW_KEY_NODE_NAME, name ? name : "qwen-capture",
        NULL);
    /*
     * 显式钉住目标节点，不靠 AUTOCONNECT 跟随默认源：
     * 跟随默认源时，设备拔掉后 PipeWire 会把流悄悄挪到下一个默认源，
     * 流状态一直是 running，采集层永远看不到 1014。
     */
    const int pinned = (target && *target);
    if (pinned)
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, target);
    g.stream = pw_stream_new(g.core, name ? name : "qwen-capture", props);
    if (g.stream == NULL) {
        pw_thread_loop_unlock(g.tl);
        set_err("pw_stream_new 失败");
        goto fail;
    }
    pw_stream_add_listener(g.stream, &g.listener, &stream_events, &g);

    struct spa_audio_info_raw info;
    memset(&info, 0, sizeof(info));
    info.format = SPA_AUDIO_FORMAT_F32;
    info.channels = 1;      /* 下混交给 graph */
    info.rate = 0;          /* 不指定：要设备原生率 */

    uint8_t pod_buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);
    if (params[0] == NULL) {
        pw_thread_loop_unlock(g.tl);
        set_err("spa_format_audio_raw_build 失败");
        goto fail;
    }

    /* AUTOCONNECT 仍要开：不开的话没有会话管理器帮我们 link，流会一直没数据。 */
    int rc = pw_stream_connect(g.stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                               PW_STREAM_FLAG_AUTOCONNECT |
                                   PW_STREAM_FLAG_MAP_BUFFERS |
                                   PW_STREAM_FLAG_RT_PROCESS,
                               params, 1);
    if (rc < 0) {
        pw_thread_loop_unlock(g.tl);
        set_err("pw_stream_connect 失败（没有可用输入设备？）");
        goto fail;
    }

    pw_thread_loop_unlock(g.tl);
    g.running = 1;
    return 0;

fail:
    if (out_err)
        *out_err = g.err[0] ? -1 : -2;
    pwshim_stop();
    return -1;
}

void pwshim_stop(void)
{
    g.running = 0;
    if (g.tl != NULL) {
        pw_thread_loop_lock(g.tl);
        if (g.stream != NULL) {
            pw_stream_disconnect(g.stream);
            pw_stream_destroy(g.stream);
            g.stream = NULL;
        }
        if (g.core != NULL) {
            pw_context_destroy(g.ctx);
            g.core = NULL;
            g.ctx = NULL;
        }
        pw_thread_loop_unlock(g.tl);
        pw_thread_loop_stop(g.tl);
        pw_thread_loop_destroy(g.tl);
        g.tl = NULL;
    }
    g.rate = 0;
    g.channels = 0;
    g.fmt = 0;
    g.state = PW_STREAM_STATE_UNCONNECTED;
}

int pwshim_rate(void) { return g.rate; }
int pwshim_channels(void) { return g.channels; }
int pwshim_format(void) { return g.fmt; }
int pwshim_state(void) { return g.state; }
const char *pwshim_error(void) { return g.err; }
unsigned long long pwshim_callbacks(void) { return g.callbacks; }
unsigned long long pwshim_missed(void) { return g.missed; }
unsigned long long pwshim_overflow(void) { return g.overflow; }
