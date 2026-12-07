/**
 * cloud_probe.c — 真端点时序探针（对应测试方案 T1-02 / T1-04 的数据采集器）。
 *
 * 与 minimal_test.c 的区别：这个探针只做测量，不做演示。每次运行输出一行 JSON，
 * 字段含义见 docs/voice-stack-3.0-测试方案.md §1.1。用它统一采集握手、首字、句尾、
 * 喂帧阻塞与 RTF，避免每轮手写计时导致口径漂移。
 *
 * 构建：
 *   gcc -O2 -std=c99 examples/cloud_probe.c -Iinclude -Ltarget/release -lqwen_asr -lm -o cloud_probe
 *   LD_LIBRARY_PATH=target/release ./cloud_probe --pcm x.raw --label baseline
 *
 * 鉴权参数只从环境变量读，不落盘、不进命令行（避免出现在 ps / shell 历史里）：
 *   QWEN_ASR_API_KEY=<key> QWEN_ASR_ENDPOINT=wss://... ./cloud_probe ...
 */
#define _DEFAULT_SOURCE 1
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <qwen_asr.h>

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

typedef struct {
    double t_start_call;
    double t_task_started;
    double t_first_text;
    double t_finished;
    double t_finish_call;
    double t_last_feed_done;
    double t_first_after_release;
    int n_events;
    int n_begin;
    int n_inter;
    int n_final;
    int n_failed;
    int feed_calls;
    double feed_total_us;
    double feed_max_us;
    int feed_errors;
    int feed_retry_1004;
    int frames_lost;
    double retry_wait_ms;
    int code_hist[8];
    char text[8192];
} Ctx;

static void append_text(Ctx *c, const char *s) {
    size_t cur = strlen(c->text);
    size_t add = strlen(s);
    if (cur + add + 2 >= sizeof(c->text)) return;
    if (cur > 0) { c->text[cur++] = ' '; }
    memcpy(c->text + cur, s, add);
    c->text[cur + add] = '\0';
}

static void on_event(void *ud, const QwenAsrEvent *evt) {
    Ctx *c = (Ctx *)ud;
    c->n_events++;
    switch (evt->type) {
        case QWEN_ASR_EVT_TASK_STARTED:
            if (c->t_task_started == 0) c->t_task_started = now_ms();
            break;
        case QWEN_ASR_EVT_TASK_FINISHED:
            if (c->t_finished == 0) c->t_finished = now_ms();
            break;
        case QWEN_ASR_EVT_TASK_FAILED:
            c->n_failed++;
            break;
        case QWEN_ASR_EVT_SENTENCE_BEGIN:
            c->n_begin++;
            break;
        case QWEN_ASR_EVT_INTERMEDIATE:
            c->n_inter++;
            if (c->t_first_text == 0 && evt->text && evt->text[0]) c->t_first_text = now_ms();
            if (c->t_last_feed_done > 0 && c->t_first_after_release == 0 && evt->text && evt->text[0])
                c->t_first_after_release = now_ms();
            break;
        case QWEN_ASR_EVT_SENTENCE_FINAL:
            c->n_final++;
            if (c->t_first_text == 0 && evt->text && evt->text[0]) c->t_first_text = now_ms();
            if (c->t_last_feed_done > 0 && c->t_first_after_release == 0 && evt->text && evt->text[0])
                c->t_first_after_release = now_ms();
            if (evt->text) append_text(c, evt->text);
            break;
        default:
            break;
    }
}

static void usage(const char *prog) {
    fprintf(stderr,
        "用法: %s --pcm FILE [--frame-ms 10] [--speed 1.0] [--tail-ms 500]\n"
        "          [--label X] [--max-wait-ms 20000] [--block-ms 128]\n"
        "环境: QWEN_ASR_API_KEY / QWEN_ASR_ENDPOINT\n", prog);
}

int main(int argc, char **argv) {
    const char *pcm_path = NULL, *label = "run";
    int frame_ms = 10, tail_ms = 500, block_ms = 128, max_wait_ms = 20000, post_ms = 600;
    double speed = 1.0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--pcm") && i + 1 < argc) pcm_path = argv[++i];
        else if (!strcmp(argv[i], "--frame-ms") && i + 1 < argc) frame_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--speed") && i + 1 < argc) speed = atof(argv[++i]);
        else if (!strcmp(argv[i], "--tail-ms") && i + 1 < argc) tail_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--label") && i + 1 < argc) label = argv[++i];
        else if (!strcmp(argv[i], "--max-wait-ms") && i + 1 < argc) max_wait_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--block-ms") && i + 1 < argc) block_ms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--post-ms") && i + 1 < argc) post_ms = atoi(argv[++i]);
        else { usage(argv[0]); return 2; }
    }
    if (!pcm_path) { usage(argv[0]); return 2; }

    const char *key = getenv("QWEN_ASR_API_KEY");
    const char *endpoint = getenv("QWEN_ASR_ENDPOINT");
    if (!key || !endpoint) {
        fprintf(stderr, "缺少 QWEN_ASR_API_KEY 或 QWEN_ASR_ENDPOINT\n");
        return 2;
    }

    FILE *f = fopen(pcm_path, "rb");
    if (!f) { perror("open pcm"); return 2; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *pcm = (uint8_t *)malloc((size_t)sz);
    if (!pcm || fread(pcm, 1, (size_t)sz, f) != (size_t)sz) { fprintf(stderr, "读 pcm 失败\n"); return 2; }
    fclose(f);

    long total_samples = sz / 2;
    double audio_ms = (double)total_samples * 1000.0 / 16000.0;

    Ctx c;
    memset(&c, 0, sizeof(c));

    QwenAsrSession *s = qwen_asr_session_new();
    if (!s) { fprintf(stderr, "session_new 失败\n"); return 1; }

    char cfg[1024];
    /* 用 snprintf 拼 JSON，避免把 key 写进任何文件。 */
    snprintf(cfg, sizeof(cfg),
        "{\"api_key\":\"%s\",\"endpoint\":\"%s\","
        "\"intermediate_result_enabled\":true,\"disfluency_removal_enabled\":false,"
        "\"keep_dialect\":false,\"vad_model\":\"far_field_meeting_16k\","
        "\"language_hints\":[\"zh\"],\"max_sentence_silence\":400,\"heartbeat\":false,"
        "\"backpressure\":\"DropOldest\",\"audio_frame_ms\":%d}",
        key, endpoint, block_ms);

    int rc = qwen_asr_session_configure(s, cfg);
    if (rc != QWEN_ASR_OK) {
        char buf[512];
        qwen_asr_session_last_error(s, buf, sizeof(buf));
        fprintf(stderr, "configure rc=%d err=%s\n", rc, buf);
        qwen_asr_session_free(s);
        return 1;
    }
    qwen_asr_session_set_callback(s, on_event, &c);

    c.t_start_call = now_ms();
    rc = qwen_asr_session_start_task(s);
    if (rc != QWEN_ASR_OK) {
        char buf[512];
        qwen_asr_session_last_error(s, buf, sizeof(buf));
        fprintf(stderr, "start_task rc=%d err=%s\n", rc, buf);
        qwen_asr_session_free(s);
        return 1;
    }

    size_t frame_samples = (size_t)16000 * (size_t)frame_ms / 1000;
    size_t frame_bytes = frame_samples * 2;
    double t0 = now_ms();
    size_t off = 0;
    size_t fed = 0;
    while (fed < (size_t)total_samples) {
        size_t remain = (size_t)total_samples - fed;
        size_t n = remain > frame_samples ? frame_samples : remain;
        double a = now_ms();
        int r = qwen_asr_session_feed_pcm_frame(s, pcm + off, n * 2);
        double b = now_ms();
        c.feed_calls++;
        c.feed_total_us += (b - a) * 1000.0;
        if ((b - a) * 1000.0 > c.feed_max_us) c.feed_max_us = (b - a) * 1000.0;
        if (r != QWEN_ASR_OK) {
            c.feed_errors++;
            int idx = r >= 1000 && r < 1008 ? r - 1000 : 7;
            c.code_hist[idx]++;
            /* 1004 = 命令通道满：必须重投同一帧并耐心退让，否则开头被静默吃掉。
               20 ms 的重试窗口在 300 ms 握手下不够——实测 2×/3× 送法会丢 0.4–0.9 s。 */
            if (r == 1004) {
                c.feed_retry_1004++;
                double t_start = now_ms();
                while (r == 1004 && now_ms() - t_start < 1000.0) {
                    usleep(1000);
                    r = qwen_asr_session_feed_pcm_frame(s, pcm + off, n * 2);
                }
                c.retry_wait_ms += now_ms() - t_start;
                if (r != QWEN_ASR_OK) c.frames_lost++;
            }
        }
        off += n * 2;
        fed += n;
        /* 按目标倍速维持空间见上的喂入节奏：1.0× = 自然实时。 */
        double due = t0 + (double)fed * 1000.0 / 16000.0 / speed;
        double wait = due - now_ms();
        if (wait > 0) usleep((unsigned long)(wait * 1000.0));
    }
    /* 句尾静默：PTT 松开前后的真实形态，也让服务端有机会自行收句。 */
    if (tail_ms > 0) {
        size_t tail_n = (size_t)16000 * (size_t)tail_ms / 1000;
        uint8_t *z = (uint8_t *)calloc(tail_n * 2, 1);
        for (size_t k = 0; k < tail_n; ) {
            size_t n = (tail_n - k) > frame_samples ? frame_samples : (tail_n - k);
            qwen_asr_session_feed_pcm_frame(s, z + k * 2, n * 2);
            k += n;
            usleep((unsigned long)((double)n * 1000.0 / 16000.0 / speed * 1000.0));
        }
        free(z);
    }
    c.t_last_feed_done = now_ms();

    c.t_finish_call = now_ms();
    if (getenv("PROBE_DRAIN_MS")) {
        double d = now_ms(); int ms = atoi(getenv("PROBE_DRAIN_MS"));
        while (now_ms() - d < ms) usleep(1000);
    }
    rc = qwen_asr_session_finish_task(s);
    double finish_rc_at = now_ms();
    (void)rc;

    while (now_ms() - finish_rc_at < max_wait_ms) {
        if (c.t_finished != 0) break;
        usleep(1000);
    }

    /* task-finished 之后仍可能迟到 final：实测需要 600–800 ms 才能收齐尾句。
       默认等 600 ms，便于把"最后一句被截断"与"库真丢字"区分开。 */
    if (post_ms > 0) {
        double t = now_ms();
        while (now_ms() - t < post_ms) usleep(1000);
    }

    QwenAsrStats st;
    memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(QwenAsrStats);
    st.reserved0 = 0;
    uint32_t stats_rc = (uint32_t)qwen_asr_session_get_stats(s, &st);

    QwenAsrConnState conn = QWEN_ASR_CONN_DISCONNECTED;
    QwenAsrTaskState task = QWEN_ASR_TASK_IDLE;
    qwen_asr_session_get_states(s, &conn, &task);

    double wall_ms = now_ms() - c.t_start_call;
    double rtf = (audio_ms / 1000.0 > 0) ? (wall_ms / 1000.0) / (audio_ms / 1000.0) : -1;

    printf("{");
    printf("\"label\":\"%s\",\"block_ms\":%d,\"frame_ms\":%d,\"speed\":%.3f,"
           "\"pcm\":\"%s\",\"audio_ms\":%.1f,",
           label, block_ms, frame_ms, speed, pcm_path, audio_ms);
    printf("\"post_release_first_ms\":%.1f,"
           "\"handshake_ms\":%.1f,\"ftl_ms\":%.1f,\"eul_ms\":%.1f,"
           "\"feed_total_ms\":%.2f,\"feed_max_us\":%.1f,\"feed_calls\":%d,",
           c.t_first_after_release > 0 && c.t_last_feed_done > 0 ? c.t_first_after_release - c.t_last_feed_done : -1.0,
           c.t_task_started > 0 ? c.t_task_started - c.t_start_call : -1.0,
           c.t_first_text > 0 ? c.t_first_text - t0 : -1.0,
           c.t_finished > 0 ? c.t_finished - c.t_finish_call : -1.0,
           c.feed_total_us / 1000.0, c.feed_max_us, c.feed_calls);
    printf("\"post_ms\":%d,", post_ms);
    printf("\"wall_ms\":%.1f,\"rtf\":%.3f,\"events\":%d,\"begin\":%d,\"inter\":%d,"
           "\"final\":%d,\"failed\":%d,\"feed_errors\":%d,",
           wall_ms, rtf, c.n_events, c.n_begin, c.n_inter, c.n_final, c.n_failed,
           c.feed_errors);
    printf("\"frames_lost\":%d,\"retry_wait_ms\":%.1f,", c.frames_lost, c.retry_wait_ms);
    printf("\"code_hist_1000\":%d,\"code_hist_1001\":%d,\"code_hist_1002\":%d,"
           "\"code_hist_1003\":%d,\"code_hist_1004\":%d,\"code_hist_other\":%d,",
           c.code_hist[0], c.code_hist[1], c.code_hist[2], c.code_hist[3],
           c.code_hist[4], c.code_hist[7]);
    printf("\"stats_rc\":%u,\"frames_sent\":%llu,\"frames_buffered\":%llu,"
           "\"queue_dropped\":%llu,\"audio_ms_server\":%lld,",
           stats_rc,
           (unsigned long long)st.frames_sent,
           (unsigned long long)st.frames_buffered,
           (unsigned long long)st.queue_dropped,
           (long long)st.last_task_audio_ms);
    printf("\"conn\":%d,\"task\":%d,\"text\":\"", (int)conn, (int)task);
    for (const char *p = c.text; *p; p++) {
        if (*p == '"' || *p == '\\') printf("\\%c", *p);
        else if (*p == '\n') printf("\\n");
        else putchar(*p);
    }
    printf("\"}\n");

    qwen_asr_session_free(s);
    free(pcm);
    return 0;
}
