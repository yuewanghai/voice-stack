#!/usr/bin/env bash
# 一键运行：按住键盘左 Ctrl 说话，松开出文本。
#   bash demo/run.sh            正常用麦克风
#   bash demo/run.sh --selftest 不碰麦克风，用内置素材跑一遍（验证链路）
#
# 注意：本文件内嵌 API key，仅供本机自用，别提交到任何仓库。
set -euo pipefail

cd "$(dirname "$0")/../src/qwen-asr-core"

# 密钥（自用，请勿外传）
export QWEN_ASR_API_KEY="sk-ws-H.XIHMEHP.zsIJ.MEUCIQCFfF2i8x5MyeMiFnJrZKaZ2F2CxRZd1K_F8f8Mz5QsqAIgCPlPcAgGODgAhFwinrUnEVjTlobdsI6LF-0h55AK_mo"
export QWEN_ASR_ENDPOINT="wss://dashscope.aliyuncs.com/api-ws/v1/inference"
export LD_LIBRARY_PATH="$PWD/target/release"
export CTRL_TALK_LOG="$(cd .. && pwd)/demo/logs"
# 尾帧与节流（3.0.6）：TAIL_FRAMES 0–8，默认 0；其余按需透传，如 FLUSH_BACKLOG=2 FLUSH_CATCHUP_X=2
export TAIL_FRAMES="${TAIL_FRAMES:-0}"

if [ ! -f target/release/libqwen_asr.so ]; then
  echo "先构建库：cargo build --release" >&2
  exit 1
fi
ln -sf libqwen_asr.so target/release/libqwen_asr.so.3

mkdir -p ../../demo/bin
gcc -O2 -std=c99 examples/ctrl_talk.c -Iinclude -Ltarget/release \
    -lqwen_asr -lpthread -lm -o ../../demo/bin/ctrl_talk

exec ../../demo/bin/ctrl_talk "$@"
