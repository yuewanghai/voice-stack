#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

export PATH="${HOME}/.cargo/bin:${PATH}"
export CARGO_NET_OFFLINE=true

RUSTUP="${HOME}/.cargo/bin/rustup"
if [ ! -x "$RUSTUP" ]; then
    echo "voice-stack: rustup 不在 ~/.cargo/bin" >&2
    exit 1
fi
# 系统 /usr/bin/cargo 是 1.81，低于本仓库要求的 1.85；固定用 1.92 工具链。
cargo92() {
    "$RUSTUP" run 1.92 cargo "$@"
}

echo "== 构建 ASR（ABI4） =="
(
    cd src/asr
    CARGO_TARGET_DIR=target/abi4 cargo92 build --release --offline --features abi-v4
    ln -sfn libqwen_asr.so target/abi4/release/libqwen_asr.so.4
)

echo "== 构建采集库 =="
(
    cd src/capture
    cargo92 build --release --offline
    ln -sfn libqwen_capture.so target/release/libqwen_capture.so.4
)

echo "== 构建 UI / 设置 / 密钥环 / Fcitx5 addon =="
cmake -S src/ui -B build/deb-ui \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/usr \
    -DVOICE_UI_WITH_REAL_BACKEND=ON \
    -DVOICE_UI_WITH_FCITX5_ADDON=ON
cmake --build build/deb-ui \
    --target voice-ui voice-stack-settings voice-stack-keyring voicebroker \
    --parallel "$(nproc)"
