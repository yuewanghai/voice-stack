#!/usr/bin/env bash
# 构建 + 校验导出符号 + 生成宿主可用布局（§17.4 发布形态）。
# 产品版本 2.0.3；SONAME/文件名主版本仍为 1（APX_ABI_VERSION = 1，ABI 未破坏）。
set -euo pipefail
cd "$(dirname "$0")/.."
export PATH="$HOME/.cargo/bin:$PATH"

cargo build --release --offline
OUT=dist
rm -rf "$OUT"
mkdir -p "$OUT/lib" "$OUT/include"

VER=$(grep -m1 '^version = ' Cargo.toml | cut -d'"' -f2)
SO=target/release/libaudio_preprocessor.so
cp "$SO" "$OUT/lib/libaudio_preprocessor.so.1"
ln -sf libaudio_preprocessor.so.1 "$OUT/lib/libaudio_preprocessor.so"
cp include/audio_preproc.h "$OUT/include/"
printf 'product_version=%s\nabi_version=1\nsoname=libaudio_preprocessor.so.1\n' "$VER" > "$OUT/VERSION"

# libfvad 采用运行期 dlopen；把同目录的 libfvad.so 一并打包（RPATH=$ORIGIN）。
FVAD_SO="${FVAD_DYLIB_PATH:-vendor/libfvad/libfvad.so}"
if [ -f "$FVAD_SO" ]; then
  cp "$FVAD_SO" "$OUT/lib/libfvad.so"
else
  echo "WARN: 未找到 libfvad.so（$FVAD_SO），安装包将依赖系统已安装版本" >&2
fi

COUNT=$(nm -D --defined-only "$OUT/lib/libaudio_preprocessor.so.1" | grep -c ' T apx_')
if [ "$COUNT" -ne 14 ]; then
  echo "FATAL: exported apx_* symbols = $COUNT, expected 14" >&2
  exit 1
fi
SONAME=$(readelf -d "$OUT/lib/libaudio_preprocessor.so.1" | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p')
if [ "$SONAME" != "libaudio_preprocessor.so.1" ]; then
  echo "FATAL: SONAME=$SONAME, expected libaudio_preprocessor.so.1" >&2
  exit 1
fi
echo "version=$VER exports=$COUNT soname=$SONAME ok"
ls -l "$OUT/lib" "$OUT/include"
