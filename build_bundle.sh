#!/usr/bin/env bash
# 组装 voice-stack 联合发行包：两库 .so + 双头文件 + 源码 + 全部文档 + 自检脚本 + MANIFEST。
# 用法：bash build_bundle.sh   （在包含 README.md / VERSION 的包根目录执行）
set -euo pipefail
cd "$(dirname "$0")"
VER=$(sed -n 's/^product_version=//p' VERSION)
[ -n "$VER" ] || { echo "VERSION 缺少 product_version" >&2; exit 1; }
echo "version=$VER"

# 1. 两库版本必须一致，否则拒绝打包
A=$(sed -n 's/^version = "\(.*\)"/\1/p' src/audio-preprocessor/Cargo.toml | head -1)
Q=$(sed -n 's/^version = "\(.*\)"/\1/p' src/qwen-asr-core/Cargo.toml | head -1)
[ "$A" = "$VER" ] || { echo "audio-preprocessor Cargo version=$A ≠ $VER" >&2; exit 1; }
[ "$Q" = "$VER" ] || { echo "qwen-asr-core Cargo version=$Q ≠ $VER" >&2; exit 1; }

# 2. 头文件宏必须与 VERSION 一致
grep -q "#define APX_VERSION \"$VER\"" include/audio_preproc.h || { echo "audio_preproc.h 版本宏未同步" >&2; exit 1; }
grep -q "#define QWEN_ASR_VERSION \"$VER\"" include/qwen_asr.h || { echo "qwen_asr.h 版本宏未同步" >&2; exit 1; }

# 3. 库产物存在且 bare .so 是软链
for f in lib/libaudio_preprocessor.so.1 lib/libqwen_asr.so.1 lib/libfvad.so; do
  [ -s "$f" ] || { echo "缺 $f" >&2; exit 1; }
done
[ -L lib/libaudio_preprocessor.so ] || { echo "lib/libaudio_preprocessor.so 不是软链" >&2; exit 1; }
[ -L lib/libqwen_asr.so ] || { echo "lib/libqwen_asr.so 不是软链" >&2; exit 1; }

# 4. 文档与图必须齐
for f in docs/audio-preprocessor-design.md docs/audio-preprocessor-design.html \
         docs/vad-asr-test-plan.md docs/vad-asr-test-plan.html \
         docs/vad-asr-integration-roadmap.md docs/vad-asr-integration-roadmap.html \
         docs/audio-preprocessor-README.md docs/qwen-asr-core-README.md \
         "docs/voice-stack-2.0.2-评审核实与处置.md" "docs/voice-stack-2.0.2-评审核实与处置.html" \
         "docs/voice-stack-2.0.3-变更与核实.md" "docs/voice-stack-2.0.3-变更与核实.html" \
         docs/diagrams/threads-flow.svg docs/diagrams/segment-state.svg \
         docs/diagrams/gate-state.svg docs/diagrams/backend-tiers.svg; do
  [ -s "$f" ] || { echo "缺 $f" >&2; exit 1; }
done

# 5. 生成 MANIFEST（排除自身、构建中间产物、tools）
find . -type f ! -name MANIFEST.sha256 \
  ! -path './src/audio-preprocessor/target/*' \
  ! -path './src/qwen-asr-core/target/*' \
  ! -path './src/audio-preprocessor/dist/*' \
  ! -path './tools/*' \
  ! -path './build/*' \
  -print0 | sort -z | xargs -0 sha256sum > MANIFEST.sha256

# 6. 打包（保留软链，排除中间产物）
OUT=../voice-stack-$VER.tar.gz
mkdir -p build && rm -rf "build/voice-stack-$VER"
mkdir -p "build/voice-stack-$VER"
tar -cf - --exclude='./target' --exclude='./dist' --exclude='./build' --exclude='./tools' \
    --exclude='./src/audio-preprocessor/target' --exclude='./src/qwen-asr-core/target' \
    --exclude='./src/audio-preprocessor/dist' . | tar -xf - -C "build/voice-stack-$VER"
tar -czf "$OUT" -C build "voice-stack-$VER"
echo "built $OUT  $(du -h "$OUT" | cut -f1)"
tar -tzf "$OUT" | wc -l
