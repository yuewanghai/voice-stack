/* 队列打满取证：在 task-started 被 mock 延迟期间，按采集层的“失败即退避重试
 * 同一段音频”策略 burst 喂 256 ms 块，统计服务端实收字节与唯一输入字节。
 * 若实收 > 唯一输入，即为 feed_pcm 部分入队 + 重试导致的重复。
 * 用法：QASR_ENDPOINT=ws://... QWEN_ASR_API_KEY=mock-key ./burst_queue <块数>
 */
#include <dlfcn.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "qwen_asr.h"

static volatile int g_task = 0;
static void on_snap(void *ud, const char *j, size_t n) {
  (void)ud; (void)n;
  if (strstr(j, "\"task\":\"streaming\"") || strstr(j, "\"state\":\"streaming\"")) g_task = 1;
}
static void on_log(void *ud, int lvl, const char *m, size_t n) { (void)ud; (void)lvl; fprintf(stderr, "%s\n", m); (void)n; }
static void ms(int x){ struct timespec t={x/1000,(long)(x%1000)*1000000L}; nanosleep(&t,0); }

int main(int argc, char **argv) {
  int blocks = argc > 1 ? atoi(argv[1]) : 160;
  const char *ep = getenv("QASR_ENDPOINT");
  const char *key = getenv("QWEN_ASR_API_KEY");
  if (!ep || !key) { fprintf(stderr, "need QASR_ENDPOINT / QWEN_ASR_API_KEY\n"); return 1; }
  char cfg[1024];
  snprintf(cfg, sizeof cfg,
    "{\"api_key\":\"%s\",\"endpoint\":\"%s\",\"model\":\"qwen-audio-3.1-asr-flash-message\","
    "\"lease_ttl_ms\":3000,\"debug\":{\"uplink_frame_ms\":128}}", key, ep);
  qwen_asr *h = NULL;
  int rc = qwen_asr_create(cfg, on_snap, on_log, NULL, &h);
  if (rc) { fprintf(stderr, "create=%d\n", rc); return 1; }
  const char *start = "{\"cmd\":\"start\",\"task\":{\"name\":\"burst\"}}";
  rc = qwen_asr_dispatch(h, start, strlen(start));
  if (rc) { fprintf(stderr, "start=%d\n", rc); return 1; }

  /* 256 ms = 8192 B @16k/s16 */
  const size_t blk = 8192;
  unsigned char *buf = malloc(blk);
  memset(buf, 0x11, blk);
  uint64_t calls = 0, retries = 0, accepted_calls = 0;
  size_t unique = 0;
  for (int i = 0; i < blocks; i++) {
    int ok = 0;
    while (!ok) {
      calls++;
      rc = qwen_asr_feed_pcm(h, buf, blk);
      if (rc == 0) { ok = 1; accepted_calls++; unique += blk; }
      else if (rc == 1004) { retries++; ms(20); }
      else { fprintf(stderr, "feed rc=%d block=%d\n", rc, i); return 2; }
    }
    char lease[128];
    snprintf(lease, sizeof lease, "{\"cmd\":\"lease\",\"lease_ms\":1000}");
    qwen_asr_dispatch(h, lease, strlen(lease));
  }
  fprintf(stderr, "[burst] blocks=%d unique_bytes=%zu calls=%" PRIu64 " retries=%" PRIu64 "\n",
          blocks, unique, calls, retries);
  ms(10000);
  const char *stop = "{\"cmd\":\"stop\"}";
  qwen_asr_dispatch(h, stop, strlen(stop));
  /* 等 task-finished（最多 10 s） */
  for (int i = 0; i < 100 && !g_task; i++) ms(100);
  ms(1500);
  qwen_asr_destroy(h);
  return 0;
}
