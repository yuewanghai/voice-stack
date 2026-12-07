#!/usr/bin/env bash
# 构建 release 并按 soname 约定整理产物布局：
#   - libqwen_asr.so.1  实体库（ELF SONAME = libqwen_asr.so.1）
#   - libqwen_asr.so    链接期软链
# 产品版本 2.0.3；SONAME 主版本仍为 1（ABI_VERSION = 1，ABI 未破坏）。
set -euo pipefail
cd "$(dirname "$0")/.."
export PATH="$HOME/.cargo/bin:$PATH"
cargo build --release --offline

VER=$(grep -m1 '^version = ' Cargo.toml | cut -d'"' -f2)
cd target/release
rm -f libqwen_asr.so.1
cp -f libqwen_asr.so libqwen_asr.so.1
ln -sf libqwen_asr.so.1 libqwen_asr.so

SONAME=$(readelf -d libqwen_asr.so.1 | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p')
[ "$SONAME" = "libqwen_asr.so.1" ] || { echo "FATAL: SONAME=$SONAME" >&2; exit 1; }
echo "version=$VER soname=$SONAME"
ls -l libqwen_asr.so libqwen_asr.so.1
