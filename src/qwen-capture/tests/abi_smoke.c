/* C ABI 冒烟：create → bind → begin（默认构建应返回 2001）→ stats（探长度 + 取值）→ destroy。
 * 链接：gcc tests/abi_smoke.c -I include -I ../qwen-asr-core/include \
 *            -L target/release -lqwen_capture -o /tmp/cap_smoke
 * 运行：LD_LIBRARY_PATH=target/release /tmp/cap_smoke   （路径含空格，别用 -rpath）
 */
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include "qwen_capture.h"

int main(void) {
    /* 第一件事：查 ABI 版本，不匹配就别往下走 */
    int abi = qwen_capture_abi_version();
    printf("abi_version   %d (expect %d)\n", abi, QWEN_CAPTURE_ABI_VERSION);
    assert(abi == QWEN_CAPTURE_ABI_VERSION);

    qwen_capture *cap = NULL;
    int rc = qwen_capture_create(NULL, &cap);
    printf("create        rc=%d handle=%p\n", rc, (void *)cap);
    assert(rc == 0 && cap != NULL);

    /* 配置校验：非法 ring_ms 必须 1002，不是静默降级 */
    qwen_capture *bad = NULL;
    rc = qwen_capture_create("{\"ring_ms\":640}", &bad);
    printf("create(bad)   rc=%d (expect 1002)\n", rc);
    assert(rc == 1002 && bad == NULL);

    /* 未 bind 就 begin：1003 */
    rc = qwen_capture_begin(cap, "t");
    printf("begin(unbound)rc=%d (expect 1003)\n", rc);
    assert(rc == 1003);

    /* 绑定一个假地址（本层只存指针，不解引用） */
    rc = qwen_capture_bind(cap, (qwen_asr *)(void *)0x1000);
    assert(rc == 0);

    /* 默认构建没有 PipeWire 后端：必须明确失败，不能假装成功 */
    rc = qwen_capture_begin(cap, "smoke");
    printf("begin         rc=%d (expect 2001, no backend in this build)\n", rc);
    assert(rc == 2001);

    /* stats：先探长度（buf=NULL 返回 0） */
    size_t len = 0;
    rc = qwen_capture_stats(cap, NULL, &len);
    printf("stats(probe)  rc=%d need=%zu\n", rc, len);
    assert(rc == 0 && len > 2);

    char buf[512];
    /* 容量不足（故意给 4）：返回 0，且 len 回填所需长度，不越界 */
    size_t small = 4;
    rc = qwen_capture_stats(cap, buf, &small);
    printf("stats(small)  rc=%d need=%zu (expect 0, need>4)\n", rc, small);
    assert(rc == 0 && small == len);

    len = sizeof buf;
    rc = qwen_capture_stats(cap, buf, &len);
    printf("stats         rc=%d json=%s\n", rc, buf);
    assert(rc == 0);
    assert(strstr(buf, "\"resampler\":\"sw\"") != NULL);
    assert(strstr(buf, "\"ring_ms\"") == NULL); /* 尚未实现，不谎报 */

    /* 幂等 end */
    assert(qwen_capture_end(cap) == 0);
    assert(qwen_capture_end(cap) == 0);
    qwen_capture_destroy(cap);
    qwen_capture_destroy(NULL);
    printf("ABI smoke OK\n");
    return 0;
}
