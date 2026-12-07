/* silence_hold_probe.c —— 2.0.4 随包 API 级核实工具
 *
 * 用途：证明 `silence_hold_ms`（"连续 N 块静音才停上传"）与 `speech_pad_ms`
 * 是同一个旋钮，库因此不再提供该字段。
 *
 * 三组实测：
 *   A. 把 silence_hold_ms 写进配置 → 期望 2002，且错误信息指向 speech_pad_ms
 *   B. 直通模式（vad_gate_audio=false，默认）：pad 96 / 300 交付量完全相同且等于输入总量
 *   C. 门控模式（vad_gate_audio=true）：pad 96 / 300 / 1000 交付量单调增长，
 *      SPEECH_END.end 恒为语音末帧（时间轴不被 pad 撑大）
 *
 * 编译：gcc -std=c99 -I../include silence_hold_probe.c -L../lib -laudio_preprocessor -lm -o probe
 * 运行：LD_LIBRARY_PATH=../lib ./probe
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "audio_preproc.h"

#define FRAME_MS   128
#define BLOCK      (FRAME_MS * 16)   /* 2048 样本 */
#define VOICED_BLK 10                /* 10 块 = 1280 ms */
#define SILENT_BLK 12                /* 12 块 = 1536 ms */

static long long g_samples = 0;
static int       g_blocks = 0;
static int       g_end_n = 0;
static uint64_t  g_end_end = 0;

static void cb(void* user, const ApxEvent* ev) {
    (void)user;
    if (ev->type == APX_EVT_AUDIO_BLOCK) {
        g_samples += (long long)(ev->end_sample - ev->begin_sample);
        g_blocks++;
    } else if (ev->type == APX_EVT_VAD_SPEECH_END) {
        g_end_n++;
        g_end_end = ev->end_sample;
    }
}

static void fill(int16_t* buf, size_t n, int voiced) {
    for (size_t i = 0; i < n; i++) {
        buf[i] = voiced ? (int16_t)(((i / 80) % 2) ? 8000 : -8000) : (int16_t)((i % 7) - 3);
    }
}

static int run(const char* cfg, const char* tag) {
    g_samples = 0; g_blocks = 0; g_end_n = 0; g_end_end = 0;
    ApxHandle* h = apx_new();
    if (!h) { printf("%s apx_new FAIL\n", tag); return 1; }
    int rc = apx_configure(h, cfg);
    if (rc != 0) { printf("%s configure rc=%d\n", tag, rc); apx_free(h); return rc; }
    apx_set_callback(h, cb, NULL);
    apx_set_emit_gate(h, 1);

    int16_t buf[BLOCK];
    for (int b = 0; b < VOICED_BLK; b++) {
        fill(buf, BLOCK, 1);
        apx_feed_pcm(h, (const uint8_t*)buf, sizeof(buf));
    }
    for (int b = 0; b < SILENT_BLK; b++) {
        fill(buf, BLOCK, 0);
        apx_feed_pcm(h, (const uint8_t*)buf, sizeof(buf));
    }
    ApxStats st; memset(&st, 0, sizeof(st));
    st.struct_size = (uint32_t)sizeof(st);   /* 必须先写；否则 2011 */
    int src = apx_get_stats(h, &st);
    printf("%s delivered=%lld samples (%d blocks)  speech_end=%d end=%llu  total_in=%lld  get_stats=%d\n",
           tag, g_samples, g_blocks, g_end_n, (unsigned long long)g_end_end,
           (long long)((VOICED_BLK + SILENT_BLK) * BLOCK), src);
    apx_free(h);
    return 0;
}

int main(void) {
    printf("== A. silence_hold_ms 是否作为独立参数存在 ==\n");
    {
        ApxHandle* h = apx_new();
        int rc = apx_configure(h, "{\"in_sample_rate\":16000,\"in_channels\":1,\"speech_pad_ms\":96,\"silence_hold_ms\":500}");
        printf("rc=%d（2002 = 明确拒绝；错误信息见库日志/头文件 §15）\n", rc);
        apx_free(h);
    }

    printf("\n== B. 直通模式（默认，不按 VAD 截断）==\n");
    run("{\"in_sample_rate\":16000,\"in_channels\":1,\"speech_pad_ms\":96}",  "pass  pad=96 ");
    run("{\"in_sample_rate\":16000,\"in_channels\":1,\"speech_pad_ms\":300}", "pass  pad=300");

    printf("\n== C. 门控模式（pad 决定尾部静音上传多久）==\n");
    run("{\"in_sample_rate\":16000,\"in_channels\":1,\"speech_pad_ms\":96,\"vad_gate_audio\":true}",   "gate  pad=96  ");
    run("{\"in_sample_rate\":16000,\"in_channels\":1,\"speech_pad_ms\":300,\"vad_gate_audio\":true}",  "gate  pad=300 ");
    run("{\"in_sample_rate\":16000,\"in_channels\":1,\"speech_pad_ms\":1000,\"vad_gate_audio\":true}", "gate  pad=1000");
    return 0;
}
