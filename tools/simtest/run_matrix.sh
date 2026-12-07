#!/usr/bin/env bash
# 模拟测试矩阵驱动：每个用例单独起一个 mock 云端，互不污染。
# 前置：libqwen_asr.so.4 已构建（src/qwen-asr-core/target/abi4/release/）。
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BIN="${BIN:-/tmp/sim_matrix}"
LIB="${QASR_LIB:-$ROOT/src/qwen-asr-core/target/abi4/release/libqwen_asr.so.4}"
PY=python3
PORT_FILE=$(mktemp)
trap 'rm -f "$PORT_FILE"' EXIT

build() {
  if [ ! -x "$BIN" ] || [ "$ROOT/tools/simtest/sim_matrix.cpp" -nt "$BIN" ]; then
    echo "[build] $BIN"
    g++ -O2 -std=c++17 -o "$BIN" "$ROOT/tools/simtest/sim_matrix.cpp" -ldl -lpthread || exit 1
  fi
}

one() {
  local case="$1"; shift
  local envs=("$@")
  : > "$PORT_FILE"
  env "${envs[@]}" $PY "$ROOT/tools/proto_probe/mock_ws.py" 0 > "$PORT_FILE" 2>/dev/null &
  local mock=$!
  for _ in $(seq 1 50); do
    [ -s "$PORT_FILE" ] && break
    sleep 0.1
  done
  local port
  port=$(head -1 "$PORT_FILE")
  if [ -z "$port" ]; then echo "$case: FAILED (mock 未起来)"; kill $mock 2>/dev/null; return 1; fi
  QASR_LIB="$LIB" QASR_TEST_ENDPOINT="ws://127.0.0.1:$port" "$BIN" "$case"
  local rc=$?
  kill $mock 2>/dev/null
  wait $mock 2>/dev/null
  return $rc
}

build || exit 1
fails=0
one normal      || fails=$((fails+1))
one authreject  || fails=$((fails+1))
one lease       || fails=$((fails+1))
one leaseaudio  || fails=$((fails+1))
one nofinish MOCK_NO_FINISH=1 || fails=$((fails+1))
one loop        || fails=$((fails+1))
one sync        || fails=$((fails+1))
one cmdstates MOCK_FINISH_DELAY_MS=300 || fails=$((fails+1))
one destroy     || fails=$((fails+1))
one kill MOCK_KILL_ON_STARTED=1 || fails=$((fails+1))
one frameedge   || fails=$((fails+1))
one paramclamp  || fails=$((fails+1))
one startedge MOCK_START_DELAY_MS=300 || fails=$((fails+1))
one subs_rate   || fails=$((fails+1))

echo "----"
if [ "$fails" -eq 0 ]; then echo "sim matrix: ok (14/14)"; else echo "sim matrix: $fails case(s) failed"; fi
exit $((fails>0))
