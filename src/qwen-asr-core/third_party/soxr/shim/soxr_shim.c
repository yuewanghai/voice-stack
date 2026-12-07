/* soxr 适配垫片：只暴露标量参数的 C 接口，避免 Rust 侧重复声明
 * soxr_io_spec_t / soxr_quality_spec_t 的结构体布局。
 * 上游 soxr 提交 945b592b（声明版本 0.1.3），LGPL-2.1，见 ../LICENCE。
 *
 * 参数顺序刻意与 soxr_process 保持一致：
 *   (handle, in, ilen, idone, out, olen, odone)
 * 早期版本把 idone/out 顺序写反，Rust 侧按错误顺序声明后在 process 里崩溃过一次，
 * 这里保持同序以免再犯。 */
#include "soxr.h"
#include <stddef.h>

void* qasr_soxr_create(double in_rate, int quality, int* err)
{
    soxr_error_t e = NULL;
    soxr_io_spec_t io = soxr_io_spec(SOXR_FLOAT32_I, SOXR_FLOAT32_I);
    soxr_quality_spec_t qs = soxr_quality_spec((unsigned long)quality, 0);
    soxr_t h = soxr_create(in_rate, 16000.0, 1, &e, &io, &qs, NULL);
    if (h == NULL) {
        if (err) *err = 1;
        return NULL;
    }
    if (err) *err = 0;
    return (void*)h;
}

/* 返回 0 表示成功；ilen 可变，in 为 NULL 时表示排空。 */
int qasr_soxr_process(void* handle, const float* in, size_t ilen,
                      size_t* idone, float* out, size_t olen, size_t* odone)
{
    soxr_error_t e = soxr_process((soxr_t)handle, in, ilen, idone, out, olen, odone);
    return e ? 1 : 0;
}

double qasr_soxr_delay(void* handle)
{
    return soxr_delay((soxr_t)handle);
}

void qasr_soxr_delete(void* handle)
{
    soxr_delete((soxr_t)handle);
}
