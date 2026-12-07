#!/bin/sh
# 编译 soxr 重采样基准。编译参数与 src/qwen-asr-core/build.rs 的 compile_soxr() 一致：
# 16 个源文件中，cr64s / pffft64s / util64s 需 -mavx，其余用 -msse2。
set -e
cd "$(dirname "$0")"
ROOT="../../src/qwen-asr-core/third_party/soxr"
OUT=/tmp/rbench
mkdir -p "$OUT"

PLAIN="soxr.c data-io.c filter.c dbesi0.c fft4g64.c cr.c cr32.c fft4g32.c cr64.c vr32.c cr32s.c pffft32s.c util32s.c"
AVX="cr64s.c pffft64s.c util64s.c"

CFLAGS="-O3 -std=c99 -fno-strict-aliasing -DSOXR_LIB -I $ROOT/src -I $ROOT/shim"

for f in $PLAIN; do
    gcc $CFLAGS -msse2 -c "$ROOT/src/$f" -o "$OUT/${f%.c}.o"
done
for f in $AVX; do
    gcc $CFLAGS -mavx -c "$ROOT/src/$f" -o "$OUT/${f%.c}.o"
done
gcc $CFLAGS -msse2 -c "$ROOT/shim/soxr_shim.c" -o "$OUT/soxr_shim.o"

gcc -O3 -std=c99 -fno-strict-aliasing -I "$ROOT/shim" \
    bench_soxr.c "$OUT"/*.o -lm -o "$OUT/bench_soxr"

echo "built: $OUT/bench_soxr"
