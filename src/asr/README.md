# qwen-asr-core（src/asr）

Qwen-Audio-3.1-ASR-Flash-Message 的云端 ASR 会话核心：Rust 内核 + 稳定 C ABI，交付 `libqwen_asr.so.4`。

5.0 的权威说明在 [`docs/modules/asr.md`](../../docs/modules/asr.md)；本文件只做模块入口，不重复接口细节。

## 构建

```bash
export PATH=$HOME/.cargo/bin:$PATH \
  RUSTUP_HOME=$HOME/.rustup CARGO_HOME=$HOME/.cargo \
  RUSTUP_TOOLCHAIN=1.90-x86_64-unknown-linux-gnu

CARGO_TARGET_DIR=target/abi4 cargo build --release --features abi-v4
```

产物：`target/abi4/release/libqwen_asr.so.4`。

## 测试

```bash
cargo test --release
CARGO_TARGET_DIR=target/abi4 cargo test --release --features abi-v4
```

基线：94 passed / 3 ignored；ABI 4 面 22 passed / 2 ignored。

## 边界

- 只接收 PCM，不打开麦克风；采集在 `src/capture`。
- 只推完整 JSON 快照，不推增量。
- 一个句柄同一时刻一个任务、一个 writer；多订阅只广播快照。
- 错误码、状态机、租约、快照字段以 `docs/modules/asr.md` 为准。

历史变更见 `CHANGELOG.md`，3.0.6 及更早的实现只作为回滚参考。
