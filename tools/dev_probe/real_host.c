/* 真机宿主替身：把「采集层 + ASR」按 UI 的真实调用顺序串起来，用来在没有 UI 的情况下
 * 验证两模块联动。调用序列严格照 UI 契约：
 *
 *   begin → set_active(1) → dispatch(start) → 每秒 lease → … → dispatch(stop) → set_active(0) → end
 *
 * 与 e2e_device.c 的区别：这个程序会续租、会打印每帧快照文本、会每秒打两份 stats，
 * 更接近真实宿主；它不负责生成音频，音频来自真实麦克风。
 *
 * 用法：
 *   QWEN_ASR_API_KEY=... QASR_ENDPOINT=wss://... ./real_host <秒> [task]
 * 环境：
 *   QASR_SNAP_OUT  快照 JSONL 落盘（可选）
 */
#include <dlfcn.h>
#include <pthread.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "qwen_asr.h"
#include "qwen_capture.h"

static FILE *g_out;
static volatile int g_ended;
static volatile int g_failed;
static volatile int g_streaming;
static int g_snap_n;
static uint64_t g_t_start;
static char g_last_snap[4096];

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000L * 1000L};
    nanosleep(&ts, NULL);
}

/* 从快照里抠一个字符串字段；只处理这一层需要的几个键，够诊断用。 */
static int pick(const char *json, const char *key, char *out, size_t cap) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (!p) return 0;
    p += strlen(pat);
    const char *e = strchr(p, '"');
    if (!e) return 0;
    size_t n = (size_t)(e - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = 0;
    return 1;
}

static void on_snapshot(void *ud, const char *json, size_t len) {
    (void)ud;
    if (len >= sizeof g_last_snap) len = sizeof g_last_snap - 1;
    memcpy(g_last_snap, json, len);
    g_last_snap[len] = 0;
    g_snap_n++;

    char state[32] = "?", composing[1024] = "", tail[1400] = "";
    pick(json, "state", state, sizeof state);
    pick(json, "text", composing, sizeof composing); /* composing.text */
    pick(json, "committed_tail", tail, sizeof tail);

    if (strcmp(state, "streaming") == 0) g_streaming = 1;
    if (strcmp(state, "failed") == 0) g_failed = 1;
    if (strcmp(state, "idle") == 0 && strstr(json, "\"ended_seq\":0") == NULL) g_ended = 1;

    if (g_out) {
        fwrite(json, 1, len, g_out);
        fputc('\n', g_out);
        fflush(g_out);
    }
    /* 只在文本/状态有变化时打印，避免把终端刷爆 */
    static char prev[2048];
    char line[2048];
    snprintf(line, sizeof line, "state=%-10s composing=\"%s\" tail=%.*s", state, composing,
             (int)(sizeof line - 128), tail);
    if (strcmp(line, prev) != 0) {
        printf("  [snap %d +%llums] %s\n", g_snap_n,
               (unsigned long long)(now_ms() - g_t_start), line);
        fflush(stdout);
        snprintf(prev, sizeof prev, "%s", line);
    }
}

static void on_log(void *ud, int level, const char *msg, size_t len) {
    (void)ud;
    if (level >= 2) fprintf(stderr, "  [asr warn] %.*s\n", (int)len, msg);
}

static void *lease_thread(void *arg) {
    qwen_asr *h = arg;
    // 故障注入：模拟 UI 事件循环已死、不再续租。
    if (getenv("QASR_NO_LEASE")) return NULL;
    while (!g_ended && !g_failed) {
        const char *lease = "{\"cmd\":\"lease\"}";
        qwen_asr_dispatch(h, lease, strlen(lease));
        sleep_ms(1000);
    }
    return NULL;
}

static void dump_stats(qwen_asr *h, qwen_capture *cap) {
    char buf[1024];
    size_t len = sizeof buf;
    if (qwen_asr_stats(h, buf, &len) == 0) printf("  [asr] %s\n", buf);

    len = sizeof buf;
    if (qwen_capture_stats(cap, buf, &len) == 0) printf("  [cap] %s\n", buf);
    fflush(stdout);
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 10;
    const char *task = argc > 2 ? argv[2] : "dev1";
    const char *key = getenv("QWEN_ASR_API_KEY");
    const char *ep = getenv("QASR_ENDPOINT");
    if (!key || !*key) {
        fprintf(stderr, "QWEN_ASR_API_KEY 为空\n");
        return 2;
    }
    if (!ep || !*ep) ep = "wss://dashscope.aliyuncs.com/api-ws/v1/inference";

    const char *snap_out = getenv("QASR_SNAP_OUT");
    if (snap_out && *snap_out) {
        g_out = fopen(snap_out, "a");
        if (!g_out) fprintf(stderr, "打不开 %s\n", snap_out);
    }

    char cfg[1024];
    char ping[64] = "";
    const char *ping_ms = getenv("QASR_PING_MS");
    if (ping_ms && *ping_ms)
        snprintf(ping, sizeof ping, "\"ping_interval_ms\":%s,\"pong_timeout_ms\":8000,", ping_ms);
    snprintf(cfg, sizeof cfg,
             "{\"api_key\":\"%s\",\"endpoint\":\"%s\","
             "\"model\":\"qwen-audio-3.1-asr-flash-message\",%s"
             "\"lease_ttl_ms\":3000,\"debug\":{\"uplink_frame_ms\":128}}",
             key, ep, ping);

    qwen_asr *h = NULL;
    g_t_start = now_ms(); /* create 阶段就可能有首帧快照，先定基准 */
    { struct timespec rt; clock_gettime(CLOCK_REALTIME, &rt);
      fprintf(stderr, "[t0] epoch_ms=%llu\n", (unsigned long long)rt.tv_sec * 1000ULL + (unsigned long long)(rt.tv_nsec / 1000000)); }
    int rc = qwen_asr_create(cfg, on_snapshot, on_log, NULL, &h);
    if (rc != 0) {
        fprintf(stderr, "qwen_asr_create rc=%d\n", rc);
        return 1;
    }

    qwen_capture *cap = NULL;
    rc = qwen_capture_create(
        "{\"ring_ms\":1024,\"preroll_ms\":320,\"resampler\":\"sw\","
        "\"target_rate\":16000,\"target_channels\":1,\"target_format\":\"s16\"}",
        &cap);
    if (rc != 0) {
        fprintf(stderr, "qwen_capture_create rc=%d\n", rc);
        return 1;
    }
    rc = qwen_capture_bind(cap, h);
    if (rc != 0) {
        fprintf(stderr, "bind rc=%d（两边 .so 是否都在 LD_LIBRARY_PATH？）\n", rc);
        return 1;
    }

    printf("begin…\n");
    rc = qwen_capture_begin(cap, task);
    if (rc != 0) {
        fprintf(stderr, "begin rc=%d（2001 无设备 / 2002 无权限）\n", rc);
        return 1;
    }
    printf("set_active(1)…\n");
    qwen_capture_set_active(cap, 1);

    printf("start…\n");
    rc = qwen_asr_dispatch(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"dev-host\"}}",
                           strlen("{\"cmd\":\"start\",\"task\":{\"name\":\"dev-host\"}}"));
    if (rc != 0) {
        fprintf(stderr, "start rc=%d\n", rc);
        return 1;
    }

    pthread_t lease;
    pthread_create(&lease, NULL, lease_thread, h);

    uint64_t t0 = g_t_start;
    int last_stats = 0;
    printf(">>> 录音 %d 秒，请现在开始说话 <<<\n", seconds);
    fflush(stdout);
    while ((int)(now_ms() - t0) < seconds * 1000 && !g_failed) {
        int elapsed = (int)(now_ms() - t0) / 1000;
        if (elapsed >= last_stats + 1) {
            last_stats = elapsed;
            dump_stats(h, cap);
        }
        sleep_ms(50);
    }

    printf("stop +%llums…\n", (unsigned long long)(now_ms() - g_t_start));
    /* 真 UI 的松键顺序：先 end（含 tail 收尾），再 stop，尾音才有机会进任务。
       tail 期间 active 必须保持 1，否则 RT 回调直接丢帧，tail 等于没开。 */
    dump_stats(h, cap);
    if (getenv("QASR_TAIL_ACTIVE0")) qwen_capture_set_active(cap, 0);
    qwen_capture_end(cap);
    dump_stats(h, cap);
    qwen_asr_dispatch(h, "{\"cmd\":\"stop\"}", strlen("{\"cmd\":\"stop\"}"));
    qwen_capture_set_active(cap, 0);

    /* 等 task-finished 回 idle，最多 2.5 s（宽限 1.5 s + 余量） */
    uint64_t ts = now_ms();
    while (!g_ended && (int)(now_ms() - ts) < 2500) sleep_ms(20);
    printf("结束：snapshots=%d streaming=%d ended=%d failed=%d\n", g_snap_n, g_streaming,
           g_ended, g_failed);

    qwen_capture_destroy(cap);
    qwen_asr_destroy(h);
    if (g_out) fclose(g_out);
    return (g_streaming && g_ended && !g_failed) ? 0 : 1;
}
