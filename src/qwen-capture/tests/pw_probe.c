/*
 * pw_probe.c — 真实设备冒烟（不需要 ASR 库）
 *
 * 用一个就地实现的 `qwen_asr_feed_pcm`（靠 --export-dynamic 进全局符号表）冒充 ASR，
 * 让采集层真的去开麦、协商、重采样、喂帧。验的是"管道通不通"，不是识别效果。
 *
 * 编译：
 *   gcc -std=c11 -O2 pw_probe.c -I include -I ../qwen-asr-core/include \
 *       -L target/release -lqwen_capture -Wl,--export-dynamic -o /tmp/pw_probe
 * 运行：
 *   XDG_RUNTIME_DIR=/run/user/1000 LD_LIBRARY_PATH=target/release /tmp/pw_probe 2.5
 */

#define _DEFAULT_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "qwen_capture.h"

static int g_dummy_asr;
static long g_calls = 0;
static long g_bytes = 0;
static int g_first_rc = -1;

/* 冒充 ASR 4.0 的喂帧入口：全部接受，只记账。 */
int qwen_asr_feed_pcm(qwen_asr *h, const void *pcm, size_t bytes)
{
    (void)h;
    (void)pcm;
    if (g_first_rc < 0)
        g_first_rc = 0;
    g_calls++;
    g_bytes += (long)bytes;
    return 0;
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

int main(int argc, char **argv)
{
    double secs = argc > 1 ? atof(argv[1]) : 2.5;

    qwen_capture *cap = NULL;
    int rc = qwen_capture_create(NULL, &cap);
    if (rc != 0) {
        fprintf(stderr, "create rc=%d\n", rc);
        return 1;
    }
    printf("abi=%d  create=ok\n", qwen_capture_abi_version());

    rc = qwen_capture_bind(cap, (qwen_asr *)(void *)&g_dummy_asr);
    if (rc != 0) {
        fprintf(stderr, "bind rc=%d\n", rc);
        return 1;
    }

    long t0 = now_ms();
    rc = qwen_capture_begin(cap, "probe");
    printf("begin rc=%d  (%ld ms)\n", rc, now_ms() - t0);
    if (rc != 0) {
        char buf[512];
        size_t len = sizeof buf;
        qwen_capture_stats(cap, buf, &len);
        printf("stats=%s\n", buf);
        return 2;
    }

    long total = (long)(secs * 1000);
    long paused_at = -1, resumed_at = -1;
    for (long t = 0; t < total; t += 100) {
        usleep(100000);
        /* 中途模拟一次焦点丢失：1/3 处暂停 400 ms，再恢复 */
        if (paused_at < 0 && t >= total / 3) {
            qwen_capture_set_active(cap, 0);
            paused_at = t;
            printf("[%5ld ms] set_active(0)\n", t);
        }
        if (resumed_at < 0 && paused_at >= 0 && t >= paused_at + 400) {
            qwen_capture_set_active(cap, 1);
            resumed_at = t;
            printf("[%5ld ms] set_active(1)\n", t);
        }
    }

    char buf[1024];
    size_t len = sizeof buf;
    qwen_capture_stats(cap, buf, &len);
    printf("stats before end: %s\n", buf);

    qwen_capture_end(cap);
    qwen_capture_destroy(cap);

    printf("\n=== 汇总 ===\n");
    printf("feed 调用        %ld 次\n", g_calls);
    printf("feed 总字节      %ld (= %.1f ms @16k/mono/s16)\n", g_bytes,
           (double)g_bytes / 32.0);
    printf("平均每次调用间隔 %.1f ms\n", g_calls > 1 ? (double)total / g_calls : 0.0);
    if (g_bytes == 0)
        printf("!! 一个字节都没喂进来\n");
    return g_bytes > 0 ? 0 : 3;
}
