/* 5.0 九符号冒烟：符号面 + 参数校验 + 状态机 + 租约 + 真实会话层（对本地 mock WS）。
 *
 * 与骨架版的区别：这个版本会真的建链、发 run-task、上行音频、收结果、收 task-finished，
 * 所以需要先起 mock 服务并把端点塞进 QASR_TEST_ENDPOINT（由 run_smoke.sh 负责）。
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "qwen_asr.h"

#define SNAP_MAX 2600
static int snap_count = 0;
static char last_snap[SNAP_MAX];

static void on_snapshot(void *ud, const char *snapshot, size_t len) {
    (void)ud;
    snap_count++;
    size_t n = len < sizeof last_snap - 1 ? len : sizeof last_snap - 1;
    memcpy(last_snap, snapshot, n);
    last_snap[n] = 0;
}

static void on_log(void *ud, int level, const char *msg, size_t len) {
    (void)ud; (void)level; (void)msg; (void)len;
}

static int failures = 0;
#define CHECK(cond, what) do { if (!(cond)) { printf("FAIL %s (line %d)\n", what, __LINE__); failures++; } } while (0)

static int dispatch_cmd(qwen_asr *h, const char *json) {
    return qwen_asr_dispatch(h, json, strlen(json));
}

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000L * 1000L };
    nanosleep(&ts, NULL);
}

/* 等快照出现某子串；超时返回 0。状态是异步推的，不能查完立刻断言。 */
static int wait_snap(const char *needle, int timeout_ms) {
    for (int waited = 0; waited <= timeout_ms; waited += 10) {
        if (strstr(last_snap, needle) != NULL) return 1;
        sleep_ms(10);
    }
    return 0;
}

int main(void) {
    const char *ep = getenv("QASR_TEST_ENDPOINT");
    if (!ep || !*ep) {
        printf("缺 QASR_TEST_ENDPOINT（先起 tools/dev_probe/mock_ws.py）\n");
        return 2;
    }

    CHECK(qwen_asr_abi_version() == 4, "abi_version==4");
    CHECK(strcmp(qwen_asr_version(), "5.0.0-alpha.1") == 0, "version==5.0.0-alpha.1");

    qwen_asr *h = NULL;
    CHECK(qwen_asr_create(NULL, NULL, NULL, NULL, &h) == 1002, "create 缺 snapshot_cb -> 1002");
    CHECK(h == NULL, "失败时出参写 NULL");
    CHECK(qwen_asr_create(NULL, on_snapshot, NULL, NULL, NULL) == 1001, "create out==NULL -> 1001");

    char cfg[256];
    snprintf(cfg, sizeof cfg,
             "{\"api_key\":\"test-key\",\"endpoint\":\"%s\",\"debug\":{\"uplink_frame_ms\":128}}", ep);
    CHECK(qwen_asr_create(cfg, on_snapshot, on_log, NULL, &h) == 0, "create -> 0");
    CHECK(h != NULL, "句柄非空");

    uint8_t pcm[4800];
    memset(pcm, 0, sizeof pcm);
    CHECK(qwen_asr_feed_pcm(h, pcm, sizeof pcm) == 1003, "idle 态 feed -> 1003");

    CHECK(dispatch_cmd(h, "{\"cmd\":\"bogus\"}") == 1002, "未知 cmd -> 1002");
    CHECK(qwen_asr_dispatch(h, NULL, 10) == 1002, "json NULL -> 1002");
    CHECK(qwen_asr_dispatch(h, "", 0) == 1002, "len 0 -> 1002");

    CHECK(dispatch_cmd(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\"},\"lease_ms\":3000}") == 0,
          "start -> 0");
    CHECK(wait_snap("\"state\":\"streaming\"", 2000), "建链后快照到 streaming");
    CHECK(wait_snap("\"task\":\"t1\"", 500), "快照带 task=t1");
    CHECK(dispatch_cmd(h, "{\"cmd\":\"start\"}") == 1003, "重复 start -> 1003");

    CHECK(qwen_asr_feed_pcm(h, NULL, 100) == 1002, "pcm NULL -> 1002");
    CHECK(qwen_asr_feed_pcm(h, pcm, 0) == 1002, "bytes 0 -> 1002");
    CHECK(qwen_asr_feed_pcm(h, pcm, 1) == 1002, "奇数字节 -> 1002");
    static uint8_t big[70000];
    CHECK(qwen_asr_feed_pcm(h, big, sizeof big) == 1002, "> 65536 -> 1002");
    CHECK(qwen_asr_feed_pcm(h, pcm, 4800) == 0, "4800 字节（150 ms，非整帧）-> 0");
    CHECK(qwen_asr_feed_pcm(h, pcm, 940) == 0, "940 字节零散块 -> 0");

    sleep_ms(150);
    CHECK(wait_snap("\"composing\"", 500) || wait_snap("\"text\":", 500), "收到 partial 文本");

    CHECK(dispatch_cmd(h, "{\"cmd\":\"stop\"}") == 0, "stop -> 0");
    int ended = 0;
    for (int i = 0; i < 200; i++) {
        if (strstr(last_snap, "\"state\":\"idle\"") && strstr(last_snap, "\"ended_seq\":0") == NULL) {
            ended = 1;
            break;
        }
        sleep_ms(10);
    }
    CHECK(ended, "收尾后快照 idle 且 ended_seq>0");
    CHECK(strstr(last_snap, "测试完成") != NULL, "末句文本进 committed_tail");

    size_t len = 0;
    CHECK(qwen_asr_stats(h, NULL, &len) == 0, "stats 探长度 -> 0");
    CHECK(len > 0, "探长度回填 >0");
    char *buf = calloc(1, len);
    CHECK(qwen_asr_stats(h, buf, &len) == 0, "stats 读取 -> 0");
    CHECK(strstr(buf, "\"fed_frames\":1") != NULL, "fed_frames==1（4800+940 字节 = 1 个 128 ms 帧）");
    CHECK(strstr(buf, "\"sent_frames\":") != NULL, "stats 有 sent_frames 字段");
    printf("stats: %s\n", buf);

    /* 租约：500 ms 不续约，下一次调用即 1012，且必须补一份 idle 快照。 */
    CHECK(dispatch_cmd(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t2\"},\"lease_ms\":500}") == 0,
          "租约用例 start -> 0");
    CHECK(wait_snap("\"state\":\"streaming\"", 2000), "t2 streaming");
    sleep_ms(700);
    CHECK(qwen_asr_feed_pcm(h, pcm, 4800) == 1012, "租约到期 -> 1012");
    CHECK(wait_snap("\"state\":\"idle\"", 500), "租约杀后推 idle 快照");
    CHECK(wait_snap("lease expired", 500), "快照带 last_error 原因");

    CHECK(dispatch_cmd(h, "{\"cmd\":\"stop\"}") == 0, "idle 态 stop -> 0（幂等）");
    CHECK(dispatch_cmd(h, "{\"cmd\":\"lease\"}") == 0, "idle 态 lease -> 0（幂等）");
    CHECK(dispatch_cmd(h, "{\"cmd\":\"cancel\"}") == 0, "idle 态 cancel -> 0（幂等）");
    {
        int before = snap_count;
        CHECK(dispatch_cmd(h, "{\"cmd\":\"sync\"}") == 0, "sync -> 0");
        CHECK(snap_count > before, "sync 立刻推一帧");
    }

    free(buf);
    qwen_asr_destroy(h);
    qwen_asr_destroy(NULL);
    CHECK(qwen_asr_feed_pcm(h, pcm, 4800) == 1001, "销毁后 feed -> 1001");

    printf("abi4 smoke: %s (%d failures, %d snapshots)\n",
           failures ? "FAILED" : "ok", failures, snap_count);
    return failures ? 1 : 0;
}
