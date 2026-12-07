#!/usr/bin/env bash
# 真机联动探针：真麦克风 → 采集层 → ASR 4.0 →（mock 或真云端）
# 用法：run_real.sh <秒> <mock|cloud>
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SECS="${1:-10}"
MODE="${2:-mock}"
BIN=/tmp/real_host
SNAP=/tmp/real_snaps_$(date +%H%M%S).jsonl
LOG=/tmp/real_out_$(date +%H%M%S).log
WAV=/tmp/real_$(date +%H%M%S).wav
PORT_FILE=$(mktemp)
MOCK_PID=""
WAV_PID=""

build() {
  gcc -O2 -std=c11 -Wall -Wextra -pthread \
    -I "$ROOT/src/asr/include" -I "$ROOT/src/capture/include" \
    "$ROOT/tools/dev_probe/real_host.c" \
    -L "$ROOT/src/asr/target/abi4/release" -lqwen_asr \
    -L "$ROOT/src/capture/target/release" -lqwen_capture \
    -Wl,-rpath,"$ROOT/src/asr/target/abi4/release" \
    -Wl,-rpath,"$ROOT/src/capture/target/release" \
    -o "$BIN"
}

cleanup() {
  [ -n "$WAV_PID" ] && kill "$WAV_PID" 2>/dev/null
  [ -n "$MOCK_PID" ] && kill "$MOCK_PID" 2>/dev/null
  rm -f "$PORT_FILE"
}
trap cleanup EXIT

build || exit 1

# 真云端密钥放在 config/local.env（已被 .gitignore 排除）。
if [ -f "$ROOT/config/local.env" ]; then
  set -a
  . "$ROOT/config/local.env"
  set +a
fi

case "$MODE" in
mock)
  : >"$PORT_FILE"
  python3 "$ROOT/tools/dev_probe/mock_ws.py" 0 >"$PORT_FILE" 2>/dev/null &
  MOCK_PID=$!
  for _ in $(seq 1 50); do [ -s "$PORT_FILE" ] && break; sleep 0.1; done
  PORT=$(head -1 "$PORT_FILE")
  [ -z "$PORT" ] && { echo "mock 未起来"; exit 1; }
  export QASR_ENDPOINT="ws://127.0.0.1:$PORT"
  export QWEN_ASR_API_KEY="mock-key"
  ;;
cloud)
  K="${QWEN_ASR_API_KEY:-}"
  [ -z "$K" ] && { echo "没找到 QWEN_ASR_API_KEY（见 config/local.env.example）"; exit 1; }
  export QWEN_ASR_API_KEY="$K"
  export QASR_ENDPOINT="${QWEN_ASR_ENDPOINT:-wss://dashscope.aliyuncs.com/api-ws/v1/inference}"
  ;;
*) echo "mode 只能是 mock|cloud"; exit 2 ;;
esac

if command -v pw-record >/dev/null 2>&1; then
  XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/1000}" \
    pw-record --rate 48000 --channels 1 --format s16 "$WAV" >/dev/null 2>&1 &
  WAV_PID=$!
fi

TIMEFORMAT='  [time] real=%3R  user=%3U  sys=%3S'
{ time env XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/1000}" \
  QASR_SNAP_OUT="$SNAP" \
  LD_LIBRARY_PATH="$ROOT/src/asr/target/abi4/release:$ROOT/src/capture/target/release" \
  "$BIN" "$SECS" dev1 ; } 2>&1 | tee "$LOG"
rc=${PIPESTATUS[0]}

if [ -n "$WAV_PID" ]; then
  sleep 0.2
  kill -INT "$WAV_PID" 2>/dev/null
  sleep 0.4
  WAV_PID=""
  if [ -s "$WAV" ]; then
    python3 - "$WAV" <<'PY'
import sys, wave, array
p=sys.argv[1]
try:
    w=wave.open(p,'rb')
    n=w.getnframes(); d=w.readframes(n)
    a=array.array('h'); a.frombytes(d)
    if a:
        peak=max(abs(x) for x in a); rms=int((sum(x*x for x in a)/len(a))**0.5)
    else:
        peak=rms=0
    print(f"  [wav] {p}  {n/w.getframerate():.1f}s  rate={w.getframerate()} ch={w.getnchannels()}"
          f"  RMS={rms}  peak={peak}")
except Exception as e:
    print("  [wav] 读失败:", e)
PY
  fi
fi

echo "  [snap] $SNAP"
echo "  [log] $LOG"
echo "  [text] 最后一条非空 committed_tail："
python3 - "$SNAP" <<'PY'
import json,sys
last=None
try:
    for line in open(sys.argv[1],encoding='utf-8'):
        try: s=json.loads(line)
        except Exception: continue
        if s.get('committed_tail'): last=s
except FileNotFoundError:
    pass
if last:
    print("   ", json.dumps(last.get('committed_tail'), ensure_ascii=False)[:400])
else:
    print("    (空) —— 若 fed_bytes 正常而这里为空，先查麦克风增益/静音门限")
PY
exit $rc
