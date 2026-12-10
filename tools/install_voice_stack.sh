#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SYSTEM=0
PREFIX=""
WITH_ADDON="auto"
WITH_AUTOSTART=1
SKIP_BUILD=0

usage() {
    cat <<'EOF'
用法:
  install_voice_stack.sh --system                 安装 UI、运行库、自启动和系统 addon（所有用户）
  install_voice_stack.sh --user                   安装到 ~/.local（当前用户，默认只装 UI）
  可选:
    --addon          同时安装 Fcitx5 addon（--user 时需要设置 FCITX_ADDON_DIRS）
    --no-addon       不安装 Fcitx5 addon
    --no-autostart   不安装 systemd/XDG 自启动
    --skip-build     使用现有 build/ui，不重新配置/构建

系统级安装需要 sudo。UI 配置仍然按用户隔离，首次使用运行 voice-stack-config。
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --system)
            SYSTEM=1
            PREFIX="/usr/local"
            shift
            ;;
        --user)
            SYSTEM=0
            PREFIX="${HOME}/.local"
            shift
            ;;
        --prefix)
            PREFIX="${2:?--prefix 需要目录}"
            shift 2
            ;;
        --no-addon)
            WITH_ADDON=0
            shift
            ;;
        --addon)
            WITH_ADDON=1
            shift
            ;;
        --no-autostart)
            WITH_AUTOSTART=0
            shift
            ;;
        --skip-build)
            SKIP_BUILD=1
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            usage >&2
            exit 2
            ;;
    esac
done

if [[ -z "$PREFIX" ]]; then
    PREFIX="${HOME}/.local"
    SYSTEM=0
fi

if [[ "$PREFIX" == "/usr" || "$PREFIX" == "/usr/local" ]]; then
    SYSTEM=1
fi

SUDO=()
if [[ "$SYSTEM" -eq 1 && "$EUID" -ne 0 ]]; then
    if ! command -v sudo >/dev/null 2>&1; then
        echo "系统级安装需要 sudo" >&2
        exit 1
    fi
    SUDO=(sudo)
fi

if [[ "$WITH_ADDON" == "auto" ]]; then
    if [[ "$SYSTEM" -eq 1 ]]; then
        WITH_ADDON=1
    else
        WITH_ADDON=0
    fi
fi

if [[ ! -f "$ROOT/build/ui/voice-ui" ]]; then
    echo "缺少 $ROOT/build/ui/voice-ui，请先构建：" >&2
    echo "  cmake -S \"$ROOT/src/ui\" -B \"$ROOT/build/ui\" -DCMAKE_BUILD_TYPE=Debug" >&2
    echo "  cmake --build \"$ROOT/build/ui\" -j4" >&2
    exit 1
fi

if [[ "$SKIP_BUILD" -eq 0 ]]; then
    echo "重新配置并构建 voice-ui..."
    cmake -S "$ROOT/src/ui" -B "$ROOT/build/ui" >/dev/null
    cmake --build "$ROOT/build/ui" --target voice-ui voice-stack-settings \
        voice-stack-keyring -j"$(nproc)"
fi

BINDIR="$PREFIX/bin"
LIBDIR="$PREFIX/lib/voice-stack"
APPDIR="$PREFIX/share/applications"
ICONDIR="$PREFIX/share/icons/hicolor"
ASR_LIB="$ROOT/src/asr/target/abi4/release/libqwen_asr.so.4"
CAPTURE_LIB="$ROOT/src/capture/target/release/libqwen_capture.so.4"

if [[ ! -f "$ASR_LIB" || ! -f "$CAPTURE_LIB" ]]; then
    echo "缺少运行库：" >&2
    echo "  $ASR_LIB" >&2
    echo "  $CAPTURE_LIB" >&2
    exit 1
fi

"${SUDO[@]}" install -d "$BINDIR" "$LIBDIR" "$APPDIR"
"${SUDO[@]}" cmake --install "$ROOT/build/ui" --prefix "$PREFIX" --component ui
"${SUDO[@]}" install -m 0755 "$ASR_LIB" "$LIBDIR/libqwen_asr.so.4"
"${SUDO[@]}" install -m 0755 "$CAPTURE_LIB" "$LIBDIR/libqwen_capture.so.4"

for script in voice-stack-ui voice-stack-config voice-stack-status voice-stack-autostart; do
    "${SUDO[@]}" install -m 0755 "$ROOT/tools/$script" "$BINDIR/$script"
done

for size in 16 24 32 48 64 128 256 512; do
    "${SUDO[@]}" install -Dm644 "$ROOT/packaging/icons/voice-stack-${size}.png" \
        "$ICONDIR/${size}x${size}/apps/voice-stack.png"
done

tmp_config_desktop="$(mktemp)"
tmp_settings_desktop="$(mktemp)"
sed "s|@CONFIG_BIN@|$BINDIR/voice-stack-config|g" \
    "$ROOT/packaging/voice-stack-config.desktop" > "$tmp_config_desktop"
sed "s|@SETTINGS_BIN@|$BINDIR/voice-stack-settings|g" \
    "$ROOT/packaging/voice-stack-settings.desktop" > "$tmp_settings_desktop"
"${SUDO[@]}" install -m 0644 "$tmp_config_desktop" "$APPDIR/voice-stack-config.desktop"
"${SUDO[@]}" install -m 0644 "$tmp_settings_desktop" "$APPDIR/voice-stack-settings.desktop"
rm -f "$tmp_config_desktop" "$tmp_settings_desktop"

if [[ "$WITH_AUTOSTART" -eq 1 ]]; then
    if [[ "$SYSTEM" -eq 1 ]]; then
        UNIT_DIR="/usr/lib/systemd/user"
        AUTOSTART_DIR="/etc/xdg/autostart"
    else
        UNIT_DIR="${HOME}/.config/systemd/user"
        AUTOSTART_DIR="${HOME}/.config/autostart"
    fi
    "${SUDO[@]}" install -d "$UNIT_DIR" "$AUTOSTART_DIR"
    tmp_unit="$(mktemp)"
    tmp_desktop="$(mktemp)"
    trap 'rm -f "$tmp_unit" "$tmp_desktop"' EXIT
    sed "s|@BINDIR@|$BINDIR|g" "$ROOT/packaging/voice-stack-ui.service" > "$tmp_unit"
    sed "s|@AUTOSTART_BIN@|$BINDIR/voice-stack-autostart|g" \
        "$ROOT/packaging/voice-stack-ui.desktop" > "$tmp_desktop"
    "${SUDO[@]}" install -m 0644 "$tmp_unit" "$UNIT_DIR/voice-stack-ui.service"
    "${SUDO[@]}" install -m 0644 "$tmp_desktop" "$AUTOSTART_DIR/voice-stack-ui.desktop"
fi

if [[ "$WITH_ADDON" -eq 1 ]]; then
    if [[ "$SYSTEM" -eq 1 ]]; then
        "$ROOT/tools/install_fcitx_addon.sh" --system
    else
        "$ROOT/tools/install_fcitx_addon.sh" "$PREFIX"
    fi
fi

echo
echo "已安装:"
echo "  UI:      $BINDIR/voice-stack-ui"
echo "  运行库:  $LIBDIR"
echo "  状态:    $BINDIR/voice-stack-status"
echo "  配置:    $BINDIR/voice-stack-config"
echo "  设置:    $BINDIR/voice-stack-settings"
echo "  配置入口: $APPDIR/voice-stack-config.desktop"
echo "  设置入口: $APPDIR/voice-stack-settings.desktop"
if [[ "$WITH_AUTOSTART" -eq 1 ]]; then
    echo "  自启动:  ${AUTOSTART_DIR}/voice-stack-ui.desktop"
    echo "  unit:    ${UNIT_DIR}/voice-stack-ui.service"
fi
echo
echo "首次使用（每个用户各执行一次）:"
echo "  voice-stack-config"
echo "  voice-stack-status"
echo
if [[ "$SYSTEM" -eq 1 ]]; then
    echo "系统级 addon 安装后重启 Fcitx5："
    echo "  fcitx5-remote -e; sleep 2; fcitx5 -r -d"
elif [[ "$WITH_ADDON" -eq 0 ]]; then
    echo "注意：本次 --user 安装不含 Fcitx5 addon，F8 录音键不会工作。"
    echo "  需要用户级 addon 时："
    echo "    $0 --user --addon --skip-build"
    echo "    export FCITX_ADDON_DIRS=\"/usr/lib/x86_64-linux-gnu/fcitx5:$HOME/.local/lib/fcitx5\""
    echo "    fcitx5-remote -e; sleep 2; env FCITX_ADDON_DIRS=\"\$FCITX_ADDON_DIRS\" fcitx5 -r -d"
fi
