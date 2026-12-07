# vendored soxr 来源

- 上游：https://github.com/chirlu/soxr
- 提交：`945b592b70470e29f917f4de89b4281fbbd540c0`（2018-02-24，上游自称 0.1.3）
- 许可：LGPL-2.1，原文见同目录 `soxr-LGPL-2.1.txt`
- 引入方式：源码放在 `src/qwen-asr-core/third_party/soxr/`，由 `build.rs` 用 `cc` 编译并静态链入 `libqwen_asr.so`，**不链接系统 libsoxr**，不修改上游源码。
- 仅新增 `shim/soxr_shim.c`（本项目原创，非上游文件），用于把 `soxr_io_spec_t` / `soxr_quality_spec_t` 的结构体细节挡在 C 侧。
- 验证：`ldd libqwen_asr.so` 不应出现 `libsoxr`。
