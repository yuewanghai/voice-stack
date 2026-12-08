#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

export PATH="${HOME}/.cargo/bin:${PATH}"
export CARGO_NET_OFFLINE=true

if ! command -v cargo >/dev/null 2>&1; then
    echo "voice-stack: cargo 不在 PATH 中" >&2
    exit 1
fi

echo "== 构建 ASR（ABI4） =="
(
    cd src/asr
    CARGO_TARGET_DIR=target/abi4 cargo build --release --offline --features abi-v4
    ln -sfn libqwen_asr.so target/abi4/release/libqwen_asr.so.4
)

echo "== 构建采集库 =="
(
    cd src/capture
    cargo build --release --offline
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
