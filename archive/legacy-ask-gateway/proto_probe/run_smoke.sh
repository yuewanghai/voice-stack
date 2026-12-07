#!/usr/bin/env bash
# 起 mock WS → 编 C 冒烟 → 跑 → 收尾。不需要网络与密钥。
set -u
cd "$(dirname "$0")/../.." || exit 1
export PATH=/home/yuewanghai/.cargo/bin:$PATH
export RUSTUP_HOME=/home/yuewanghai/.rustup CARGO_HOME=/home/yuewanghai/.cargo
export RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu

cd src/qwen-asr-core || exit 1
CARGO_TARGET_DIR=target/abi4 cargo build --release --features abi-v4 || exit 1
ln -sf libqwen_asr.so target/abi4/release/libqwen_asr.so.4

python3 ../../tools/proto_probe/mock_ws.py 0 > /tmp/mock_ws.port 2>/tmp/mock_ws.err &
MOCK=$!
for _ in $(seq 1 50); do [ -s /tmp/mock_ws.port ] && break; sleep 0.1; done
PORT=$(head -1 /tmp/mock_ws.port)
echo "mock ws on 127.0.0.1:$PORT"

gcc -std=gnu11 -O1 -Wall -Wextra -I include tests/abi4_smoke.c \
    -L target/abi4/release -lqwen_asr -o /tmp/abi4_smoke2 || { kill $MOCK; exit 1; }
QASR_TEST_ENDPOINT="ws://127.0.0.1:$PORT" \
LD_LIBRARY_PATH=target/abi4/release timeout 40 /tmp/abi4_smoke2
RC=$?
kill $MOCK 2>/dev/null
wait $MOCK 2>/dev/null
exit $RC
