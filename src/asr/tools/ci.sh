#!/usr/bin/env bash
# 最小 CI：版本一致 → ABI 4 构建 → 双测试面 → 黑盒。
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$root"
export PATH="$HOME/.cargo/bin:$PATH"
export RUSTUP_HOME="$HOME/.rustup" CARGO_HOME="$HOME/.cargo" RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu
./tools/check_version.sh

# 3.0.6 回归面
cargo test --release

# ABI 4 面
CARGO_TARGET_DIR=target/abi4 cargo test --release --features abi-v4
CARGO_TARGET_DIR=target/abi4 cargo build --release --features abi-v4

python3 tools/blackbox_test.py --lib target/abi4/release/libqwen_asr.so.4
