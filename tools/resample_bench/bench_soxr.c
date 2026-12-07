/* soxr 重采样基准（A 组：vendored soxr，项目实际使用的那套）。
 *
 * 生成 8 s / 48 kHz 复合测试信号，按 256 样本一块喂入（对齐 PipeWire quantum），
 * 统计墙钟耗时与每块耗时分布，输出 16 kHz s16 raw 供 analyze.py 分析。
 *
 * 用法: ./bench_soxr <quality> <out.raw>
 *   quality: 1=LQ 2=MQ 4=HQ 6=VHQ（项目默认 HQ=4）
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <time.h>

#ifndef IN_RATE
#define IN_RATE 48000
#endif
#define OUT_RATE 16000
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

extern void *qasr_soxr_create(double in_rate, int quality, int *err);
extern int qasr_soxr_process(void *h, const float *in, size_t ilen, size_t *idone,
                             float *out, size_t olen, size_t *odone);
extern double qasr_soxr_delay(void *h);
extern void qasr_soxr_delete(void *h);

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec / 1e3;
}

int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x < y) ? -1 : (x > y);
}

int main(int argc, char **argv) {
    int quality = (argc > 1) ? atoi(argv[1]) : 4;
    const char *outpath = (argc > 2) ? argv[2] : "/tmp/soxr_out16.raw";
    const char *inpath = (argc > 3) ? argv[3] : NULL;

    /* 有输入文件就按 48k s16 读入（与 PipeWire 组共用同一份源），否则内部生成 */
    size_t n = 0;
    float *in = NULL;
    if (inpath) {
        FILE *fi = fopen(inpath, "rb");
        if (!fi) { perror("fopen in"); return 1; }
        fseek(fi, 0, SEEK_END);
        long sz = ftell(fi);
        fseek(fi, 0, SEEK_SET);
        n = (size_t)sz / 2;
        in = malloc(n * sizeof(float));
        if (!in) return 1;
        int16_t *tmp = malloc(n * sizeof(int16_t));
        if (fread(tmp, 2, n, fi) != n) { fprintf(stderr, "short read\n"); return 1; }
        fclose(fi);
        for (size_t i = 0; i < n; i++) in[i] = (float)tmp[i] / 32767.0f;
        free(tmp);
    } else {
        n = (size_t)(IN_RATE * 8.0);
        in = malloc(n * sizeof(float));
        if (!in) return 1;
        for (size_t i = 0; i < n; i++) {
            double t = (double)i / IN_RATE;
            double v = 0.0;
            if (t < 2.0)            v = 0.5 * sin(2 * M_PI * 1000.0 * t);
            else if (t < 4.0)       v = 0.5 * sin(2 * M_PI * 9000.0 * t);
            else if (t < 6.0)       v = 0.5 * sin(2 * M_PI * 14000.0 * t);
            else if (t >= 6.5 && t < 6.5 + 1.0 / IN_RATE) v = 0.9;
            in[i] = (float)v;
        }
    }
    double secs = (double)n / IN_RATE;

    int err = 0;
    void *h = qasr_soxr_create((double)IN_RATE, quality, &err);
    if (!h) { fprintf(stderr, "create failed err=%d\n", err); return 1; }
    double delay = qasr_soxr_delay(h);

    size_t cap = (size_t)(n * OUT_RATE / IN_RATE) + 65536;
    float *out = calloc(cap, sizeof(float));
    if (!out) return 1;

    const size_t BLK = 256;
    size_t nblocks = (n + BLK - 1) / BLK;
    double *bench = malloc(nblocks * sizeof(double));
    size_t on = 0, nb = 0;

    double t0 = now_us();
    for (size_t off = 0; off < n; off += BLK) {
        size_t len = (off + BLK <= n) ? BLK : (n - off);
        size_t idone = 0, odone = 0;
        double b0 = now_us();
        if (qasr_soxr_process(h, in + off, len, &idone, out + on, cap - on - 8, &odone)) {
            fprintf(stderr, "process error at %zu\n", off);
            return 1;
        }
        double b1 = now_us();
        bench[nb++] = b1 - b0;
        on += odone;
    }
    /* 排空 */
    for (int k = 0; k < 64 && on < cap - 8; k++) {
        size_t idone = 0, odone = 0;
        if (qasr_soxr_process(h, NULL, 0, &idone, out + on, cap - on - 8, &odone)) break;
        on += odone;
        if (odone == 0) break;
    }
    double t1 = now_us();
    qasr_soxr_delete(h);

    FILE *f = fopen(outpath, "wb");
    if (!f) { perror("fopen"); return 1; }
    for (size_t i = 0; i < on; i++) {
        double v = (double)out[i] * 32767.0;
        if (v > 32767.0) v = 32767.0;
        if (v < -32768.0) v = -32768.0;
        int16_t s = (int16_t)lrint(v);
        fwrite(&s, 2, 1, f);
    }
    fclose(f);

    qsort(bench, nb, sizeof(double), cmp_double);
    double sum = 0;
    for (size_t i = 0; i < nb; i++) sum += bench[i];

    printf("quality=%d in=%zu out=%zu\n", quality, n, on);
    printf("group_delay=%.2f samples (%.3f ms @48k)\n", delay, delay / IN_RATE * 1000.0);
    printf("wall_us=%.1f audio_s=%.3f rtf_local=%.6f\n", t1 - t0, secs, (t1 - t0) / 1e6 / secs);
    printf("block_us mean=%.2f p50=%.2f p99=%.2f max=%.2f n=%zu\n",
           sum / nb, bench[nb / 2], bench[(size_t)(nb * 0.99)], bench[nb - 1], nb);
    free(in); free(out); free(bench);
    return 0;
}
