#!/usr/bin/env bash
# build.sh —— 编译 ask-gateway 的两个可执行文件（纯 C++，无 Python）。
#
#   askwin  Qt WebEngine 窗口
#   askd    宿主：--daemon / --mcp / --ask / --health
#
# qt6-webengine-dev 系统未装且 sudo 被 no_new_privs 挡住，这里改用
# apt-get download + dpkg-deb -x 只取头文件；链接仍用系统 Qt 6.8 运行时。
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DIR="$ROOT/tools/askd"
HDRROOT="$DIR/.qt-headers"
SYS=/usr/include/x86_64-linux-gnu/qt6
MOC="$(find /usr/lib/qt6 /usr/lib/x86_64-linux-gnu/qt6 -name moc -type f 2>/dev/null | head -1)"
LIBS="-l:libQt6WebEngineWidgets.so.6 -l:libQt6WebEngineCore.so.6 -l:libQt6Widgets.so.6 -l:libQt6Gui.so.6 -l:libQt6Network.so.6 -l:libQt6Core.so.6 -lX11 -l:libQt6Network.so.6"

if [ ! -d "$HDRROOT/usr/include/x86_64-linux-gnu/qt6/QtWebEngineWidgets" ]; then
  mkdir -p "$HDRROOT"
  ( cd "$HDRROOT" && apt-get download qt6-webengine-dev >/dev/null 2>&1 \
    && dpkg-deb -x ./*.deb . && rm -f ./*.deb )
fi
EXT="$HDRROOT/usr/include/x86_64-linux-gnu/qt6"

[ -n "$MOC" ] && { "$MOC" "$DIR/bridge.h" -o "$DIR/bridge.moc"; "$MOC" "$DIR/askd.cpp" -o "$DIR/askd.moc"; }

g++ -std=c++17 -fPIC -O2 -Wall -Wextra -I"$DIR" \
  -I"$SYS" -I"$SYS/QtCore" -I"$SYS/QtGui" -I"$SYS/QtWidgets" -I"$SYS/QtNetwork" \
  -I"$EXT" -I"$EXT/QtWebEngineWidgets" -I"$EXT/QtWebEngineCore" -I"$EXT/QtWebChannel" \
  -o "$DIR/askwin" "$DIR/askwin.cpp" $LIBS -l:libQt6WebChannel.so.6

g++ -std=c++17 -fPIC -O2 -Wall -Wextra -I"$DIR" \
  -I"$SYS" -I"$SYS/QtCore" -I"$SYS/QtGui" -I"$SYS/QtWidgets" -I"$SYS/QtNetwork" \
  -o "$DIR/askd" "$DIR/askd.cpp" $LIBS

g++ -std=c++17 -fPIC -O2 -Wall -Wextra -I"$DIR" \
  -I"$SYS" -I"$SYS/QtCore" -I"$SYS/QtGui" -I"$SYS/QtWidgets" -I"$SYS/QtNetwork" \
  -o "$ROOT/tools/asktray/asktray" "$ROOT/tools/asktray/asktray.cpp" \
  -l:libQt6Widgets.so.6 -l:libQt6Gui.so.6 -l:libQt6Network.so.6 -l:libQt6Core.so.6 -lX11

bash "$DIR/chatwin_build.sh"

echo "built: askwin $(stat -c%s "$DIR/askwin") B, askd $(stat -c%s "$DIR/askd") B, asktray $(stat -c%s "$ROOT/tools/asktray/asktray") B"
