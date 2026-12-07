/* talk_rec —— 受 GUI 控制的一段"按住说话"录音：麦克风 → qwen-capture → qwen-asr 4.0 → 云端。
 *
 * 与 e2e_device 的差别只有两点：
 *   1) 录多久由外部决定：轮询 stop 文件，出现即收尾（最长 max_sec 兜底）；
 *   2) 不自己解析文本，只把快照写到 snap_out，交给上层（GUI）解析。
 *
 * 用法：talk_rec <max_sec> <stop_file> <snap_out> [task]
 * 退出码：0 正常收尾；2 缺 key/建链失败；3 未进入 streaming
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "qwen_asr.h"
#include "qwen_capture.h"

static FILE *out;
static int ended = 0, failed = 0, streaming = 0;

static void on_snapshot(void *ud, const char *s, size_t len) {
    (void)ud;
    if (out) { fwrite(s, 1, len, out); fputc('\n', out); fflush(out); }
    if (strstr(s, "\"state\":\"streaming\"") != NULL) streaming = 1;
    if (strstr(s, "\"state\":\"failed\"") != NULL) failed = 1;
    if (strstr(s, "\"state\":\"idle\"") != NULL &&
        strstr(s, "\"ended_seq\":0") == NULL) ended = 1;
}

static void on_log(void *ud, int level, const char *msg, size_t len) {
    (void)ud;
    if (level >= 3) fprintf(stderr, "[asr %d] %.*s\n", level, (int)len, msg);
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000L * 1000L };
    nanosleep(&ts, NULL);
}

static int exists(const char *p) {
    struct stat st;
    return p && *p && stat(p, &st) == 0;
}

int main(int argc, char **argv) {
    int max_sec = argc > 1 ? atoi(argv[1]) : 20;
    const char *stop_file = argc > 2 ? argv[2] : "";
    const char *snap_path = argc > 3 ? argv[3] : "/tmp/talk_snaps.jsonl";
    const char *task = argc > 4 ? argv[4] : "askme";

    const char *key = getenv("QWEN_ASR_API_KEY");
    if (!key || !*key) { fprintf(stderr, "缺 QWEN_ASR_API_KEY\n"); return 2; }
    out = fopen(snap_path, "w");
    if (!out) { perror("snap"); return 2; }

    qwen_asr *h = NULL;
    char cfg[640];
    snprintf(cfg, sizeof cfg,
             "{\"api_key\":\"%s\",\"endpoint\":\"wss://dashscope.aliyuncs.com/api-ws/v1/inference\","
             "\"debug\":{\"uplink_frame_ms\":128},\"max_task_ms\":%d}",
             key, (max_sec + 20) * 1000);
    if (qwen_asr_create(cfg, on_snapshot, on_log, NULL, &h) != 0 || !h) return 2;

    char cmd[160];
    snprintf(cmd, sizeof cmd, "{\"cmd\":\"start\",\"task\":{\"name\":\"%s\"},\"lease_ms\":3000}", task);
    if (qwen_asr_dispatch(h, cmd, strlen(cmd)) != 0) return 2;
    for (int i = 0; i < 250 && !streaming && !failed; i++) sleep_ms(10);
    if (!streaming) { fprintf(stderr, "未进入 streaming\n"); return 3; }

    qwen_capture *cap = NULL;
    if (qwen_capture_create(NULL, &cap) != 0 || !cap) return 2;
    if (qwen_capture_bind(cap, h) != 0) return 2;
    if (qwen_capture_begin(cap, task) != 0) return 2;

    /* 录音期间每 1 s 续租约，最长 max_sec，出现 stop 文件立刻收尾 */
    for (int i = 0; i < max_sec * 10; i++) {
        sleep_ms(100);
        if (i % 10 == 9) qwen_asr_dispatch(h, "{\"cmd\":\"lease\"}", strlen("{\"cmd\":\"lease\"}"));
        if (exists(stop_file)) break;
    }

    qwen_capture_end(cap);

    size_t len = 0;
    qwen_capture_stats(cap, NULL, &len);
    if (len) {
        char *buf = calloc(1, len);
        qwen_capture_stats(cap, buf, &len);
        fprintf(stderr, "stats: %s\n", buf);
        free(buf);
    }

    qwen_asr_dispatch(h, "{\"cmd\":\"stop\"}", strlen("{\"cmd\":\"stop\"}"));
    for (int i = 0; i < 500 && !ended && !failed; i++) sleep_ms(10);

    qwen_capture_destroy(cap);
    qwen_asr_destroy(h);
    fclose(out);
    return ended ? 0 : 1;
}
