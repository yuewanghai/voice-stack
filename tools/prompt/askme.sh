#!/usr/bin/env bash
# askme.sh —— 弹窗 + 语音喊人 + 点按钮说话/打字 → 拿回答案继续。
#
#   tools/prompt/askme.sh "要 A 还是 B？" [超时秒=120] [最长录音秒=20]
#
# 成功：stdout 打印 "ANSWER: <内容>"，退出码 0
# 取消：退出码 2；超时：退出码 3
set -u
cd "$(dirname "$0")/../.." || exit 1
Q="${1:-}"; TO="${2:-120}"; MAXREC="${3:-20}"
[ -z "$Q" ] && { echo "用法: askme.sh \"问题\" [超时秒] [最长录音秒]" >&2; exit 2; }

OUT=$(mktemp /tmp/askme_ans_XXXX.json)
python3 tools/prompt/ask_gui.py --question "$Q" --out "$OUT" --timeout "$TO" --max-record "$MAXREC"
RC=$?
case $RC in
  0) python3 - "$OUT" <<'PY'
import json,sys
try:
    d=json.load(open(sys.argv[1],encoding='utf-8'))
except Exception:
    print("ANSWER: "); raise SystemExit(0)
print("ANSWER: "+d.get("answer",""))
PY
     ;;
  2) echo "（用户取消）" >&2 ;;
  3) echo "（等待超时，未作答）" >&2 ;;
  *) echo "（界面异常退出 rc=$RC）" >&2 ;;
esac
rm -f "$OUT"
exit $RC
