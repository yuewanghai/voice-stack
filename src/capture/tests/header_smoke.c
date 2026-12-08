/**
 * header_smoke.c — 只做一件事：证明两个头文件自洽、能被 C 和 C++ 编译、
 * 且 7+7 个符号的签名互相不打架。
 *
 * 不链接、不运行。实现落地后把它升级成 examples/pw_demo.c 的骨架。
 *
 *   gcc -std=c11 -Wall -Wextra -Werror -I include -fsyntax-only header_smoke.c
 *   g++ -std=c++17 -Wall -Wextra -Werror -I include -fsyntax-only header_smoke.cpp
 */
#include "qwen_asr.h"
#include "qwen_capture.h"

/* 9 个符号逐个取地址，任何签名漂移都会在 -Werror 下爆出来 */

#include <stdio.h>

/* ---- 回调签名必须能直接赋给函数指针，不能靠隐式转换 ---- */

static void on_snapshot(void *ud, const char *snapshot, size_t len)
{
    (void)ud;
    /* 关键：不是 NUL 结尾，必须按 len 读 */
    if (snapshot && len) {
        printf("%.*s\n", (int)len, snapshot);
    }
}

static void on_log(void *ud, int level, const char *msg, size_t len)
{
    (void)ud;
    printf("[%d] %.*s\n", level, (int)len, msg ? msg : "");
}

int header_smoke(void)
{
    qwen_asr *asr = NULL;
    qwen_capture *cap = NULL;
    char buf[2048];
    size_t len;
    int rc;

    /* ---- 版本 ---- */
    const char *ver = qwen_asr_version();
    int abi = qwen_asr_abi_version();
    if (!ver || abi != QWEN_ASR_ABI_VERSION || QWEN_CAPTURE_ABI_VERSION != 4) {
        return -1;
    }

    /* ---- ASR 9 符号 ---- */
    rc = qwen_asr_create(NULL, on_snapshot, on_log, NULL, &asr);
    if (rc != QWEN_ASR_OK) {
        return rc;
    }

    rc = qwen_asr_dispatch(asr, "{\"cmd\":\"start\"}", 15);
    if (rc != QWEN_ASR_OK && rc != QWEN_ASR_ERR_INVALID_STATE) {
        return rc;
    }

    /* bytes 是总字节数；3200 = 100ms @ 16k/mono/s16 */
    rc = qwen_asr_feed_pcm(asr, buf, 3200);
    (void)rc;

    len = sizeof(buf);
    rc = qwen_asr_stats(asr, buf, &len);
    (void)rc;

    /* ---- capture 9 符号 ---- */
    rc = qwen_capture_create(NULL, &cap);
    if (rc != QWEN_CAPTURE_OK && rc != QWEN_CAPTURE_ERR_UNAVAILABLE) {
        return rc;
    }
    if (cap) {
        rc = qwen_capture_bind(cap, asr);
        (void)rc;

        rc = qwen_capture_route(cap, asr);
        (void)rc;

        rc = qwen_capture_begin(cap, "dictation");
        (void)rc;

        rc = qwen_capture_set_active(cap, 0);
        (void)rc;

        len = sizeof(buf);
        rc = qwen_capture_stats(cap, buf, &len);
        (void)rc;

        rc = qwen_capture_end(cap);
        (void)rc;

        rc = qwen_capture_trim_idle(cap, 1000);
        (void)rc;

        rc = qwen_capture_suspend(cap);
        (void)rc;

        rc = qwen_capture_resume(cap);
        (void)rc;

        qwen_capture_destroy(cap);
    }

    /* 3.0.6 类型名仍可用 */
    QwenAsrSession *alias = asr;
    (void)alias;

    qwen_asr_destroy(asr);
    return 0;
}

int main(void)
{
    return header_smoke();
}
