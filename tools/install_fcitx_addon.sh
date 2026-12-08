#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

SYSTEM_LIBDIR="/usr/lib/x86_64-linux-gnu/fcitx5"
if [[ ! -d "$SYSTEM_LIBDIR" ]]; then
    SYSTEM_LIBDIR="/usr/lib/fcitx5"
fi
SYSTEM_CONFDIR="/usr/share/fcitx5/addon"

SYSTEM=0
if [[ "${1:-}" == "--system" ]]; then
    SYSTEM=1
fi

if [[ "$SYSTEM" -eq 1 ]]; then
    PREFIX="/usr"
    LIBDIR="$SYSTEM_LIBDIR"
    CONFDIR="$SYSTEM_CONFDIR"
else
    PREFIX="${1:-$HOME/.local}"
    LIBDIR="$PREFIX/lib/fcitx5"
    CONFDIR="$PREFIX/share/fcitx5/addon"
fi

if [[ ! -f "$ROOT/build/ui/libvoicebroker.so" ]]; then
    echo "缺少 $ROOT/build/ui/libvoicebroker.so，请先构建 voicebroker。" >&2
    exit 1
fi

SUDO=()
if [[ "$SYSTEM" -eq 1 && "$EUID" -ne 0 ]]; then
    if ! command -v sudo >/dev/null 2>&1; then
        echo "系统级安装需要 root，但当前没有 sudo。" >&2
        exit 1
    fi
    SUDO=(sudo)
fi

"${SUDO[@]}" mkdir -p "$LIBDIR" "$CONFDIR"

STAMP="$(date +%Y%m%d-%H%M%S)"
if [[ -f "$LIBDIR/libvoicebroker.so" ]]; then
    "${SUDO[@]}" cp "$LIBDIR/libvoicebroker.so" "$LIBDIR/libvoicebroker.so.$STAMP.bak"
fi
"${SUDO[@]}" install -m 0755 "$ROOT/build/ui/libvoicebroker.so" "$LIBDIR/libvoicebroker.so"
"${SUDO[@]}" install -m 0644 "$ROOT/src/ui/fcitx5/voicebroker.conf" "$CONFDIR/voicebroker.conf"

echo "已安装: $LIBDIR/libvoicebroker.so"
echo "配置:   $CONFDIR/voicebroker.conf"
echo

if [[ "$SYSTEM" -eq 1 ]]; then
    echo "系统级安装完成；Fcitx5 会自动搜索该目录，不需要 FCITX_ADDON_DIRS，所有用户可用。"
    echo "重启当前会话："
    echo "  fcitx5-remote -e; sleep 2; fcitx5 -r -d"
else
    echo "Fcitx5 不会自动搜索 $LIBDIR；启动时必须带上："
    echo "  export FCITX_ADDON_DIRS=\"$SYSTEM_LIBDIR:$LIBDIR\""
    echo "  fcitx5 -r -d   # 已有实例时用 -r/--replace，避免 DBus 冲突卸载全部 addon"
    echo
    echo "若要立刻重启当前会话："
    echo "  fcitx5-remote -e; sleep 2; env FCITX_ADDON_DIRS=\"$SYSTEM_LIBDIR:$LIBDIR\" fcitx5 -r -d"
fi
