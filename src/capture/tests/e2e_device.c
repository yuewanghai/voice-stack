/* 全链路：真麦克风 → qwen-capture（PipeWire + soxr + ring）→ qwen-asr 4.0 → 云端。
 *
 * 不绑浏览器、不绑输入法，纯 C 侧把两个库串起来，验证"采集层单向依赖 ASR"这条契约。
 *
 * 用法：
 *   XDG_RUNTIME_DIR=/run/user/1000 QWEN_ASR_API_KEY=... ./e2e_device <秒> [task]
 * 环境：
 *   QASR_SNAP_OUT 快照落盘路径
 */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "qwen_asr.h"
#include "qwen_capture.h"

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
    if (strstr(snapshot, "\"state\":\"failed\"") != NULL) failed = 1;
    if (strstr(snapshot, "\"state\":\"idle\"") != NULL &&
        strstr(snapshot, "\"ended_seq\":0") == NULL) {
        ended = 1;
    }
}

static void on_log(void *ud, int level, const char *msg, size_t len) {
    (void)ud;
    if (level >= 2) fprintf(stderr, "[asr %d] %.*s\n", level, (int)len, msg);
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000L * 1000L };
    nanosleep(&ts, NULL);
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 8;
    const char *task = argc > 2 ? argv[2] : "dev";

    const char *key = getenv("QWEN_ASR_API_KEY");
    if (!key || !*key) {
        fprintf(stderr, "缺 QWEN_ASR_API_KEY\n");
        return 2;
    }
    const char *snap_path = getenv("QASR_SNAP_OUT");
    out = fopen(snap_path ? snap_path : "/tmp/dev_snaps.jsonl", "w");
    if (!out) {
        perror("snap");
        return 2;
    }

    qwen_asr *h = NULL;
    char cfg[512];
    snprintf(cfg, sizeof cfg,
             "{\"api_key\":\"%s\",\"endpoint\":\"wss://dashscope.aliyuncs.com/api-ws/v1/inference\","
             "\"debug\":{\"uplink_frame_ms\":128}}",
             key);
    int rc = qwen_asr_create(cfg, on_snapshot, on_log, NULL, &h);
    printf("create rc=%d\n", rc);
    if (rc != 0 || !h) return 1;

    char cmd[160];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"start\",\"task\":{\"name\":\"%s\"},\"lease_ms\":3000}", task);
    rc = qwen_asr_dispatch(h, cmd, strlen(cmd));
    printf("start rc=%d\n", rc);
    for (int i = 0; i < 200 && !streaming && !failed; i++) sleep_ms(10);
    if (!streaming) {
        printf("未进入 streaming（failed=%d），检查密钥/网络\n", failed);
        return 1;
    }

    qwen_capture *cap = NULL;
    rc = qwen_capture_create(NULL, &cap);
    printf("capture create rc=%d\n", rc);
    if (rc != 0 || !cap) return 1;
    rc = qwen_capture_bind(cap, h);
    printf("bind rc=%d\n", rc);
    rc = qwen_capture_begin(cap, task);
    printf("begin rc=%d\n", rc);
    if (rc != 0) return 1;

    for (int i = 0; i < seconds * 10; i++) {
        sleep_ms(100);
        qwen_asr_dispatch(h, "{\"cmd\":\"lease\"}", strlen("{\"cmd\":\"lease\"}"));
    }

    rc = qwen_capture_end(cap);
    printf("capture end rc=%d\n", rc);

    size_t len = 0;
    qwen_capture_stats(cap, NULL, &len);
    char *cbuf = calloc(1, len ? len : 1);
    if (len) {
        qwen_capture_stats(cap, cbuf, &len);
        printf("capture stats: %s\n", cbuf);
    }
    free(cbuf);

    rc = qwen_asr_dispatch(h, "{\"cmd\":\"stop\"}", strlen("{\"cmd\":\"stop\"}"));
    printf("stop rc=%d\n", rc);
    for (int i = 0; i < 500 && !ended && !failed; i++) sleep_ms(10);
    printf("ended=%d failed=%d\n", ended, failed);

    qwen_capture_destroy(cap);
    qwen_asr_destroy(h);
    fclose(out);
    return ended ? 0 : 1;
}
