# qwen-capture（src/capture）

PipeWire 采集 → ring（库默认 1024 ms；5.0 UI 配 8192 ms） → 16 kHz / mono / S16 → `qwen_asr_feed_pcm`。交付 `libqwen_capture.so.2`。

契约以 [`docs/contracts/capture.md`](../../docs/contracts/capture.md) 为准，特别是：

- 松键时先 `end()` 再 `dispatch("stop")`。
- `feed_pcm` 返回非 0 时音频未被消费，不得推进读指针。
- `set_active(1)` 先清 ring 再恢复写入。
- 只保存 ASR 裸指针，不持有其所有权。

## 构建与测试

```bash
cargo build --release
cargo test
```

`tests/abi_smoke.c`、`header_smoke.c`、`symbol_probe.c` 是 C 侧探针，需单独编译，不计入 `cargo test` 的 7 条。
