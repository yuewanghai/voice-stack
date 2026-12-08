#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="$ROOT/debian/voice-stack"
PRODUCT_VERSION="$(sed -n 's/^product_version=//p' "$ROOT/VERSION")"
FCITX_CORE_VERSION="$(pkg-config --modversion Fcitx5Core)"

rm -rf "$DEST"

echo "== 安装 CMake 产物 =="
DESTDIR="$DEST" cmake --install "$ROOT/build/deb-ui" --prefix /usr --component ui
DESTDIR="$DEST" cmake --install "$ROOT/build/deb-ui" --prefix /usr --component addon

echo "== 安装公开入口与脚本 =="
install -Dm755 "$ROOT/tools/voice-stack-ui"       "$DEST/usr/bin/voice-stack-ui"
install -Dm755 "$ROOT/tools/voice-stack-config"   "$DEST/usr/bin/voice-stack-config"
install -Dm755 "$ROOT/tools/voice-stack-status"   "$DEST/usr/bin/voice-stack-status"
install -Dm755 "$ROOT/tools/voice-stack-autostart" "$DEST/usr/bin/voice-stack-autostart"

echo "== 安装私有运行库 =="
install -Dm755 "$ROOT/src/asr/target/abi4/release/libqwen_asr.so.4" \
    "$DEST/usr/lib/voice-stack/libqwen_asr.so.4"
install -Dm755 "$ROOT/src/capture/target/release/libqwen_capture.so.4" \
    "$DEST/usr/lib/voice-stack/libqwen_capture.so.4"

echo "== 生成 desktop / systemd / addon 配置 =="
install -d "$DEST/usr/share/applications" \
           "$DEST/usr/lib/systemd/user" \
           "$DEST/etc/xdg/autostart" \
           "$DEST/usr/share/fcitx5/addon"

sed "s|@CONFIG_BIN@|/usr/bin/voice-stack-config|g" \
    "$ROOT/packaging/voice-stack-config.desktop" \
    > "$DEST/usr/share/applications/voice-stack-config.desktop"
sed "s|@SETTINGS_BIN@|/usr/bin/voice-stack-settings|g" \
    "$ROOT/packaging/voice-stack-settings.desktop" \
    > "$DEST/usr/share/applications/voice-stack-settings.desktop"
sed "s|@BINDIR@|/usr/bin|g" \
    "$ROOT/packaging/voice-stack-ui.service" \
    > "$DEST/usr/lib/systemd/user/voice-stack-ui.service"
sed "s|@AUTOSTART_BIN@|/usr/bin/voice-stack-autostart|g" \
    "$ROOT/packaging/voice-stack-ui.desktop" \
    > "$DEST/etc/xdg/autostart/voice-stack-ui.desktop"

sed -e "s|^Version=.*|Version=${PRODUCT_VERSION}|" \
    -e "s|core:[0-9.]*|core:${FCITX_CORE_VERSION}|" \
    "$ROOT/src/ui/fcitx5/voicebroker.conf" \
    > "$DEST/usr/share/fcitx5/addon/voicebroker.conf"

chmod 0644 \
    "$DEST/usr/share/applications/voice-stack-config.desktop" \
    "$DEST/usr/share/applications/voice-stack-settings.desktop" \
    "$DEST/usr/lib/systemd/user/voice-stack-ui.service" \
    "$DEST/etc/xdg/autostart/voice-stack-ui.desktop" \
    "$DEST/usr/share/fcitx5/addon/voicebroker.conf"

echo "== 校验私有库 RUNPATH =="
if ! readelf -d "$DEST/usr/lib/voice-stack/voice-ui" | grep -Fq 'Library runpath: [$ORIGIN]'; then
    echo "voice-ui 的 RUNPATH 不是 \$ORIGIN" >&2
    exit 1
fi
