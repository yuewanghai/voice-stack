#!/usr/bin/env bash
# notify.sh —— 需要人介入时用扬声器喊人。
#
# 用法：
#   notify.sh need_you            # 「哥，我这边停住了，等你回来弄一下」
#   notify.sh record              # 「哥，轮到你说话了」
#   notify.sh say "任意一句话"     # 没有预录素材时用 espeak-ng 兜底
#   notify.sh list                # 列出预录素材
#
# 选项（放在语音参数之后）：
#   --times N    重复次数，默认 1
#   --gap SEC    重复间隔秒数，默认 1.5
#   --volume V   媒体流音量 0-1.0，默认 0.85
#   --dry-run    只打印将执行的命令，不放音
#
# 设计约束：
#  * 放音走默认 sink，不改默认设备、不抢音频会话；
#  * 找不到预录素材或播放器失败时，退到 espeak-ng（机械音也算通知到）；
#  * 全程不写用户配置，日志落在工程内 tools/notify/log/notify.log，便于排查没声音的原因。

set -uo pipefail

SELF_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
VOICE_DIR="$SELF_DIR/voices"
LOG_DIR="$SELF_DIR/log"
LOG="$LOG_DIR/notify.log"
RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/1000}"

TIMES=1
GAP=1.5
VOLUME=0.85
DRY_RUN=0

mkdir -p "$LOG_DIR"

log() { printf '%s %s\n' "$(date '+%F %T')" "$*" >>"$LOG"; }

usage() {
    sed -n '3,18p' "$0" | sed 's/^# \{0,1\}//'
}

list_voices() {
    local f
    for f in "$VOICE_DIR"/*.wav; do
        [ -e "$f" ] || continue
        printf '%-12s %8s bytes\n' "$(basename "$f" .wav)" "$(stat -c %s "$f")"
    done
}

play_file() {
    local f=$1
    if command -v pw-play >/dev/null 2>&1; then
        XDG_RUNTIME_DIR="$RUNTIME_DIR" pw-play --volume "$VOLUME" "$f" 2>>"$LOG" && return 0
        log "pw-play 失败，退 paplay"
    fi
    if command -v paplay >/dev/null 2>&1; then
        XDG_RUNTIME_DIR="$RUNTIME_DIR" paplay "$f" 2>>"$LOG" && return 0
        log "paplay 失败，退 aplay"
    fi
    if command -v aplay >/dev/null 2>&1; then
        aplay -q "$f" 2>>"$LOG" && return 0
    fi
    log "三种播放器都失败：$f"
    return 1
}

play_text() {
    local text=$1
    if command -v espeak-ng >/dev/null 2>&1; then
        espeak-ng -v cmn -s 150 -p 60 "$text" 2>>"$LOG" && return 0
    fi
    log "espeak-ng 不可用，无法朗读：$text"
    return 1
}

# 解析参数：第一个非选项参数是 name/text/say/list
NAME=""
TEXT=""
MODE="voice"
while [ $# -gt 0 ]; do
    case "$1" in
        --times) TIMES=${2:-1}; shift 2 ;;
        --gap) GAP=${2:-1.5}; shift 2 ;;
        --volume) VOLUME=${2:-0.85}; shift 2 ;;
        --dry-run) DRY_RUN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        list) list_voices; exit 0 ;;
        say) MODE="text"; TEXT=${2:-}; shift 2 ;;
        *) NAME=$1; shift ;;
    esac
done

run_once() {
    if [ "$MODE" = "text" ]; then
        [ -n "$TEXT" ] || { log "say 需要一句话"; return 2; }
        if [ "$DRY_RUN" = 1 ]; then echo "espeak-ng -v cmn -s 150 -p 60 \"$TEXT\""; return 0; fi
        play_text "$TEXT"
        return $?
    fi
    [ -n "$NAME" ] || { usage; return 2; }
    local f="$VOICE_DIR/$NAME.wav"
    if [ ! -f "$f" ]; then
        log "没有预录素材 $NAME，退 espeak-ng"
        if [ "$DRY_RUN" = 1 ]; then echo "espeak-ng: $NAME"; return 0; fi
        play_text "$NAME"
        return $?
    fi
    if [ "$DRY_RUN" = 1 ]; then echo "pw-play --volume $VOLUME $f"; return 0; fi
    play_file "$f"
}

rc=0
i=0
while [ "$i" -lt "$TIMES" ]; do
    run_once || rc=$?
    i=$((i + 1))
    [ "$i" -lt "$TIMES" ] && sleep "$GAP"
done

log "notify name=$NAME text=$TEXT times=$TIMES volume=$VOLUME rc=$rc"
exit "$rc"
