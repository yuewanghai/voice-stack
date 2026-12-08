#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PREFIX="${1:-$HOME/.local}"
LIBDIR="$PREFIX/lib/fcitx5"
CONFDIR="$PREFIX/share/fcitx5/addon"
SYSTEM_LIBDIR="/usr/lib/x86_64-linux-gnu/fcitx5"

if [[ ! -f "$ROOT/build/ui/libvoicebroker.so" ]]; then
    echo "缺少 $ROOT/build/ui/libvoicebroker.so，请先构建 voicebroker。" >&2
    exit 1
fi
if [[ ! -d "$SYSTEM_LIBDIR" ]]; then
    SYSTEM_LIBDIR="/usr/lib/fcitx5"
fi

mkdir -p "$LIBDIR" "$CONFDIR"
STAMP="$(date +%Y%m%d-%H%M%S)"
if [[ -f "$LIBDIR/libvoicebroker.so" ]]; then
    cp "$LIBDIR/libvoicebroker.so" "$LIBDIR/libvoicebroker.so.$STAMP.bak"
fi
install -m 0755 "$ROOT/build/ui/libvoicebroker.so" "$LIBDIR/libvoicebroker.so"
install -m 0644 "$ROOT/src/ui/fcitx5/voicebroker.conf" "$CONFDIR/voicebroker.conf"

echo "已安装: $LIBDIR/libvoicebroker.so"
echo "配置:   $CONFDIR/voicebroker.conf"
echo
echo "Fcitx5 不会自动搜索 $LIBDIR；启动时必须带上："
echo "  export FCITX_ADDON_DIRS=\"$SYSTEM_LIBDIR:$LIBDIR\""
echo "  fcitx5 -r -d   # 已有实例时用 -r/--replace，避免 DBus 冲突卸载全部 addon"
echo
echo "若要立刻重启当前会话："
echo "  fcitx5-remote -e; sleep 2; env FCITX_ADDON_DIRS=\"$SYSTEM_LIBDIR:$LIBDIR\" fcitx5 -r -d"
