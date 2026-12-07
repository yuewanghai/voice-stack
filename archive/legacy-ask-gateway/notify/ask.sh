#!/usr/bin/env bash
# ask.sh —— 用语音问一句，等对方回答，再把回答变成文本。
#
#   tools/notify/ask.sh "问题文本" [秒=6]
#
# 流程：TTS 播问题 → 滴一声 → 录 N 秒 → 走 ASR（真云端）→ 打印识别文本。
# 设计成**阻塞调用**：调用方等它返回，拿到文本继续干活，不常驻监听。
#
# 前置：本机有可用的默认 source；demo/run.sh 里有 QWEN_ASR_API_KEY；
#       /tmp/e2e_cloud 已编译（见开发指导 §12.6）。
set -u
cd "$(dirname "$0")/../.." || exit 1

Q="${1:-}"
SECS="${2:-6}"
[ -z "$Q" ] && { echo "用法: ask.sh \"问题\" [秒]" >&2; exit 2; }

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/1000}"
KEY=$(sed -n 's/.*QWEN_ASR_API_KEY="\([^"]*\)".*/\1/p' demo/run.sh | head -1)
[ -z "$KEY" ] && { echo "缺 QWEN_ASR_API_KEY" >&2; exit 2; }

# 1) 问题用 espeak 播（机械音，但清楚）；有预录素材时可以换成 notify.sh
espeak-ng -v cmn -s 145 -p 60 "$Q" 2>/dev/null || true

# 2) 提示音：让对方知道从现在开始说
python3 - <<'PY' 2>/dev/null
import math, struct, wave
sr=16000; n=int(sr*0.2)
w=wave.open('/tmp/ask_beep.wav','wb'); w.setnchannels(1); w.setsampwidth(2); w.setframerate(sr)
w.writeframes(b''.join(struct.pack('<h', int(9000*math.sin(2*math.pi*880*i/sr))) for i in range(n)))
w.close()
PY
pw-play /tmp/ask_beep.wav >/dev/null 2>&1 || paplay /tmp/ask_beep.wav >/dev/null 2>&1 || true

# 3) 录音
timeout $((SECS+1)) parec -d "$(pactl get-default-source)" \
    --format=s16le --rate=16000 --channels=1 > /tmp/ask.raw 2>/dev/null || true

# 4) 电平自检：太低直接说没听到，不浪费云端额度
python3 - <<'PY'
import struct
d=open('/tmp/ask.raw','rb').read(); n=len(d)//2
s=struct.unpack('<%dh'%n, d[:n*2]) if n else []
rms=(sum(v*v for v in s)/n)**0.5 if n else 0
peak=max(abs(v) for v in s) if n else 0
print(f"LEVEL rms={rms:.1f} peak={peak}")
raise SystemExit(0 if peak>3000 else 3)
PY
LV=$?
if [ $LV -ne 0 ]; then
    echo "（没听到声音：峰值低于阈值，麦克风可能没拾音）"
    exit 3
fi

# 5) 走真 ASR
QASR_SNAP_OUT=/tmp/ask_snaps.jsonl QWEN_ASR_API_KEY="$KEY" \
LD_LIBRARY_PATH=src/qwen-asr-core/target/abi4/release \
    timeout 30 /tmp/e2e_cloud /tmp/ask.raw "$SECS" ask >/tmp/ask_run.log 2>&1

python3 - <<'PY'
import json
objs=[json.loads(l) for l in open('/tmp/ask_snaps.jsonl',encoding='utf-8') if l.strip()]
texts=[t['text'] for o in objs for t in o['committed_tail'] if t['text']]
print("听到：" + ("".join(texts) if texts else "（空）"))
PY
