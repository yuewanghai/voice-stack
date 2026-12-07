#!/usr/bin/env bash
# voice-stack 2.0.4 自检：校验和、版本绑定、符号数、SONAME、头文件宏、文档齐全、可链接性与运行期版本。
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$(pwd)
FAIL=0

say() { printf '%-46s %s\n' "$1" "$2"; }
ok()  { say "$1" "OK"; }
bad() { say "$1" "FAIL: $2"; FAIL=1; }

# 1. 校验和
if sha256sum --status -c MANIFEST.sha256; then ok "MANIFEST.sha256"; else bad "MANIFEST.sha256" "文件缺失或被改"; fi

# 2. VERSION
PV=$(sed -n 's/^product_version=//p' VERSION)
[ "$PV" = "2.0.4" ] && ok "VERSION product_version=2.0.4" || bad "VERSION" "product_version=$PV"
S1V=$(sed -n 's/^soname.audio_preprocessor=//p' VERSION)
S2V=$(sed -n 's/^soname.qwen_asr_core=//p' VERSION)
[ "$S1V" = "libaudio_preprocessor.so.1" ] || bad "VERSION soname.apx" "$S1V"
[ "$S2V" = "libqwen_asr.so.1" ] || bad "VERSION soname.qwen" "$S2V"

# 3. 符号数
C1=$(nm -D --defined-only lib/libaudio_preprocessor.so.1 | grep -c ' T apx_')
C2=$(nm -D --defined-only lib/libqwen_asr.so.1 | grep -c ' T qwen_asr_')
[ "$C1" -eq 14 ] && ok "apx exports=14" || bad "apx exports" "$C1"
[ "$C2" -eq 18 ] && ok "qwen exports=18" || bad "qwen exports" "$C2"

# 4. SONAME
S1=$(readelf -d lib/libaudio_preprocessor.so.1 | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p')
S2=$(readelf -d lib/libqwen_asr.so.1 | sed -n 's/.*SONAME.*\[\(.*\)\].*/\1/p')
[ "$S1" = "libaudio_preprocessor.so.1" ] && ok "apx SONAME=.so.1" || bad "apx SONAME" "$S1"
[ "$S2" = "libqwen_asr.so.1" ] && ok "qwen SONAME=.so.1" || bad "qwen SONAME" "$S2"

# 5. 头文件宏与包内 .so 软链
H1=$(sed -n 's/^#define APX_VERSION "\(.*\)"/\1/p' include/audio_preproc.h)
H2=$(sed -n 's/^#define QWEN_ASR_VERSION "\(.*\)"/\1/p' include/qwen_asr.h)
[ "$H1" = "$PV" ] && ok "APX_VERSION=$H1" || bad "APX_VERSION" "$H1"
[ "$H2" = "$PV" ] && ok "QWEN_ASR_VERSION=$H2" || bad "QWEN_ASR_VERSION" "$H2"
[ -L lib/libaudio_preprocessor.so ] && [ -L lib/libqwen_asr.so ] && ok "lib 软链" || bad "lib 软链" "bare .so 应为软链"

# 6. 文档齐全 + 版本标题
DOCS="docs/audio-preprocessor-design.md docs/audio-preprocessor-design.html
docs/vad-asr-test-plan.md docs/vad-asr-test-plan.html
docs/vad-asr-integration-roadmap.md docs/vad-asr-integration-roadmap.html
docs/audio-preprocessor-README.md docs/qwen-asr-core-README.md
docs/voice-stack-2.0.2-评审核实与处置.md docs/voice-stack-2.0.2-评审核实与处置.html
docs/voice-stack-2.0.3-变更与核实.md docs/voice-stack-2.0.3-变更与核实.html
docs/voice-stack-2.0.4-变更与核实.md docs/voice-stack-2.0.4-变更与核实.html"
DD=0
for f in $DOCS; do
  [ -s "$f" ] || { bad "doc $f" "缺失或为空"; DD=1; }
done
[ "$DD" -eq 0 ] && ok "docs 14 份" || true
grep -q "v2.4" docs/audio-preprocessor-design.html || bad "design html title" "未标 v2.4"
grep -q "v2.4" docs/vad-asr-test-plan.html || bad "test plan html title" "未标 v2.4"
grep -q "2.0.4" docs/voice-stack-2.0.4-变更与核实.html || bad "2.0.4 变更 html" "未标 2.0.4"
ok "docs 标题版本"

# 设计稿引用的 4 张图必须随包，否则 md 渲染断图
N=0
for g in threads-flow segment-state gate-state backend-tiers; do
  [ -s "docs/diagrams/$g.svg" ] && N=$((N+1))
done
[ "$N" -eq 4 ] && ok "docs/diagrams 4 张 svg" || bad "docs/diagrams" "只有 $N 张"

# 7. 编译 + 运行期版本 + 结构体尺寸 + 头文件宏一致性
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
cat > "$TMP/verify.c" <<'C'
#include <stdio.h>
#include <string.h>
#include "audio_preproc.h"
#include "qwen_asr.h"
int main(void) {
    printf("apx=%s abi=%d stats=%zu event=%zu build=%zu eff=%zu | qwen=%s abi=%d stats=%zu\n",
           apx_version(), apx_abi_version(), sizeof(ApxStats), sizeof(ApxEvent),
           sizeof(ApxBuildInfo), sizeof(ApxEffective),
           qwen_asr_version(), qwen_asr_abi_version(), sizeof(QwenAsrStats));
    if (strcmp(apx_version(), "2.0.4") || strcmp(qwen_asr_version(), "2.0.4")) return 3;
    if (apx_abi_version() != 1 || qwen_asr_abi_version() != 1) return 2;
    if (sizeof(ApxStats) != 96 || sizeof(QwenAsrStats) != 88) return 4;
    if (sizeof(ApxEvent) != 72 || sizeof(ApxBuildInfo) != 64 || sizeof(ApxEffective) != 32) return 5;
    if (strcmp(APX_VERSION, apx_version()) || strcmp(QWEN_ASR_VERSION, qwen_asr_version())) return 6;
    return 0;
}
C
if gcc -std=c99 -Wall -Wextra -Iinclude "$TMP/verify.c" -Llib -laudio_preprocessor -lqwen_asr -lm -o "$TMP/verify" \
   && LD_LIBRARY_PATH="$ROOT/lib" "$TMP/verify"; then ok "link + runtime version"; else bad "link/run" "见上方 gcc 输出"; fi

echo
[ "$FAIL" -eq 0 ] && echo "VERIFY PASS (voice-stack $PV)" || { echo "VERIFY FAIL" >&2; exit 1; }
