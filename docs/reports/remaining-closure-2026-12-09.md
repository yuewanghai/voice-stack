# 剩余问题收口报告（2026-12-09）

## 结论

上一轮列出的“未闭环验证、未做对比测试、未拆分、未重打包”四类事项，代码侧已经收口；系统级安装仍受当前沙箱 `no_new_privs` 限制，需要用户在桌面终端执行一条命令。Debian 12 兼容性没有在本机验证，因为二进制基线是 glibc 2.38+/Qt 6.8。

## 1. Ring 吞吐对比

`src/capture/examples/ring_bench.rs` 增加旧 `Vec<i16>` 切片拷贝模型作为成本下界，与当前 `AtomicI16` 逐样本模型同口径跑 120 s 音频、10 ms 帧、8192 ms 容量。

| 模型 | 每音频秒开销 | 相对 |
|---|---:|---:|
| 旧切片拷贝 | 0.2 µs | 1× |
| AtomicI16 | 13.3 µs | 85× |

绝对成本：13.3 µs / 1 s 音频 ≈ 单核 0.0013%，对采集线程可以忽略。这里的 85× 是“极小的基数被放大”，不等于端到端变慢 85 倍。`single` 模式（含每帧 `peek/commit`）为 17.9 µs/audio-s，`dual_shared` 为 20.0 µs/audio-s。

## 2. Ring 并发压力

新增 `ring::tests::concurrent_writer_reader_and_control_do_not_corrupt_cursor`：

- 生产者写 320,000 个样本；
- 读者 576 样本窗口 `peek`，`commit_if_same` 失败就丢弃旧窗口；
- 控制线程循环 `seek_preroll`、`seek_voice_onset`、`trim_to`、`clear`；
- 断言 `read_pos <= write_pos`、在途不超过容量、读者不饥饿。

capture 全量：**30 passed / 4 ignored**。本机没有 nightly，也没有 valgrind/heaptrack，未跑 TSan；正确性由原子模型、代际校验和该压力用例共同覆盖，不宣称已经做过数据竞争检测。

## 3. stats 契约

`qwen_capture_stats` 与 `qwen_asr_stats` 统一：

- `need = json.len() + 1`，含结尾 NUL；
- `buf == null` 回填 `need`；
- `cap >= need` 可写，写 JSON + NUL，`*len = need`；
- `cap < need` 只回填 `need`，不写缓冲。

C++ 侧统一走 `controller/stats_json_reader.h` 的“探长度→精确分配→二次读取”，避免未来字段增长重新引入固定栈缓冲。

测试：capture、ASR ABI4、UI 三组精确容量/短缓冲用例均通过。

## 4. ABI4 与销毁/取消链路

- `keepalive`、`task` 核心用例在 ABI4 下编译并运行；全量 **98 passed / 3 ignored**。
- `destroy` 在途回调故障注入：回调阻塞 700 ms，`qwen_asr_destroy()` 等待 `Sink.pushing` 静默后才释放；超时走 `mem::forget`，不制造 UAF。
- 真实采集 provisional：prearm → provisional → `cancel()` → 再 `beginProvisional()` 返回 0，**3 passed / 751 ms**。
- 满载下 `startup_send_failure_resumes_once_with_new_task` 曾偶发超过 10 s 轮询边界；上限放宽到 20 s，单跑与整包复跑均通过。

## 5. 模块拆分

| 文件 | 拆分前 | 拆分后 | 新模块 |
|---|---:|---:|---|
| `session_core.cpp` | 1423 | 1296 | `session_core_delivery.cpp` 128 行 |
| `asr_capture_backend.cpp` | 1420 | 1344 | `asr_capture_slots.cpp` 65 行 |
| `abi_v4.rs` | 1490 | 1414 | `abi_v4_lease.rs` 82 行 |

另抽出 `controller/probe.h`，session 与 backend 不再各留一份 `probeEvent`。

## 6. 打包与兼容性

- 新包：`voice-stack_5.0.0~alpha2-1_amd64.deb`，3.3 MB；
- SHA256：`d174b38b15f45e5c8074a020d9df752b9bdd210c181713f20b94f7f097c45cd0`；
- 包内 `voice-ui` 已用隔离 `XDG_RUNTIME_DIR` 离屏渲染一帧成功（760×150）。

依赖基线：`libc6 >= 2.38`、`libqt6core6 >= 6.8.0`、`fcitx5 >= 5.1.12`。因此：

- Deepin 25：匹配当前基线；
- Debian 13（trixie）：glibc 满足，Qt 版本需核对；
- Debian 12：glibc 2.36、Qt 6.4，不满足，不能直接装；
- Ubuntu 24.04：glibc 满足，但 Qt 6.4 不满足 `>= 6.8.0`。

要覆盖 Debian 12，必须在 Debian 12 环境重新构建，不能靠改依赖声明“兼容”。

## 7. 系统安装状态

当前 shell 带 `no new privileges`，`sudo` 被内核阻止；`systemctl --user` 里仍是 alpha1 的 `/usr/lib/voice-stack/voice-ui --real --broker`。新包只完成构建、解包和冒烟，没有覆盖 `/usr`。

在桌面终端执行：

```bash
sudo apt install ./voice-stack_5.0.0~alpha2-1_amd64.deb
systemctl --user restart voice-stack-ui.service
voice-stack-status
```

安装后需要实机验收：F8 按下/松开、连续说话、快速重按、Fcitx5 焦点框注入、Esc 取消、锁屏/敏感框阻断。

## 8. 仍存在的边界

- ORT 1.22 仍是 `Suggests`，系统只有 1.21 时 VAD 回退能量门；真实 VAD 需 `ORT_DYLIB_PATH` 指向 1.22.1。
- 没有 Docker/Podman，未做 Debian 12 容器重建。
- `destroy` 测试覆盖在途快照回调，不覆盖会话线程完全卡死；后者仍靠 800+200 ms 超时和泄漏兜底。
