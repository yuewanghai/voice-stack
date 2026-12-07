/* C 侧 ABI 一致性冒烟：只用公开头文件，编译即验证结构体布局 */
#include "audio_preproc.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static int blocks = 0, overflows = 0, flush_end = 0;

static void on_event(void *user, const ApxEvent *ev) {
    (void)user;
    if (ev->struct_size != sizeof(ApxEvent)) {
        printf("BAD struct_size %u vs %zu\n", ev->struct_size, sizeof(ApxEvent));
        exit(3);
    }
    switch (ev->type) {
    case APX_EVT_AUDIO_BLOCK: blocks++; break;
    case APX_EVT_GATE_OVERFLOW: overflows++; break;
    case APX_EVT_FLUSH_COMPLETED: flush_end = 1; break;
    default: break;
    }
}

int main(void) {
    printf("version=%s abi=%d\n", apx_version(), apx_abi_version());

    ApxEffective eff;
    ApxBuildInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.struct_size = sizeof bi;
    if (apx_get_build_info(&bi) != APX_OK) { puts("build_info failed"); return 1; }
    /* capability invariant：ready 不得突破运行期可用性 */
    if (bi.silero_adapter_ready > bi.onnxruntime_available ||
        bi.webrtc_adapter_ready != bi.webrtc_available) {
        printf("FATAL: capability flags inconsistent (ort=%d silero_ready=%d fvad=%d webrtc_ready=%d)\n",
               bi.onnxruntime_available, bi.silero_adapter_ready,
               bi.webrtc_available, bi.webrtc_adapter_ready);
        return 1;
    }
    printf("build=%s ort=%d fvad=%d silero_ready=%d webrtc_ready=%d struct=%u/%zu\n",
           bi.version, bi.onnxruntime_available, bi.webrtc_available,
           bi.silero_adapter_ready, bi.webrtc_adapter_ready, bi.struct_size, sizeof bi);

    ApxHandle *h = apx_new();
    if (!h) { puts("apx_new NULL"); return 1; }
    if (apx_set_callback(h, on_event, NULL) != APX_OK) { puts("set_callback"); return 1; }
    if (apx_set_emit_gate(h, 1) != APX_OK) { puts("gate"); return 1; }

    memset(&eff, 0, sizeof eff);
    eff.struct_size = sizeof eff;
    if (apx_get_effective(h, &eff) != APX_OK) { puts("effective"); return 1; }
    printf("effective frame_ms=%d backend=%d vad=%d gated=%d latency=%d\n",
           eff.frame_ms, eff.backend, eff.vad_samples, eff.gated, eff.latency_samples);
    if (eff.frame_ms != 128 || eff.vad_samples != 512) { puts("effective mismatch"); return 5; }
    if (eff.latency_samples <= 0) { puts("latency not reported"); return 6; }

    /* 1 秒 48k 立体声 220Hz 正弦 */
    const int n = 48000;
    int16_t *pcm = malloc(sizeof(int16_t) * n * 2);
    for (int i = 0; i < n; i++) {
        int16_t v = (int16_t)(1200.0 * sin(2.0 * 3.1415926 * 220.0 * i / 48000.0));
        pcm[2 * i] = v; pcm[2 * i + 1] = v;
    }
    if (apx_feed_pcm(h, (const uint8_t *)pcm, (size_t)n * 4) != APX_OK) { puts("feed"); return 1; }
    if (apx_flush_tail(h) != APX_OK) { puts("flush"); return 1; }

    ApxStats st;
    memset(&st, 0, sizeof st);
    st.struct_size = sizeof st;
    if (apx_get_stats(h, &st) != APX_OK) { puts("stats"); return 1; }
    printf("blocks=%d events_blocks=%llu segments=%llu overruns=%u residual=%llu flush=%d\n",
           blocks, (unsigned long long)st.output_blocks,
           (unsigned long long)st.speech_segments, st.infer_overrun_count,
           (unsigned long long)st.residual_flushes, flush_end);

    /* 旧结构体前缀语义：只声明 32 字节，库不得越界写坏哨兵 */
    struct { uint32_t struct_size; uint32_t pad; uint64_t a, b, c; uint32_t sentinel; } small;
    small.struct_size = 32; small.pad = 0xDEADBEEF; small.sentinel = 0xA5A5A5A5;
    if (apx_get_stats(h, (ApxStats *)&small) != APX_OK) { puts("small stats"); return 1; }
    if (small.sentinel != 0xA5A5A5A5) { puts("prefix write overran caller buffer"); return 4; }
    printf("prefix struct_size=%u (caller value preserved)\n", small.struct_size);

    apx_reset(h);
    apx_free(h);
    free(pcm);
    if (blocks < 7) { puts("too few blocks"); return 2; }
    puts("SMOKE OK");
    return 0;
}
