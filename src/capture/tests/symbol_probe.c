/**
 * symbol_probe.c — 18 个符号的空实现，只为验证两件事：
 *   1. 头文件里的签名能被真实定义出来（没有不可实现的声明）
 *   2. 编译出的 .so 恰好导出 9 + 9 个符号，不多不少
 *
 * 不是产品代码，不进构建。Rust 实现落地后删除。
 *
 *   gcc -shared -fPIC -I include -o /tmp/libqwen_asr.so.4 symbol_probe.c -Wl,--version-script=...
 *   nm -D --defined-only /tmp/libqwen_asr.so.4 | grep -c " T qwen_asr"
 */
#include "qwen_asr.h"
#include "qwen_capture.h"

/* ---- ASR 9 ---- */

const char *qwen_asr_version(void) { return QWEN_ASR_VERSION; }

int qwen_asr_abi_version(void) { return QWEN_ASR_ABI_VERSION; }

int qwen_asr_create(const char *cfg_json, qwen_asr_snapshot_cb snapshot_cb,
                    qwen_asr_log_cb log_cb, void *ud, qwen_asr **out)
{
    (void)cfg_json; (void)snapshot_cb; (void)log_cb; (void)ud;
    if (!out) return QWEN_ASR_ERR_INVALID_HANDLE;
    *out = NULL;
    return QWEN_ASR_ERR_INTERNAL;
}

void qwen_asr_destroy(qwen_asr *h) { (void)h; }

int qwen_asr_dispatch(qwen_asr *h, const char *json, size_t len)
{
    (void)h; (void)json; (void)len;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_asr_feed_pcm(qwen_asr *h, const void *pcm, size_t bytes)
{
    (void)h; (void)pcm; (void)bytes;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_asr_stats(qwen_asr *h, char *buf, size_t *len)
{
    (void)h; (void)buf; (void)len;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_asr_subscribe(qwen_asr *h, qwen_asr_snapshot_cb cb, void *ud)
{
    (void)h; (void)cb; (void)ud;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_asr_unsubscribe(qwen_asr *h, int id)
{
    (void)h; (void)id;
    return QWEN_ASR_ERR_INTERNAL;
}

/* ---- capture 9 ---- */

int qwen_capture_abi_version(void) { return QWEN_CAPTURE_ABI_VERSION; }

int qwen_capture_create(const char *cfg_json, qwen_capture **out)
{
    (void)cfg_json;
    if (!out) return QWEN_ASR_ERR_INVALID_HANDLE;
    *out = NULL;
    return QWEN_ASR_ERR_INTERNAL;
}

void qwen_capture_destroy(qwen_capture *cap) { (void)cap; }

int qwen_capture_bind(qwen_capture *cap, qwen_asr *asr)
{
    (void)cap; (void)asr;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_capture_route(qwen_capture *cap, qwen_asr *asr)
{
    (void)cap; (void)asr;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_capture_begin(qwen_capture *cap, const char *task)
{
    (void)cap; (void)task;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_capture_end(qwen_capture *cap)
{
    (void)cap;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_capture_set_active(qwen_capture *cap, int active)
{
    (void)cap; (void)active;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_capture_trim_idle(qwen_capture *cap, int keep_ms)
{
    (void)cap; (void)keep_ms;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_capture_suspend(qwen_capture *cap)
{
    (void)cap;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_capture_resume(qwen_capture *cap)
{
    (void)cap;
    return QWEN_ASR_ERR_INTERNAL;
}

int qwen_capture_stats(qwen_capture *cap, char *buf, size_t *len)
{
    (void)cap; (void)buf; (void)len;
    return QWEN_ASR_ERR_INTERNAL;
}
