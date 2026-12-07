// ctrl_talk.c — 极简「按住左 Ctrl 说话」演示（3.0.1）
//
// 按住键盘左 Control 开始录音，松开即收尾并等云端出最终文本。
// 音频：arecord 常开采集 48 kHz / 单声道 / s16le，库内完成 soxr 与分块；
// 握手期音频由库内启动缓冲接住，宿主不再自己攒帧。
//
// 编译：见 demo/run.sh；自检：QWEN_ASR_API_KEY=... ./ctrl_talk --selftest[48]

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "qwen_asr.h"

#define READ_BYTES 4096           /* 单次读取上限：48 kHz 下约 21 ms */
#define POST_WAIT_MS 1500         /* task-finished 后仍可能迟到 final（实测 1.0–1.5 s） */

static volatile int g_started = 0;
static volatile int g_finished = 0;
static volatile int g_failed = 0;
static volatile int g_recording = 0;
static int g_rate = 48000;        /* 麦克风 48 kHz；自检 16 kHz */

static long g_t_press, g_t_started, g_t_first_text, g_t_release, g_t_finished;
static long g_t_first_feed;       /* 按下 → 首块音频真正进入库 */
static long g_t_text_after_release;
static long g_feed_us_total, g_feed_us_max;
static long g_feed_calls;
static long g_bytes_fed;

/* 宿主 pre-roll：常开采集，ring 保留最近 240 ms（48 kHz mono s16le）。 */
#define PREROLL_MS 240
/* 尾帧：松手后继续采集 N 帧（每帧 128 ms）再真正 finish-task（§21.4）。 */
static int g_tail_frames;
static long g_tail_until = -1;
static uint8_t g_ring[PREROLL_MS * 48 * 2];
static size_t g_ring_len;

static void ring_push(const uint8_t* d, size_t n) {
    if (n >= sizeof(g_ring)) { d += n - sizeof(g_ring); n = sizeof(g_ring); }
    if (g_ring_len + n > sizeof(g_ring)) {
        size_t drop = g_ring_len + n - sizeof(g_ring);
        memmove(g_ring, g_ring + drop, g_ring_len - drop);
        g_ring_len -= drop;
    }
    memcpy(g_ring + g_ring_len, d, n);
    g_ring_len += n;
}

static char g_partial[4096];
static char g_final[8192];
static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}
static long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

static void on_event(void* ud, const QwenAsrEvent* e) {
    (void)ud;
    switch (e->type) {
    case QWEN_ASR_EVT_TASK_STARTED:
        g_started = 1;
        if (!g_t_started) g_t_started = now_ms();
        fprintf(stderr, "\r[已连接，开始识别]            \n");
        break;
    case QWEN_ASR_EVT_SENTENCE_BEGIN:
        pthread_mutex_lock(&g_mtx);
        g_partial[0] = 0;
        pthread_mutex_unlock(&g_mtx);
        break;
    case QWEN_ASR_EVT_INTERMEDIATE:
        if (!e->text) break;
        if (!g_t_first_text) g_t_first_text = now_ms();
        if (g_t_release && !g_t_text_after_release) g_t_text_after_release = now_ms();
        pthread_mutex_lock(&g_mtx);
        snprintf(g_partial, sizeof(g_partial), "%s", e->text);
        pthread_mutex_unlock(&g_mtx);
        fprintf(stderr, "\r%s\033[K", e->text);
        break;
    case QWEN_ASR_EVT_SENTENCE_FINAL:
        if (!e->text) break;
        if (!g_t_first_text) g_t_first_text = now_ms();
        if (g_t_release && !g_t_text_after_release) g_t_text_after_release = now_ms();
        pthread_mutex_lock(&g_mtx);
        strncat(g_final, e->text, sizeof(g_final) - strlen(g_final) - 1);
        g_partial[0] = 0;
        pthread_mutex_unlock(&g_mtx);
        fprintf(stderr, "\r%s\n", e->text);
        break;
    case QWEN_ASR_EVT_TASK_FINISHED:
        g_finished = 1;
        g_t_finished = now_ms();
        break;
    case QWEN_ASR_EVT_TASK_FAILED:
        g_failed = 1;
        fprintf(stderr, "\n[任务失败] %s %s\n", e->error_code ? e->error_code : "",
                e->error_msg ? e->error_msg : "");
        break;
    case QWEN_ASR_EVT_CONN_LOST:
        fprintf(stderr, "\n[链路断开，本句作废]\n");
        break;
    default:
        break;
    }
}

/* 找一把带左 Ctrl 的键盘 */
static int open_keyboard(void) {
    for (int i = 0; i < 64; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;

        uint8_t evbits[KEY_MAX / 8 + 1] = {0};
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(evbits)), evbits) < 0) { close(fd); continue; }
        if (!(evbits[EV_KEY / 8] & (1 << (EV_KEY % 8)))) { close(fd); continue; }
        if (!(evbits[KEY_LEFTCTRL / 8] & (1 << (KEY_LEFTCTRL % 8)))) { close(fd); continue; }

        char name[256] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name)), name);
        fprintf(stderr, "[键盘] %s (%s)\n", name, path);
        return fd;
    }
    return -1;
}

/* 喂一段原生音频；1004（一级命令通道满）毫秒级重试 */
static void feed(QwenAsrSession* s, const uint8_t* d, size_t len) {
    if (g_t_press && !g_t_first_feed) g_t_first_feed = now_ms();
    long t0 = now_us();
    g_bytes_fed += (long)len;
    g_feed_calls++;
    for (int i = 0; i < 200; i++) {
        int rc = qwen_asr_session_feed_pcm_ex(s, d, len, (uint32_t)g_rate, 1);
        if (rc == QWEN_ASR_OK) break;
        if (rc == QWEN_ASR_ERR_QUEUE_FULL) { usleep(2000); continue; }
        fprintf(stderr, "\r[喂帧失败 rc=%d]\n", rc);
        break;
    }
    long dt = now_us() - t0;
    g_feed_us_total += dt;
    if (dt > g_feed_us_max) g_feed_us_max = dt;
}

/* 丢掉按下之前 arecord 已经在管道里积压的音频 */
static void drop_backlog(FILE* mic) {
    if (!mic) return;
    int fd = fileno(mic), pending = 0;
    while (ioctl(fd, FIONREAD, &pending) == 0 && pending > 0) {
        uint8_t tmp[READ_BYTES];
        size_t n = (size_t)pending < sizeof(tmp) ? (size_t)pending : sizeof(tmp);
        if (fread(tmp, 1, n, mic) != n) break;
    }
}

static void report_metrics(void) {
    long audio_ms = g_bytes_fed * 1000 / (g_rate * 2);
    long wall_ms = g_t_finished ? g_t_finished - g_t_press : 0;

    double hs = (g_t_started ? g_t_started - g_t_press : 0);
    double ftl = (g_t_first_text && g_t_press ? g_t_first_text - g_t_press : -1);
    double eul = (g_t_finished && g_t_release ? g_t_finished - g_t_release : -1);
    double rel_first = (g_t_text_after_release && g_t_release ? g_t_text_after_release - g_t_release : -1);
    double rtf_local = audio_ms > 0 ? (double)g_feed_us_total / 1000.0 / audio_ms : 0;
    double rtf_e2e = audio_ms > 0 ? (double)wall_ms / audio_ms : 0;
    double feed_avg = g_feed_calls ? (double)g_feed_us_total / g_feed_calls : 0;

    printf("\n===== 指标 =====\n");
    printf("音频时长      %.1f s（喂入 %ld 次）\n", audio_ms / 1000.0, g_feed_calls);
    printf("按下→首包     %.0f ms（含 pre-roll 补喂）\n",
           g_t_first_feed && g_t_press ? (double)(g_t_first_feed - g_t_press) : -1);
    printf("握手          %.0f ms（按下 → TaskStarted）\n", hs);
    printf("首字 FTL      %.0f ms（按下 → 首个文本）\n", ftl);
    printf("末字 EUL      %.0f ms（松手 → TaskFinished）\n", eul);
    printf("松手后首字    %.0f ms（松手 → 下一次文本更新；已说完则 -1）\n", rel_first);
    printf("端到端 wall   %ld ms，RTF(end-to-end) %.2f\n", wall_ms, rtf_e2e);
    printf("本地处理      %ld µs 合计，每次均 %.1f µs / 峰 %ld µs，RTF(local) %.5f\n",
           g_feed_us_total, feed_avg, g_feed_us_max, rtf_local);
    printf("================\n\n");

    const char* logdir = getenv("CTRL_TALK_LOG");
    char path[512];
    if (logdir && *logdir) snprintf(path, sizeof(path), "%s/ctrl-talk.jsonl", logdir);
    else snprintf(path, sizeof(path), "%s/demo/logs/ctrl-talk.jsonl",
                  getenv("HOME") ? getenv("HOME") : ".");
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", path);
    char* slash = strrchr(dir, '/');
    if (slash) { *slash = 0; mkdir(dir, 0755); }

    FILE* f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "{\"ts\":%ld,\"audio_ms\":%ld,\"frames\":%ld,\"handshake_ms\":%.0f,"
               "\"ftl_ms\":%.0f,\"eul_ms\":%.0f,\"rel_first_ms\":%.0f,\"wall_ms\":%ld,"
               "\"first_feed_ms\":%.0f,"
               "\"rtf_local\":%.4f,\"rtf_e2e\":%.2f,\"feed_avg_us\":%.0f,"
               "\"feed_max_us\":%ld,\"text_len\":%zu}\n",
            (long)time(NULL), audio_ms, g_feed_calls, hs, ftl, eul, rel_first, wall_ms,
            (g_t_first_feed && g_t_press ? (double)(g_t_first_feed - g_t_press) : -1),
            rtf_local, rtf_e2e, feed_avg, g_feed_us_max, strlen(g_final));
    fclose(f);
}

int main(int argc, char** argv) {
    const char* pcm_file = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--selftest")) pcm_file = "../../tests/data/speech_16k.raw";
        if (!strcmp(argv[i], "--selftest48")) pcm_file = "../../tests/data/speech_48k.raw";
    }

    g_tail_frames = getenv("TAIL_FRAMES") ? atoi(getenv("TAIL_FRAMES")) : 0;
    if (g_tail_frames < 0 || g_tail_frames > 8) { fprintf(stderr, "TAIL_FRAMES 取 0–8\n"); return 2; }
    const char* key = getenv("QWEN_ASR_API_KEY");
    if (!key || !*key) { fprintf(stderr, "缺 QWEN_ASR_API_KEY\n"); return 2; }

    char cfg[2048];
    snprintf(cfg, sizeof(cfg),
             "{\"api_key\":\"%s\","
             "\"endpoint\":\"wss://dashscope.aliyuncs.com/api-ws/v1/inference\","
             "\"intermediate_result_enabled\":true,"
             "\"intermediate_emit_ms\":%d,"
             "\"prewarm_connection\":%s,"
             "\"audio_frame_ms\":128,"
             "\"tail_frames\":%d}",
             key,
             getenv("INTERMEDIATE_EMIT_MS") ? atoi(getenv("INTERMEDIATE_EMIT_MS")) : 0,
             (getenv("PREWARM") && !strcmp(getenv("PREWARM"), "1")) ? "true" : "false",
             g_tail_frames);

    QwenAsrSession* s = qwen_asr_session_new();
    if (!s) { fprintf(stderr, "session_new 失败\n"); return 1; }
    if (qwen_asr_session_configure(s, cfg) != QWEN_ASR_OK) {
        char ebuf[512];
        qwen_asr_session_last_error(s, ebuf, sizeof(ebuf));
        fprintf(stderr, "configure 失败：%s\n", ebuf);
        qwen_asr_session_free(s);
        return 1;
    }
    qwen_asr_session_set_callback(s, on_event, NULL);

    int selftest = pcm_file != NULL;
    int mic_is_pipe = 0;
    FILE* mic = NULL;
    int kbd = -1;

    if (selftest) {
        mic = fopen(pcm_file, "rb");
        if (!mic) { fprintf(stderr, "打不开 %s\n", pcm_file); return 4; }
        g_rate = strstr(pcm_file, "48k") ? 48000 : 16000;
        fprintf(stderr, "[自检] 直接喂 %s（%d Hz 输入）\n", pcm_file, g_rate);
        if (getenv("SELFTEST_DELAY_MS")) usleep(atoi(getenv("SELFTEST_DELAY_MS")) * 1000);
        g_t_press = now_ms();
        int rc0 = qwen_asr_session_start_task(s);
        fprintf(stderr, "[自检] start_task rc=%d\n", rc0);
    } else {
        kbd = open_keyboard();
        if (kbd < 0) { fprintf(stderr, "未找到带左 Ctrl 的键盘（检查 input 组权限）\n"); qwen_asr_session_free(s); return 4; }
        g_rate = 48000;
        mic = popen("arecord -q -f S16_LE -r 48000 -c 1 -t raw -D default 2>/dev/null", "r");
        if (!mic) { fprintf(stderr, "arecord 启动失败\n"); qwen_asr_session_free(s); return 4; }
        mic_is_pipe = 1;
        fprintf(stderr, "\n按住左 Ctrl 说话，松开结束。Ctrl-C 退出。\n");
    }

    uint8_t buf[READ_BYTES];
    int drain_until_ms = -1;

    while (1) {
        /* 键盘事件 */
        if (kbd >= 0) {
            struct input_event evs[64];
            ssize_t n;
            while ((n = read(kbd, evs, sizeof(evs))) > 0) {
                int cnt = (int)(n / sizeof(struct input_event));
                for (int i = 0; i < cnt; i++) {
                    if (evs[i].type != EV_KEY || evs[i].code != KEY_LEFTCTRL) continue;
                    if (evs[i].value == 1 && !g_recording) {
                        /* 上一任务失败后会话停在 Failed，必须 reset 才能再起。 */
                        if (g_failed) {
                            while (qwen_asr_session_reset(s) != QWEN_ASR_OK) usleep(1000);
                            g_failed = 0;
                        }
                        g_recording = 1;
                        g_started = g_finished = 0;
                        g_t_press = now_ms();
                        g_t_started = g_t_first_text = g_t_release = g_t_finished = 0;
                        g_t_text_after_release = 0;
                        g_feed_us_total = g_feed_us_max = g_feed_calls = g_bytes_fed = 0;
                        g_final[0] = g_partial[0] = 0;
                        drop_backlog(mic);
                        qwen_asr_session_start_task(s);
                        if (g_ring_len) {
                            /* 把按下前的 240 ms 补进去，词首辅音不再被切。 */
                            feed(s, g_ring, g_ring_len);
                            g_ring_len = 0;
                        }
                    } else if (evs[i].value == 0 && g_recording) {
                        g_recording = 0;
                        g_t_release = now_ms();
                        g_ring_len = 0;   /* 本轮语音不再作为下一轮 pre-roll */
                        if (g_tail_frames > 0) {
                            /* 尾帧窗口：继续采集并喂入，到点再 finish-task（§21.4）。 */
                            g_tail_until = (long)now_ms() + 128L * g_tail_frames;
                        } else {
                            qwen_asr_session_flush_and_finish(s);
                            drain_until_ms = (int)now_ms() + POST_WAIT_MS;
                        }
                    }
                }
            }
        }

        /* 采集：常开（pre-roll 需要按下前的音频） */
        if (selftest || mic_is_pipe) {
            size_t rd = fread(buf, 1, sizeof(buf), mic);
            if (rd > 0) {
                if (g_recording || selftest) feed(s, buf, rd);
                else ring_push(buf, rd);
            }
            if (rd < sizeof(buf)) {
                if (selftest) {
                    selftest = 0;
                    g_t_release = now_ms();
                    fprintf(stderr, "\r\033[K[自检] 喂完，等待尾句…\n");
                    qwen_asr_session_flush_and_finish(s);
                    drain_until_ms = (int)now_ms() + POST_WAIT_MS;
                }
            } else if (selftest) {
                /* 按实时节奏回放，避免把 17 s 素材瞬间灌进去。 */
                usleep((useconds_t)((double)READ_BYTES * 1000.0 / (g_rate * 2)));
            }
        } else {
            usleep(5000);
        }

        if (g_tail_until >= 0 && (long)now_ms() >= g_tail_until) {
            g_tail_until = -1;
            g_recording = 0;
            qwen_asr_session_flush_and_finish(s);
            drain_until_ms = (int)now_ms() + POST_WAIT_MS;
        }

        if (drain_until_ms >= 0) {
            if (g_finished || (int)now_ms() > drain_until_ms) {
                drain_until_ms = -1;
                if (pcm_file && !selftest) break;
            }
        }
    }

    /* 收尾窗口：TASK_FINISHED 之后仍可能迟到 final。自检已在循环内等过。 */
    if (!pcm_file) {
        long until = now_ms() + POST_WAIT_MS;
        while (now_ms() < until) usleep(5000);
    }

    pthread_mutex_lock(&g_mtx);
    printf("\n===== 识别结果 =====\n%s\n====================\n", g_final);
    pthread_mutex_unlock(&g_mtx);
    report_metrics();

    if (mic) { if (mic_is_pipe) pclose(mic); else fclose(mic); }
    qwen_asr_session_free(s);
    if (kbd >= 0) close(kbd);
    return 0;
}
