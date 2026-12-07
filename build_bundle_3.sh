#!/usr/bin/env bash
# 组装 voice-stack 3.0 单库发行包（libqwen_asr.so.3）。
# 与 build_bundle.sh（2.0.4 双库联合包）互不影响：不改根 VERSION，也不碰 audio-preprocessor。
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(pwd)
CRATE="$ROOT/src/qwen-asr-core"
export PATH="$HOME/.cargo/bin:$PATH"

VER=$(sed -n 's/^version = "\(.*\)"/\1/p' "$CRATE/Cargo.toml" | head -1)
[ -n "$VER" ] || { echo "Cargo.toml 缺 version" >&2; exit 1; }
echo "version=$VER"

# 1. 三处版本一致：Cargo.toml / 头文件宏 / CHANGELOG 最新条目
grep -q "#define QWEN_ASR_VERSION \"$VER\"" "$CRATE/include/qwen_asr.h" \
  || { echo "qwen_asr.h 版本宏未同步（应为 $VER）" >&2; exit 1; }
grep -q "## \[$VER\]" "$CRATE/CHANGELOG.md" \
  || { echo "CHANGELOG 缺 [${VER}] 条目" >&2; exit 1; }

# 2. 构建 + CI（单测 + 黑盒）
( cd "$CRATE" && ./tools/ci.sh )

LIB="$CRATE/target/release/libqwen_asr.so.3"
SONAME=$(readelf -d "$LIB" | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p')
[ "$SONAME" = "libqwen_asr.so.3" ] || { echo "SONAME=$SONAME，应为 libqwen_asr.so.3" >&2; exit 1; }
SYMS=$(nm -D --defined-only "$LIB" | grep -c ' T qwen_asr_')
[ "$SYMS" -eq 21 ] || { echo "导出符号 $SYMS 个，应为 21" >&2; exit 1; }

# 3. 组装
OUT="$ROOT/build/voice-stack-$VER"
rm -rf "$OUT"
mkdir -p "$OUT/lib" "$OUT/include" "$OUT/docs" "$OUT/scripts" "$OUT/examples"
cp "$LIB" "$OUT/lib/libqwen_asr.so.3"
ln -sf libqwen_asr.so.3 "$OUT/lib/libqwen_asr.so"
cp "$CRATE/include/qwen_asr.h" "$OUT/include/"
cp "$CRATE/README.md" "$OUT/README.md"
cp "$CRATE/CHANGELOG.md" "$OUT/CHANGELOG.md"
cp "$ROOT/docs/voice-stack-3.0-设计规范.md" "$ROOT/docs/voice-stack-3.0-设计规范.html" "$OUT/docs/"
cp "$ROOT/docs/voice-stack-3.0-测试方案.md" "$ROOT/docs/voice-stack-3.0-测试方案.html" "$OUT/docs/"
cp "$CRATE/examples/ctrl_talk.c" "$OUT/examples/" 2>/dev/null || true
cat > "$OUT/VERSION" <<VEREOF
product_version=$VER
release_date=$(date +%Y-%m-%d)
package=single-lib
abi.qwen_asr_core=3
soname.qwen_asr_core=libqwen_asr.so.3
exports=21
VEREOF

# 4. 包内自检
cat > "$OUT/scripts/verify.sh" <<'VERIFY'
#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
PV=$(sed -n 's/^product_version=//p' VERSION)
H=$(sed -n 's/^#define QWEN_ASR_VERSION "\(.*\)"/\1/p' include/qwen_asr.h)
[ "$PV" = "$H" ] && echo "VERSION/头文件一致：$PV" || { echo "版本不一致: $PV vs $H" >&2; exit 1; }
S=$(readelf -d lib/libqwen_asr.so.3 | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p')
[ "$S" = "libqwen_asr.so.3" ] || { echo "SONAME=$S" >&2; exit 1; }
N=$(nm -D --defined-only lib/libqwen_asr.so.3 | grep -c ' T qwen_asr_')
[ "$N" -eq 21 ] || { echo "导出符号 $N" >&2; exit 1; }
sha256sum --status -c MANIFEST.sha256 && echo "MANIFEST OK"
echo "verify: OK"
VERIFY
chmod +x "$OUT/scripts/verify.sh"

( cd "$OUT" && find . -type f ! -name MANIFEST.sha256 -print0 | sort -z | xargs -0 sha256sum > MANIFEST.sha256 )

TAR="$ROOT/build/voice-stack-$VER-linux-x64.tar.gz"
tar -czf "$TAR" -C "$ROOT/build" "voice-stack-$VER"
echo "built $TAR  $(du -h "$TAR" | cut -f1)"
