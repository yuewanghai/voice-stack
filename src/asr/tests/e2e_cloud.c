/* 4.0 端到端：真麦克风数据的替代品——把 16k/mono/S16 的 WAV 裸流按实时节奏喂进去，
 * 走真云端、真会话层，最后看快照里的 committed_tail。
 *
 * 用法：QASR_SNAP_OUT=/tmp/snaps.jsonl QWEN_ASR_API_KEY=... ./e2e_cloud <raw> <秒> [task]
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "qwen_asr.h"

static FILE *out;
static int ended = 0;
static int failed = 0;
static int streaming = 0;

static void on_snapshot(void *ud, const char *snapshot, size_t len) {
    (void)ud;
    if (out) {
        fwrite(snapshot, 1, len, out);
        fputc('\n', out);
        fflush(out);
    }
    if (strstr(snapshot, "\"state\":\"streaming\"") != NULL) streaming = 1;
    if (strstr(snapshot, "\"ended_seq\":0") == NULL) ended = 1;
    if (strstr(snapshot, "\"state\":\"failed\"") != NULL) failed = 1;
}

static void on_log(void *ud, int level, const char *msg, size_t len) {
    (void)ud;
    if (level >= 2) {
        fprintf(stderr, "[log %d] %.*s\n", level, (int)len, msg);
    }
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000L * 1000L };
    nanosleep(&ts, NULL);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "用法: e2e_cloud <raw16k> <秒> [task]\n");
        return 2;
    }
    const char *raw_path = argv[1];
    double seconds = atof(argv[2]);
    const char *task = argc > 3 ? argv[3] : "e2e";

    const char *key = getenv("QWEN_ASR_API_KEY");
    if (!key || !*key) {
        fprintf(stderr, "缺 QWEN_ASR_API_KEY\n");
        return 2;
    }
    out = fopen(getenv("QASR_SNAP_OUT") ? getenv("QASR_SNAP_OUT") : "/tmp/snaps.jsonl", "w");
    if (!out) {
        perror("open snaps");
        return 2;
    }

    qwen_asr *h = NULL;
    char cfg[512];
    snprintf(cfg, sizeof cfg,
             "{\"api_key\":\"%s\",\"endpoint\":\"wss://dashscope.aliyuncs.com/api-ws/v1/inference\","
             "\"debug\":{\"uplink_frame_ms\":128}}",
             key);
    if (qwen_asr_create(cfg, on_snapshot, on_log, NULL, &h) != 0 || !h) {
        fprintf(stderr, "create 失败\n");
        return 1;
    }

    FILE *f = fopen(raw_path, "rb");
    if (!f) {
        perror("open raw");
        return 1;
    }

    char cmd[160];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"start\",\"task\":{\"name\":\"%s\"},\"lease_ms\":3000}", task);
    int rc = qwen_asr_dispatch(h, cmd, strlen(cmd));
    printf("start rc=%d\n", rc);
    if (rc != 0) return 1;

    /* 等 streaming 再喂，避免握手期音频全压在启动缓冲里（那也能工作，但不是我们要测的路径） */
    for (int i = 0; i < 200 && !streaming && !failed; i++) sleep_ms(10);
    printf("streaming=%d failed=%d\n", streaming, failed);
    if (!streaming) {
        qwen_asr_destroy(h);
        fclose(out);
        return 1;
    }

    uint8_t buf[3200]; /* 100 ms */
    long long total = 0;
    int chunks = 0;
    int last_rc = 0;
    while (1) {
        size_t n = fread(buf, 1, sizeof buf, f);
        if (n == 0) break;
        rc = qwen_asr_feed_pcm(h, buf, n);
        if (rc != 0) last_rc = rc;
        total += (long long)n;
        chunks++;
        if ((double)total / 32000.0 >= seconds) break;
        sleep_ms(100);
        /* 续租，UI 的 1 s 定时器在这是 100 ms 一次，多续几次不影响 */
        if (chunks % 10 == 0) {
            rc = qwen_asr_dispatch(h, "{\"cmd\":\"lease\"}", strlen("{\"cmd\":\"lease\"}"));
            if (rc != 0) printf("lease rc=%d\n", rc);
        }
    }
    fclose(f);
    printf("fed %.2f s / %d 块, last_feed_rc=%d\n", (double)total / 32000.0, chunks, last_rc);

    rc = qwen_asr_dispatch(h, "{\"cmd\":\"stop\"}", strlen("{\"cmd\":\"stop\"}"));
    printf("stop rc=%d\n", rc);

    for (int i = 0; i < 500 && !ended && !failed; i++) sleep_ms(10);
    printf("ended=%d failed=%d\n", ended, failed);

    qwen_asr_destroy(h);
    fclose(out);
    return ended ? 0 : 1;
}
