/* 模拟测试矩阵：宿主模拟器（代替 UI）直连 libqwen_asr.so.4，云端用 mock_ws.py。
 *
 * 覆盖：
 *   1 normal     正常 PTT 全链路（start→feed→stop→finishing→idle）
 *   2 authreject 任务级 cfg 覆盖 api_key → 必须 1002，且日志带 field
 *   3 lease      宿主停租 → 下一次调用返回 1012
 *   4 nofinish   云端不回 task-finished → 1.5 s 宽限后 1013
 *   5 loop       连续 20 次任务：seq 单调、快照 ≤ 2 KB、tasks_done 递增
 *   6 sync       sync 与喂入并发：宿主回调不重入、不崩
 *   7 cmdstates  命令×状态矩阵：错态命令必须 1003/1002
 *   8 destroy    Streaming 中 destroy：2 s 内返回、不崩、不再回调
 *   9 kill       task-started 后断链：快速 failed，不挂到墙钟
 *  10 frameedge  uplink_frame_ms 非法值回落 128，仍可正常收尾
 *  11 paramclamp lease/snapshot 越界值回落默认，不生效也不报错
 *
 * 编译：cc -O2 -o /tmp/sim_matrix tools/simtest/sim_matrix.c -ldl -lpthread
 * 运行：QASR_TEST_ENDPOINT=ws://127.0.0.1:<port> QASR_LIB=... /tmp/sim_matrix <case>
 */
#define _GNU_SOURCE
#include <atomic>
#include <ctype.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef void (*snap_cb_t)(void *, const char *, size_t);
typedef void (*log_cb_t)(void *, int, const char *, size_t);
typedef int (*create_t)(const char *, snap_cb_t, log_cb_t, void *, void **);
typedef void (*destroy_t)(void *);
typedef int (*dispatch_t)(void *, const char *, size_t);
typedef int (*feed_t)(void *, const void *, size_t);
typedef int (*stats_t)(void *, char *, size_t *);
typedef int (*subscribe_t)(void *, snap_cb_t, void *);
typedef int (*unsubscribe_t)(void *, int);

static create_t fn_create;
static destroy_t fn_destroy;
static dispatch_t fn_dispatch;
static feed_t fn_feed;
static stats_t fn_stats;
static subscribe_t fn_subscribe;
static unsubscribe_t fn_unsubscribe;

/* ---------------- 观测 ---------------- */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_last_snap[4096];
static size_t g_max_snap;
static int g_snap_count;
static uint64_t g_last_seq;
static int g_seq_regress;
static char g_states[64][24];
static int g_state_n;
static std::atomic<int> g_in_cb{0};
static std::atomic<int> g_cb_overlap{0};
static char g_log[2048];
static int g_log_n;

static std::atomic<int> g_sub_hits[8];

static void on_snap_n(void *ud, const char *json, size_t len) {
    (void)json;
    (void)len;
    intptr_t idx = (intptr_t)ud;
    if (idx >= 0 && idx < 8) g_sub_hits[idx].fetch_add(1);
}

static void on_snap(void *ud, const char *json, size_t len) {
    (void)ud;
    if (g_in_cb.exchange(1) != 0) g_cb_overlap.store(1);
    pthread_mutex_lock(&g_mu);
    if (len < sizeof(g_last_snap)) {
        memcpy(g_last_snap, json, len);
        g_last_snap[len] = 0;
    }
    if (len > g_max_snap) g_max_snap = len;
    g_snap_count++;
    /* seq */
    const char *p = strstr(json, "\"seq\":");
    if (p) {
        uint64_t seq = strtoull(p + 6, NULL, 10);
        if (seq <= g_last_seq) g_seq_regress = 1;
        g_last_seq = seq;
    }
    /* state */
    p = strstr(json, "\"state\":\"");
    if (p && g_state_n < 64) {
        p += 9;
        const char *e = strchr(p, '"');
        if (e) {
            size_t n = (size_t)(e - p);
            if (n > 23) n = 23;
            memcpy(g_states[g_state_n], p, n);
            g_states[g_state_n][n] = 0;
            g_state_n++;
        }
    }
    pthread_mutex_unlock(&g_mu);
    g_in_cb.store(0);
}

static void on_log(void *ud, int level, const char *msg, size_t len) {
    (void)ud;
    (void)level;
    pthread_mutex_lock(&g_mu);
    if (len < sizeof(g_log)) {
        memcpy(g_log, msg, len);
        g_log[len] = 0;
        g_log_n = (int)len;
    }
    pthread_mutex_unlock(&g_mu);
}

/* ---------------- 工具 ---------------- */
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

static const char *cur_state(void) {
    static char buf[32];
    pthread_mutex_lock(&g_mu);
    if (g_state_n > 0)
        snprintf(buf, sizeof buf, "%s", g_states[g_state_n - 1]);
    else
        snprintf(buf, sizeof buf, "?");
    pthread_mutex_unlock(&g_mu);
    return buf;
}

static int wait_state(const char *want, int timeout_ms) {
    uint64_t t0 = now_ms();
    while ((int)(now_ms() - t0) < timeout_ms) {
        if (strcmp(cur_state(), want) == 0) return 1;
        sleep_ms(10);
    }
    return 0;
}

static uint64_t last_seq(void) {
    uint64_t v;
    pthread_mutex_lock(&g_mu);
    v = g_last_seq;
    pthread_mutex_unlock(&g_mu);
    return v;
}

/// 等一个“新的”状态帧：seq 必须大于 mark，避免拿上一任务的残留快照当真。
static int wait_state_after(const char *want, uint64_t mark, int timeout_ms) {
    uint64_t t0 = now_ms();
    while ((int)(now_ms() - t0) < timeout_ms) {
        pthread_mutex_lock(&g_mu);
        int ok = g_state_n > 0 && g_last_seq > mark && strcmp(g_states[g_state_n - 1], want) == 0;
        pthread_mutex_unlock(&g_mu);
        if (ok) return 1;
        sleep_ms(10);
    }
    return 0;
}

static int saw_state(const char *want) {
    int hit = 0;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_state_n; i++)
        if (strcmp(g_states[i], want) == 0) hit = 1;
    pthread_mutex_unlock(&g_mu);
    return hit;
}

static int last_error_code(void) {
    char err[64] = {0};
    pthread_mutex_lock(&g_mu);
    const char *p = strstr(g_last_snap, "\"last_error\":{");
    if (p) {
        const char *c = strstr(p, "\"code\":");
        if (!c) return 0;
        const char *b = c + 7;
        const char *e = strchr(b, ',');
        if (e) {
            size_t n = (size_t)(e - b);
            if (n < sizeof err) memcpy(err, b, n);
        }
    }
    pthread_mutex_unlock(&g_mu);
    return atoi(err);
}

static void stats_json(void *h, char *out, size_t cap) {
    char buf[1024];
    size_t len = sizeof buf;
    int rc = fn_stats(h, buf, &len);
    if (rc != 0) {
        snprintf(out, cap, "{\"rc\":%d}", rc);
        return;
    }
    snprintf(out, cap, "%s", buf);
}

static int stats_int(void *h, const char *key) {
    char buf[1024];
    stats_json(h, buf, sizeof buf);
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(buf, pat);
    if (!p) return -1;
    return (int)strtol(p + strlen(pat), NULL, 10);
}

static void *mk(const char *extra_cfg) {
    char cfg[1024];
    const char *ep = getenv("QASR_TEST_ENDPOINT");
    if (!ep) ep = "ws://127.0.0.1:1";
    if (extra_cfg && *extra_cfg)
        snprintf(cfg, sizeof cfg,
                 "{\"api_key\":\"mock-key\",\"endpoint\":\"%s\","
                 "\"model\":\"qwen-audio-3.1-asr-flash-message\",%s}",
                 ep, extra_cfg);
    else
        snprintf(cfg, sizeof cfg,
                 "{\"api_key\":\"mock-key\",\"endpoint\":\"%s\","
                 "\"model\":\"qwen-audio-3.1-asr-flash-message\"}",
                 ep);
    void *h = NULL;
    int rc = fn_create(cfg, on_snap, on_log, NULL, &h);
    if (rc != 0) {
        fprintf(stderr, "create failed rc=%d\n", rc);
        exit(1);
    }
    return h;
}

static int disp(void *h, const char *json) {
    return fn_dispatch(h, json, strlen(json));
}

static int feed_blocks(void *h, int frames, int bytes_per_frame) {
    int16_t *pcm = (int16_t *)calloc((size_t)bytes_per_frame / 2, sizeof(int16_t));
    int rc = 0;
    for (int i = 0; i < frames; i++) {
        rc = fn_feed(h, pcm, (size_t)bytes_per_frame);
        if (rc != 0) break;
        /* 轻微振幅，避免全零被当成静音丢弃（云端行为不影响 mock，但保持真实） */
        for (int k = 0; k < bytes_per_frame / 2; k++)
            pcm[k] = (int16_t)(((i + k) % 200) - 100);
        sleep_ms(5);
    }
    free(pcm);
    return rc;
}

#define CHECK(cond, fmt, ...)                                                  \
    do {                                                                       \
        if (cond) {                                                            \
            printf("  PASS  " fmt "\n", ##__VA_ARGS__);                        \
        } else {                                                               \
            printf("  FAIL  " fmt "\n", ##__VA_ARGS__);                        \
            fails++;                                                           \
        }                                                                      \
    } while (0)

/* ---------------- 用例 ---------------- */
static int case_normal(void) {
    int fails = 0;
    printf("[normal] 正常 PTT 全链路\n");
    void *h = mk("\"uplink_frame_ms\":128");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\"}}") == 0,
          "start 返回 0");
    int rc = feed_blocks(h, 8, 4096);
    CHECK(rc == 0, "8 帧喂入成功（rc=%d）", rc);
    CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "stop 返回 0");
    int idle = wait_state("idle", 5000);
    CHECK(idle, "5 s 内收尾回 idle（当前 %s）", cur_state());
    CHECK(saw_state("starting") || saw_state("streaming"),
          "至少看到启动/流式之一（20 ms 合并窗口允许合并）");
    CHECK(saw_state("idle"), "收尾帧为 idle");
    CHECK(g_seq_regress == 0, "seq 单调不回退");
    CHECK(g_max_snap <= 2048, "快照不超过 2048 B（实测 %zu）", g_max_snap);
    CHECK(stats_int(h, "fed_frames") == 8, "fed_frames=8（实测 %d）", stats_int(h, "fed_frames"));
    CHECK(stats_int(h, "tasks_done") == 1, "tasks_done=1（实测 %d）", stats_int(h, "tasks_done"));
    CHECK(last_error_code() == 0, "无错误码（实测 %d）", last_error_code());
    fn_destroy(h);
    return fails;
}

static int case_authreject(void) {
    int fails = 0;
    printf("[authreject] 任务级 cfg 覆盖 api_key\n");
    void *h = mk(NULL);
    int rc = disp(h,
                  "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\",\"cfg\":"
                  "{\"api_key\":\"evil\",\"endpoint\":\"ws://evil.example\"}}}");
    CHECK(rc == 1002, "被拒返回 1002（实测 %d）", rc);
    pthread_mutex_lock(&g_mu);
    int has_field = strstr(g_log, "\"field\":\"api_key\"") != NULL;
    pthread_mutex_unlock(&g_mu);
    CHECK(has_field, "日志带 field=api_key（实测：%s）", g_log);
    sleep_ms(100);
    CHECK(strstr(cur_state(), "idle") != NULL,
          "被拒后仍是 idle（实测 %s）", cur_state());
    fn_destroy(h);
    return fails;
}

static uint64_t stat_num(void *h, const char *key);

static int case_lease(void) {
    int fails = 0;
    printf("[lease] 软到期只观察，硬到期才收尾\n");
    void *h = mk("\"lease_ttl_ms\":500");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\"}}") == 0, "start 成功");
    feed_blocks(h, 2, 4096);
    printf("  ... 900 ms 不发 lease（软 500 / 硬 2000）\n");
    sleep_ms(900);
    int rc = feed_blocks(h, 1, 4096);
    CHECK(rc == 0, "软到期后 feed 仍被接受（实测 %d）", rc);
    CHECK(stat_num(h, "lease_suspect") == 1, "观察窗置 lease_suspect=1（实测 %llu）",
          (unsigned long long)stat_num(h, "lease_suspect"));
    CHECK(disp(h, "{\"cmd\":\"lease\"}") == 0, "观察窗内补 lease");
    CHECK(stat_num(h, "lease_suspect") == 0, "续租后 suspect 清零");
    CHECK(stat_num(h, "lease_late_count") == 1, "late_count 记 1 次（实测 %llu）",
          (unsigned long long)stat_num(h, "lease_late_count"));
    printf("  ... 再停 2.1 s，越过硬到期\n");
    sleep_ms(2100);
    rc = feed_blocks(h, 1, 4096);
    CHECK(rc == 1012 || rc == 1003, "硬到期后 feed 被拒（实测 %d）", rc);
    sleep_ms(60);
    CHECK(last_error_code() == 1012, "快照记 1012（实测 %d）", last_error_code());
    CHECK(stat_num(h, "lease_hard_count") == 1, "hard_count 记 1 次（实测 %llu）",
          (unsigned long long)stat_num(h, "lease_hard_count"));
    fn_destroy(h);
    return fails;
}

/// 从 stats JSON 里取一个 u64 字段；缺失返回 UINT64_MAX，避免把解析失败当成 0。
static uint64_t stat_num(void *h, const char *key) {
    char st[800];
    stats_json(h, st, sizeof st);
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(st, pat);
    if (!p) return UINT64_MAX;
    return strtoull(p + strlen(pat), NULL, 10);
}

/* 模拟 UI 已死但采集线程仍在推流：租约到期后不得继续上行。 */
static int case_leaseaudio(void) {
    int fails = 0;
    printf("[leaseaudio] 停租后持续喂养，服务端不得再收音频\n");
    void *h = mk("\"lease_ttl_ms\":500");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"leaseaudio\"}}") == 0,
          "start 成功");
    for (int i = 0; i < 8; i++) {
        feed_blocks(h, 1, 4096);
        sleep_ms(100);
    }
    sleep_ms(1700);
    uint64_t s1 = stat_num(h, "sent_frames");
    printf("  ... 越过硬到期，sent_frames=%llu；继续喂 1.5 s\n", (unsigned long long)s1);
    for (int i = 0; i < 15; i++) {
        int rc = feed_blocks(h, 1, 4096);
        CHECK(rc == 1012 || rc == 1003, "过期后第 %d 次 feed 被拒（实测 %d）", i, rc);
        sleep_ms(100);
    }
    uint64_t s2 = stat_num(h, "sent_frames");
    CHECK(s1 != UINT64_MAX && s2 == s1, "停租后 sent_frames 不得增长（%llu → %llu）",
          (unsigned long long)s1, (unsigned long long)s2);
    CHECK(strcmp(cur_state(), "streaming") != 0, "状态已离开 streaming（实测 %s）", cur_state());
    fn_destroy(h);
    return fails;
}

static int case_nofinish(const char *ep) {
    (void)ep;
    int fails = 0;
    printf("[nofinish] 云端不回 task-finished\n");
    void *h = mk("\"max_task_ms\":60000");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\"}}") == 0, "start 成功");
    feed_blocks(h, 4, 4096);
    CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "stop 成功");
    printf("  ... 等 1.6 s 收尾宽限\n");
    sleep_ms(1700);
    int rc = feed_blocks(h, 1, 4096);
    CHECK(rc == 1009, "宽限到期返回 1009（实测 %d）", rc);
    sleep_ms(60);
    CHECK(last_error_code() == 1009, "快照记 1009（实测 %d）", last_error_code());
    fn_destroy(h);
    return fails;
}

static int case_loop(void) {
    int fails = 0;
    printf("[loop] 连续 20 次任务\n");
    void *h = mk(NULL);
    for (int i = 0; i < 20; i++) {
        int rc = disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"loop\"}}");
        if (rc != 0) {
            char st[600];
            stats_json(h, st, sizeof st);
            printf("  FAIL  第 %d 次 start rc=%d state=%s last=%d stats=%s\n", i, rc, cur_state(),
                   last_error_code(), st);
            fails++;
            break;
        }
        int frc = feed_blocks(h, 2, 4096);
        if (frc != 0) {
            printf("  FAIL  第 %d 次 feed rc=%d\n", i, frc);
            fails++;
            break;
        }
        uint64_t mark = last_seq();
        disp(h, "{\"cmd\":\"stop\"}");
        if (!wait_state_after("idle", mark, 3000)) {
            printf("  FAIL  第 %d 次没收尾（%s）\n", i, cur_state());
            fails++;
            break;
        }
    }
    CHECK(g_seq_regress == 0, "20 轮 seq 全程单调");
    CHECK(g_max_snap <= 2048, "20 轮快照峰值 ≤ 2048 B（实测 %zu）", g_max_snap);
    int done = stats_int(h, "tasks_done");
    CHECK(done == 20, "tasks_done=20（实测 %d）", done);
    fn_destroy(h);
    return fails;
}

static std::atomic<int> g_sync_run{0};
static void *sync_thread(void *arg) {
    void *h = arg;
    while (g_sync_run.load()) {
        disp(h, "{\"cmd\":\"sync\"}");
        sleep_ms(1);
    }
    return NULL;
}

static int case_sync(void) {
    int fails = 0;
    printf("[sync] sync 与喂入并发\n");
    void *h = mk(NULL);
    disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\"}}");
    pthread_t th[2];
    g_sync_run.store(1);
    for (int i = 0; i < 2; i++) pthread_create(&th[i], NULL, sync_thread, h);
    for (int i = 0; i < 60; i++) {
        feed_blocks(h, 1, 4096);
        sleep_ms(2);
    }
    g_sync_run.store(0);
    for (int i = 0; i < 2; i++) pthread_join(th[i], NULL);
    disp(h, "{\"cmd\":\"stop\"}");
    wait_state("idle", 5000);
    CHECK(g_cb_overlap.load() == 0, "宿主回调从未并发进入");
    CHECK(g_snap_count > 0, "回调确实被触发（%d 次）", g_snap_count);
    CHECK(g_seq_regress == 0, "并发下 seq 仍单调");
    fn_destroy(h);
    return fails;
}


/* 命令×状态矩阵：每条命令在错误状态下必须给 1003/1002，而不是静默生效。 */
static int case_cmdstates(void) {
    int fails = 0;
    printf("[cmdstates] 命令×状态矩阵\n");
    void *h = mk("\"lease_ttl_ms\":3000");
    /* Idle */
    CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "Idle 下 stop 幂等返回 0");
    CHECK(stats_int(h, "tasks_done") == 0, "Idle stop 不产生任务（实测 %d）", stats_int(h, "tasks_done"));
    CHECK(feed_blocks(h, 1, 4096) == 1003, "Idle 下 feed → 1003");
    /* start 后立刻重复 start：仍处于 Starting/Streaming，必须 1003 */
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\"}}") == 0, "首次 start 成功");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t2\"}}") == 1003, "重复 start → 1003");
    CHECK(feed_blocks(h, 2, 4096) == 0, "Starting 下 feed 可接收");
    /* 命令门：start 刚入队、会话尚未消费时 stop 不能被误判（v1.9 的 raw_states 门禁 bug） */
    CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "紧随 start 的 stop 入队成功");
    /* Finishing：云端延迟 300 ms 才回 task-finished，这段时间 feed 必须 1003 */
    CHECK(feed_blocks(h, 1, 4096) == 1003, "Finishing 下 feed → 1003");
    CHECK(wait_state("idle", 5000), "最终回 idle（当前 %s）", cur_state());
    CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "Idle 下再次 stop 幂等 0");
    CHECK(feed_blocks(h, 1, 4096) == 1003, "Idle 下再次 feed → 1003");

    /* Streaming 态：config 与超长/奇数字节 feed */
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t3\"}}") == 0, "第二次任务 start 成功");
    CHECK(wait_state("streaming", 2000), "进入 streaming（当前 %s）", cur_state());
    CHECK(disp(h, "{\"cmd\":\"config\",\"cfg\":{\"lease_ttl_ms\":500}}") == 1003,
          "Streaming 下 config → 1003");
    char *big = (char *)calloc(65537, 1);
    CHECK(fn_feed(h, big, 65537) == 1002, "feed 65537 B（奇+超限）→ 1002");
    free(big);
    char odd[3] = {1, 2, 3};
    CHECK(fn_feed(h, odd, 3) == 1002, "feed 3 B（奇数）→ 1002");
    CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "streaming 下 stop 成功");
    CHECK(wait_state("idle", 5000), "收尾回 idle");
    fn_destroy(h);
    return fails;
}

/* 4.1：input_rate 拒绝非 16k；多订阅 ≤4；commit_tail 截断生效。 */
static int case_subs_rate(void) {
    int fails = 0;
    printf("[subs_rate] input_rate / 多订阅 / commit_tail\n");
    void *bad = mk("\"input_rate\":48000");
    int rc_bad = disp(bad, "{\"cmd\":\"start\",\"task\":{\"name\":\"bad\"}}");
    CHECK(rc_bad == 1002, "input_rate=48000 → start 1002（实测 %d）", rc_bad);
    fn_destroy(bad);

    void *h = mk("\"snapshot_commit_tail\":1");
    int id2 = fn_subscribe ? fn_subscribe(h, on_snap_n, (void *)(intptr_t)2) : -1;
    int id3 = fn_subscribe ? fn_subscribe(h, on_snap_n, (void *)(intptr_t)3) : -1;
    int id4 = fn_subscribe ? fn_subscribe(h, on_snap_n, (void *)(intptr_t)4) : -1;
    CHECK(id2 == 2 && id3 == 3 && id4 == 4, "订阅 id 2/3/4（实测 %d/%d/%d）", id2, id3, id4);
    int id5 = fn_subscribe ? fn_subscribe(h, on_snap_n, (void *)(intptr_t)5) : -1;
    CHECK(id5 == 1004, "第 5 个订阅 → 1004（实测 %d）", id5);
    CHECK(disp(h, "{\"cmd\":\"sync\"}") == 0, "sync 成功");
    sleep_ms(150);
    CHECK(g_sub_hits[2].load() > 0 && g_sub_hits[3].load() > 0 && g_sub_hits[4].load() > 0,
          "三个订阅者都收到快照（%d/%d/%d）", g_sub_hits[2].load(), g_sub_hits[3].load(),
          g_sub_hits[4].load());
    if (fn_unsubscribe) {
        CHECK(fn_unsubscribe(h, id2) == 0, "注销 id=2 成功");
        CHECK(fn_unsubscribe(h, id2) == 1003, "重复注销 → 1003");
    }
    fn_destroy(h);
    return fails;
}

/* Starting 边界：task-started 延迟 300 ms，期间 stop / cancel / destroy。 */
static int case_startedge(void) {
    int fails = 0;
    printf("[startedge] Starting 下 stop / cancel / destroy\n");
    void *h = mk("\"lease_ttl_ms\":3000");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\"}}") == 0, "start 成功");
    CHECK(feed_blocks(h, 1, 4096) == 0, "Starting 下 feed 成功");
    uint64_t t0 = now_ms();
    CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "Starting 下 stop 入队成功");
    CHECK(wait_state("idle", 5000), "task-started 后补收尾回 idle（当前 %s）", cur_state());
    CHECK(stats_int(h, "tasks_done") == 1, "任务完成 1（实测 %d）", stats_int(h, "tasks_done"));
    CHECK(last_error_code() == 0, "无 1009/1013（实测 %d, 用 %" PRIu64 " ms）", last_error_code(),
          now_ms() - t0);
    fn_destroy(h);

    void *h2 = mk("\"lease_ttl_ms\":3000");
    CHECK(disp(h2, "{\"cmd\":\"start\",\"task\":{\"name\":\"t2\"}}") == 0, "start 成功");
    sleep_ms(50);
    CHECK(disp(h2, "{\"cmd\":\"cancel\",\"reason\":\"user\"}") == 0, "Starting 下 cancel 成功");
    uint64_t t1 = now_ms();
    fn_destroy(h2);
    CHECK(now_ms() - t1 <= 2000, "cancel 后紧接 destroy 在 2 s 内返回（实测 %" PRIu64 " ms）",
          now_ms() - t1);
    CHECK(g_cb_overlap.load() == 0, "cancel/destroy 期间回调未并发");
    return fails;
}

/* destroy 发生在 Streaming：必须在收尾宽限内返回，且不崩、不再回调。 */
static int case_destroy_streaming(void) {
    int fails = 0;
    printf("[destroy] Streaming 中 destroy\n");
    void *h = mk(NULL);
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\"}}") == 0, "start 成功");
    CHECK(wait_state("streaming", 2000), "进入 streaming");
    feed_blocks(h, 3, 4096);
    int snaps_before = g_snap_count;
    uint64_t t0 = now_ms();
    fn_destroy(h);
    uint64_t dt = now_ms() - t0;
    CHECK(dt <= 2000, "destroy 在 2 s 内返回（实测 %" PRIu64 " ms）", dt);
    sleep_ms(300);
    int settled = g_snap_count; /* 允许一帧在途推送，之后必须彻底安静 */
    sleep_ms(300);
    CHECK(g_snap_count == settled, "destroy 后回调收敛（%d → %d）", settled, g_snap_count);
    CHECK(settled - snaps_before <= 1, "destroy 最多补发 1 帧（前 %d / 稳定 %d）", snaps_before,
          settled);
    CHECK(g_cb_overlap.load() == 0, "destroy 期间回调未并发");
    return fails;
}

/* 云端在 task-started 后立刻关链：必须快速 failed，而不是挂到墙钟。 */
static int case_kill_started(void) {
    int fails = 0;
    printf("[kill] task-started 后云端断链\n");
    void *h = mk("\"max_task_ms\":60000");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"t1\"}}") == 0, "start 成功");
    int failed = wait_state("failed", 3000);
    CHECK(failed, "3 s 内进入 failed（当前 %s）", cur_state());
    int code = last_error_code();
    CHECK(code == 1005 || code == 1007 || code == 1008,
          "错误码为链路类（实测 %d）", code);
    CHECK(disp(h, "{\"cmd\":\"cancel\"}") == 0, "failed 后 cancel 返回 0");
    CHECK(wait_state("idle", 2000), "cancel 后回 idle（当前 %s）", cur_state());
    fn_destroy(h);
    return fails;
}

/* 帧长边界：非法值必须回落 128 ms，不能让聚合器 panic 或丢帧。 */
static int case_frameedge(void) {
    int fails = 0;
    printf("[frameedge] uplink_frame_ms 边界\n");
    const char *bad[] = {"99", "193", "0", "\"abc\""};
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        char extra[96];
        snprintf(extra, sizeof extra, "\"uplink_frame_ms\":%s", bad[i]);
        void *h = mk(extra);
        int rc = disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"fe\"}}");
        if (rc != 0) {
            printf("  FAIL  frame_ms=%s 时 start rc=%d\n", bad[i], rc);
            fails++;
            fn_destroy(h);
            continue;
        }
        CHECK(feed_blocks(h, 3, 4096) == 0, "frame_ms=%s 仍可喂入", bad[i]);
        CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "frame_ms=%s stop 成功", bad[i]);
        CHECK(wait_state("idle", 5000), "frame_ms=%s 收尾回 idle", bad[i]);
        fn_destroy(h);
    }
    return fails;
}


/* 参数夹取：越界值必须回落默认，而不是生效或报错。 */
static int case_paramclamp(void) {
    int fails = 0;
    printf("[paramclamp] 参数边界夹取\n");

    /* snapshot 越界：push_min=4 / heartbeat=99 → 回落 20/500，快照仍要出 */
    void *h = mk("\"snapshot_push_min_ms\":4,\"snapshot_heartbeat_ms\":99");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"p1\"}}") == 0, "start 成功");
    feed_blocks(h, 3, 4096);
    CHECK(g_snap_count > 0, "push_min=4 时仍有快照（%d 帧）", g_snap_count);
    CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "stop 成功");
    CHECK(wait_state("idle", 5000), "收尾回 idle");
    fn_destroy(h);

    /* lease 下限 499 → 回落 3000：1.2 s 不续租不应过期 */
    h = mk("\"lease_ttl_ms\":499");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"p2\"}}") == 0, "start 成功");
    sleep_ms(1200);
    CHECK(feed_blocks(h, 1, 4096) == 0, "lease=499 回落 3000，1.2 s 内不过期");
    CHECK(disp(h, "{\"cmd\":\"stop\"}") == 0, "stop 成功");
    wait_state("idle", 5000);
    fn_destroy(h);

    /* lease 上限 10001 → 回落 3000：3.2 s 不续租必须过期 */
    h = mk("\"lease_ttl_ms\":10001");
    CHECK(disp(h, "{\"cmd\":\"start\",\"task\":{\"name\":\"p3\"}}") == 0, "start 成功");
    feed_blocks(h, 1, 4096);
    sleep_ms(4800);
    CHECK(({int _r = feed_blocks(h, 1, 4096); _r == 1012 || _r == 1003;}), "lease=10001 回落 3000，4.8 s 后硬到期");
    sleep_ms(120); /* 快照走 pusher，等一帧合并窗口 */
    CHECK(last_error_code() == 1012, "快照记 1012（实测 %d）", last_error_code());
    fn_destroy(h);

    /* heartbeat=5001 → 回落 500：空闲时 800 ms 内应有心跳帧 */
    h = mk("\"snapshot_push_min_ms\":201,\"snapshot_heartbeat_ms\":5001");
    int before = g_snap_count;
    sleep_ms(800);
    CHECK(g_snap_count > before, "heartbeat=5001 回落 500，800 ms 内有心跳（%d → %d）", before,
          g_snap_count);
    fn_destroy(h);
    return fails;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <normal|authreject|lease|nofinish|loop|sync|cmdstates|destroy|kill|frameedge|paramclamp|startedge|subs_rate|leaseaudio>\n", argv[0]);
        return 2;
    }
    const char *lib = getenv("QASR_LIB");
    if (!lib) lib = "src/qwen-asr-core/target/abi4/release/libqwen_asr.so.4";
    void *so = dlopen(lib, RTLD_NOW);
    if (!so) {
        fprintf(stderr, "dlopen %s: %s\n", lib, dlerror());
        return 2;
    }
    fn_create = (create_t)dlsym(so, "qwen_asr_create");
    fn_destroy = (destroy_t)dlsym(so, "qwen_asr_destroy");
    fn_dispatch = (dispatch_t)dlsym(so, "qwen_asr_dispatch");
    fn_feed = (feed_t)dlsym(so, "qwen_asr_feed_pcm");
    fn_stats = (stats_t)dlsym(so, "qwen_asr_stats");
    fn_subscribe = (subscribe_t)dlsym(so, "qwen_asr_subscribe");
    fn_unsubscribe = (unsubscribe_t)dlsym(so, "qwen_asr_unsubscribe");
    if (!fn_create || !fn_destroy || !fn_dispatch || !fn_feed || !fn_stats) {
        fprintf(stderr, "符号缺失\n");
        return 2;
    }

    const char *c = argv[1];
    int fails = 0;
    if (!strcmp(c, "normal")) fails = case_normal();
    else if (!strcmp(c, "authreject")) fails = case_authreject();
    else if (!strcmp(c, "lease")) fails = case_lease();
    else if (!strcmp(c, "leaseaudio")) fails = case_leaseaudio();
    else if (!strcmp(c, "nofinish")) fails = case_nofinish(getenv("QASR_TEST_ENDPOINT"));
    else if (!strcmp(c, "loop")) fails = case_loop();
    else if (!strcmp(c, "sync")) fails = case_sync();
    else if (!strcmp(c, "cmdstates")) fails = case_cmdstates();
    else if (!strcmp(c, "destroy")) fails = case_destroy_streaming();
    else if (!strcmp(c, "kill")) fails = case_kill_started();
    else if (!strcmp(c, "frameedge")) fails = case_frameedge();
    else if (!strcmp(c, "paramclamp")) fails = case_paramclamp();
    else if (!strcmp(c, "startedge")) fails = case_startedge();
    else if (!strcmp(c, "subs_rate")) fails = case_subs_rate();
    else {
        fprintf(stderr, "unknown case %s\n", c);
        return 2;
    }
    printf("%s: %s (%d failures)\n", c, fails == 0 ? "ok" : "FAILED", fails);
    return fails == 0 ? 0 : 1;
}
