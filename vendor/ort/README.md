# ONNX Runtime 1.22.1

`libonnxruntime.so.1.22.1` 用于 `src/capture` 的 Silero VAD。系统自带
`libonnxruntime1.21` 只提供 API 21，而 `ort 2.0.0-rc.10` 需要 API 22；
版本不匹配会导致 VAD 静默回退到能量门。

该库按 MIT 许可随 DEB 一同分发，许可证见同目录 `LICENSE`。
