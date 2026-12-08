/**
 * minimal_test.c — qwen_asr 核心库最小调用示例。
 *
 * 构建：
 *   gcc examples/minimal_test.c -Iinclude -Ltarget/release -lqwen_asr -o minimal_test
 *   LD_LIBRARY_PATH=target/release ./minimal_test
 *
 * 运行前请在下方配置中填入真实 endpoint 与 api_key。
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <qwen_asr.h>

static void on_event(void *user_data, const QwenAsrEvent *evt) {
    (void)user_data;
    switch (evt->type) {
        case QWEN_ASR_EVT_TASK_STARTED:
            printf("[event] TaskStarted\n");
            break;
        case QWEN_ASR_EVT_TASK_FINISHED:
            printf("[event] TaskFinished\n");
            break;
        case QWEN_ASR_EVT_TASK_FAILED:
            printf("[event] TaskFailed code=%s msg=%s\n",
                   evt->error_code ? evt->error_code : "",
                   evt->error_msg ? evt->error_msg : "");
            break;
        case QWEN_ASR_EVT_CONN_LOST:
            printf("[event] ConnectionLost\n");
            break;
        case QWEN_ASR_EVT_RECONNECTED:
            printf("[event] Reconnected\n");
            break;
        case QWEN_ASR_EVT_SENTENCE_BEGIN:
            printf("[event] SentenceBegin id=%llu\n",
                   (unsigned long long)evt->sentence_id);
            break;
        case QWEN_ASR_EVT_INTERMEDIATE:
            printf("[event] Intermediate id=%llu text=%s\n",
                   (unsigned long long)evt->sentence_id,
                   evt->text ? evt->text : "");
            break;
        case QWEN_ASR_EVT_SENTENCE_FINAL:
            printf("[event] SentenceFinal id=%llu text=%s (%lld-%lld ms)\n",
                   (unsigned long long)evt->sentence_id,
                   evt->text ? evt->text : "",
                   (long long)evt->begin_ms, (long long)evt->end_ms);
            break;
    }
}

static const char *CONFIG_JSON =
    "{"
    "\"api_key\": \"<填你的 api_key>\","
    "\"endpoint\": \"<填官方 WSS endpoint>\","
    "\"intermediate_result_enabled\": true,"
    "\"disfluency_removal_enabled\": false,"
    "\"keep_dialect\": false,"
    "\"vad_model\": \"far_field_meeting_16k\","
    "\"language_hints\": [\"zh\"],"
    "\"max_sentence_silence\": 1200,"
    "\"heartbeat\": false,"
    "\"backpressure\": \"DropOldest\","
    "\"queue_capacity\": 200"
    "}";

int main(void) {
    QwenAsrSession *session = qwen_asr_session_new();
    if (!session) {
        fprintf(stderr, "session_new 失败\n");
        return 1;
    }

    int rc = qwen_asr_session_configure(session, CONFIG_JSON);
    if (rc != QWEN_ASR_OK) {
        char buf[512];
        qwen_asr_session_last_error(session, buf, sizeof(buf));
        fprintf(stderr, "configure 失败 rc=%d err=%s\n", rc, buf);
        qwen_asr_session_free(session);
        return 1;
    }

    qwen_asr_session_set_callback(session, on_event, NULL);

    rc = qwen_asr_session_start_task(session);
    if (rc != QWEN_ASR_OK) {
        fprintf(stderr, "start_task 失败 rc=%d\n", rc);
        qwen_asr_session_free(session);
        return 1;
    }

    /* 占位：此处由音频接入层持续喂入 16k / mono / 裸 s16le PCM 帧。
       示例仅给一帧全零采样，验证帧投递链路。 */
    int16_t samples[160]; /* 10ms @ 16k */
    memset(samples, 0, sizeof(samples));
    qwen_asr_session_feed_pcm_frame(session, (const uint8_t *)samples, sizeof(samples));

    sleep(1);

    qwen_asr_session_finish_task(session);
    sleep(1);

    QwenAsrConnState conn;
    QwenAsrTaskState task;
    qwen_asr_session_get_states(session, &conn, &task);
    printf("[state] conn=%d task=%d\n", (int)conn, (int)task);

    qwen_asr_session_free(session);
    return 0;
}
