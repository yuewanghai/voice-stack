#!/usr/bin/env bash
# 断言版本号在 Cargo.toml / 头文件 / CHANGELOG 顶部一致。
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cargo_v=$(grep -m1 '^version = ' "$root/Cargo.toml" | sed 's/.*"\(.*\)".*/\1/')
hdr_v=$(grep -m1 '#define QWEN_ASR_VERSION' "$root/include/qwen_asr.h" | sed 's/.*"\(.*\)".*/\1/')
log_v=$(grep -m1 '^## \[[0-9]' "$root/../../CHANGELOG.md" | sed 's/## \[\([^]]*\)\].*/\1/')
printf 'Cargo.toml=%s\nheader=%s\nCHANGELOG=%s\n' "$cargo_v" "$hdr_v" "$log_v"
if [[ "$cargo_v" != "$hdr_v" || "$cargo_v" != "$log_v" ]]; then
  echo "FAIL: 版本不一致（应三处相同）" >&2
  exit 1
fi
echo "OK: $cargo_v"
