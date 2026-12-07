#!/usr/bin/env bash
# 最小 CI：构建 → 单测 → ABI 黑盒三条。任何一步失败即退出。
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"
export PATH="$HOME/.cargo/bin:$PATH"
./tools/check_version.sh
cargo build --release
cargo test --release
python3 tools/blackbox_test.py --lib target/release/libqwen_asr.so.3
