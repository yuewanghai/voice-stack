/**
 * abi_smoke.c — C ABI 层云端冒烟骨架（门控，默认不随常规测试运行）。
 *
 * 用途：从 C 侧穿越 ABI 边界注册事件回调，在回调内对事件字符串做受控读取
 * （strlen + 拷贝到本地缓冲），用于在 AddressSanitizer 下验证事件字符串 NUL
 * 结尾、不产生 heap-buffer-overflow。Rust 层测试使用 TestHandler，不经过
 * AbiHandler::on_event / fill_event / CString，覆盖不到这条路径。
 *
 * 门控：
 *   - 环境变量 QWEN_ASR_KEY 缺失时打印 skip 并以 0 退出，不计失败；
 *   - QWEN_ASR_ENDPOINT 可选覆盖端点，默认官方 Flash Message 端点。
 *
 * 建议在 ASan 下本地运行（需宿主编译环境带 libasan）：
 *   gcc examples/abi_smoke.c -Iinclude -Ltarget/release -lqwen_asr \
 *       -fsanitize=address -g -o abi_smoke
 *   LD_LIBRARY_PATH=target/release ASAN_OPTIONS=detect_leaks=0 ./abi_smoke
 *
 * 说明：本示例不做长时音频识别；链路建连后由服务端回事件，回调内完成字符串
 * 受控读取后即 finish / free。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <qwen_asr.h>

/* 回调内把库侧指针拷贝到本地缓冲，演示“仅回调期间有效、回调内拷贝”的内存契约。 */
static void read_copy(char *dst, size_t cap, const char *src) {
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    /* strlen 依赖 NUL 结尾；若库侧字符串缺结尾符，此处即越界读，ASan 会捕获。 */
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int g_event_count = 0;

static void on_event(void *user_data, const QwenAsrEvent *evt) {
    (void)user_data;
    char text[512];
    char code[256];
    char msg[512];
    read_copy(text, sizeof(text), evt->text);
    read_copy(code, sizeof(code), evt->error_code);
    read_copy(msg, sizeof(msg), evt->error_msg);
    g_event_count++;

    switch (evt->type) {
        case QWEN_ASR_EVT_TASK_STARTED:
            printf("[abi-smoke] TaskStarted\n");
            break;
        case QWEN_ASR_EVT_TASK_FINISHED:
            printf("[abi-smoke] TaskFinished\n");
            break;
        case QWEN_ASR_EVT_TASK_FAILED:
            printf("[abi-smoke] TaskFailed code=%s msg=%s\n", code, msg);
            break;
        case QWEN_ASR_EVT_CONN_LOST:
            printf("[abi-smoke] ConnectionLost\n");
            break;
        case QWEN_ASR_EVT_RECONNECTED:
            printf("[abi-smoke] Reconnected\n");
            break;
        case QWEN_ASR_EVT_SENTENCE_BEGIN:
            printf("[abi-smoke] SentenceBegin id=%llu\n",
                   (unsigned long long)evt->sentence_id);
            break;
        case QWEN_ASR_EVT_INTERMEDIATE:
            printf("[abi-smoke] Intermediate id=%llu text=%s\n",
                   (unsigned long long)evt->sentence_id, text);
            break;
        case QWEN_ASR_EVT_SENTENCE_FINAL:
            printf("[abi-smoke] SentenceFinal id=%llu text=%s (%lld-%lld ms)\n",
                   (unsigned long long)evt->sentence_id, text,
                   (long long)evt->begin_ms, (long long)evt->end_ms);
            break;
    }
}

int main(void) {
    const char *key = getenv("QWEN_ASR_KEY");
    if (key == NULL || *key == '\0') {
        printf("[abi-smoke] QWEN_ASR_KEY 未设置，跳过云端 ABI 冒烟\n");
        return 0;
    }
    const char *endpoint = getenv("QWEN_ASR_ENDPOINT");
    if (endpoint == NULL || *endpoint == '\0') {
        endpoint = "wss://dashscope.aliyuncs.com/api-ws/v1/inference";
    }

    char json[1024];
    snprintf(json, sizeof(json),
             "{\"api_key\":\"%s\",\"endpoint\":\"%s\","
             "\"intermediate_result_enabled\":true,\"queue_capacity\":200}",
             key, endpoint);

    QwenAsrSession *session = qwen_asr_session_new();
    if (session == NULL) {
        fprintf(stderr, "[abi-smoke] session_new 失败\n");
        return 1;
    }

    int rc = qwen_asr_session_configure(session, json);
    if (rc != QWEN_ASR_OK) {
        char buf[512];
        qwen_asr_session_last_error(session, buf, sizeof(buf));
        fprintf(stderr, "[abi-smoke] configure 失败 rc=%d err=%s\n", rc, buf);
        qwen_asr_session_free(session);
        return 1;
    }

    qwen_asr_session_set_callback(session, on_event, NULL);

    rc = qwen_asr_session_start_task(session);
    if (rc != QWEN_ASR_OK) {
        fprintf(stderr, "[abi-smoke] start_task 失败 rc=%d\n", rc);
        qwen_asr_session_free(session);
        return 1;
    }

    /* 等待服务端回事件；回调内已完成字符串受控读取。 */
    sleep(3);

    qwen_asr_session_finish_task(session);
    sleep(2);

    /* 0.1.4 统计出口：验证版本化前缀与字段可读，并打印丢样/用量对账所需的数据。 */
    QwenAsrStats stats;
    memset(&stats, 0, sizeof(stats));
    stats.struct_size = (uint32_t)sizeof(stats);
    rc = qwen_asr_session_get_stats(session, &stats);
    if (rc == QWEN_ASR_OK) {
        printf("[abi-smoke] stats size=%u sub=%llu buf=%llu sent=%llu drop=%llu rej=%llu "
               "1004=%llu depth=%llu audio_ms=%lld\n",
               (unsigned)stats.struct_size,
               (unsigned long long)stats.frames_submitted,
               (unsigned long long)stats.frames_buffered,
               (unsigned long long)stats.frames_sent,
               (unsigned long long)stats.queue_dropped,
               (unsigned long long)stats.queue_rejected,
               (unsigned long long)stats.channel_full,
               (unsigned long long)stats.queue_depth,
               (long long)stats.last_task_audio_ms);
    } else {
        fprintf(stderr, "[abi-smoke] get_stats 失败 rc=%d\n", rc);
    }

    printf("[abi-smoke] 共收到 %d 个事件，释放会话\n", g_event_count);
    qwen_asr_session_free(session);
    return 0;
}
