#!/usr/bin/env bash
set -euo pipefail

# 发布前静态校验：版本元数据、关键打包文件、工作区空白错误和可选 DEB 产物。
# 不执行完整编译；测试由 CI 或显式运行 ctest/cargo test 完成。

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

EXPECTED_VERSION="${1:-}"
DEB_PATH="${VOICE_STACK_DEB:-}"

if [[ -z "$DEB_PATH" && $# -ge 2 ]]; then
    DEB_PATH="$2"
fi

fail() {
    echo "release-check: FAIL: $*" >&2
    exit 1
}

changelog_version="$(sed -n '1s/^voice-stack (\([^)]*\)).*/\1/p' debian/changelog)"
[[ -n "$changelog_version" ]] || fail "无法从 debian/changelog 解析版本"

product_version="$(sed -n 's/^product_version=//p' VERSION | tail -1)"
[[ -n "$product_version" ]] || fail "VERSION 缺少 product_version"

if [[ -n "$EXPECTED_VERSION" ]]; then
    [[ "$changelog_version" == "$EXPECTED_VERSION" ]] \
        || fail "changelog 版本 $changelog_version != 期望版本 $EXPECTED_VERSION"
fi

for path in \
    VERSION \
    debian/changelog \
    debian/control \
    debian/rules \
    debian/build.sh \
    debian/stage.sh \
    tools/voice-stack-ui \
    tools/voice-stack-status \
    tools/voice-stack-diagnostics \
    src/ui/CMakeLists.txt; do
    [[ -e "$path" ]] || fail "缺少必需文件 $path"
done

bash -n debian/build.sh
bash -n debian/stage.sh
bash -n tools/voice-stack-ui
bash -n tools/voice-stack-status
bash -n tools/voice-stack-diagnostics

if command -v git >/dev/null 2>&1 && git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    git diff --check
fi

if [[ -n "$DEB_PATH" ]]; then
    [[ -f "$DEB_PATH" ]] || fail "DEB 不存在: $DEB_PATH"
    command -v dpkg-deb >/dev/null 2>&1 || fail "缺少 dpkg-deb"
    deb_version="$(dpkg-deb -f "$DEB_PATH" Version)"
    [[ "$deb_version" == "$changelog_version" ]] \
        || fail "DEB 版本 $deb_version != changelog $changelog_version"
    dpkg-deb -f "$DEB_PATH" Package | grep -qx voice-stack \
        || fail "DEB 包名不是 voice-stack"
fi

echo "release-check: OK ($changelog_version)"
