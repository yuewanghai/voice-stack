# voice-stack 2.0.3 变更说明与核实记录

> - 产出对象：`voice-stack-2.0.3`（两库均为 `2.0.3`，ABI 均为 1，SONAME 均为 `.so.1`）
> - 基线：`voice-stack-2.0.2`（源码、`.so`、头文件、文档全部随包）
> - 构建环境：Linux x86-64，`rustc 1.90.0 (1159e78c4)`，`cargo 1.100.1`；本机无 ORT 1.22（探测结果为 `ort=0`），`libfvad` 可用
> - 日期：2026-12-05

## 1. 结论摘要

2.0.3 修了 **2 个真实缺陷**（均为条件触发、常规验收不易暴露）、收敛了 **5 处契约/文档缺口**，ABI 未变（14 / 18 符号、`ApxEvent 72 B`、`ApxStats 96 B`、`QwenAsrStats 88 B`、SONAME `.so.1`）。

| # | 问题 | 定级 | 触发条件 | 2.0.3 处置 |
| --- | --- | --- | --- | --- |
| 1 | 运行期切档后门控/预卷容量不重算 | P1 | 任务边界从 Silero(128 ms) 降到 WebRTC(100 ms)，且门控积压接近容量上沿 | `recompute_capacities()` + 2 条内部单测 |
| 2 | 配置重建静默清零统计、时间轴回退 | P1 | `apx_configure` / `apx_update_config` 走全量重建分支 | `adopt_state()` + 重建收敛到单一函数 + 1 条集成测试 + C 探针 |
| 3 | "重建 ≠ reset" 未写入契约 | 文档 | — | 设计 §3.3 列全继承集合 |
| 4 | `pump_gate` 释放时机未写入契约 | 文档 | 开门后不再喂帧，积压不释放 | 设计 §3.2 |
| 5 | S-08 "3 s 积压"踩容量边界 | 文档 | 默认 23 块 = 2944 ms | 测试方案改按块数构造 |
| 6 | §5.2 三条观测性判据与 §5.3 自相矛盾，且引用不存在的 P-05/P-06 | 文档 | — | 三条判据显式标"不可判定"，删悬空编号 |
| 7 | B-05 缺 burst 上界 | 文档 | — | 补 20 s 量级上界 |

## 2. 缺陷 1：运行期切档后容量不重算

### 2.1 事实（2.0.2 代码）

- `pipeline.rs` 的 `Pipeline::new()` 里：

```rust
gate_cap_blocks: (cfg.output_buffer_ms as usize / frame_ms as usize).max(1),
hist_cap_blocks: ((cfg.pre_roll_ms as usize * 16).div_ceil(block_samples)).max(1),
```

- `apply_backend()` 在任务边界把 `self.frame_ms` 从 128 改成 100 时，只清了 `block_acc` / `gate_buf` / `hist`，**没有重算这两个容量**。
- 于是 23 块 × 100 ms = **2300 ms**，而配置声明的 `output_buffer_ms = 3000`。S-08 要求"3 s 积压不丢尾音"，实际 2.3 s 就开始 `GATE_OVERFLOW`。

### 2.2 为什么常规验收看不出来

- 纯 Energy / 无 ORT 的机器上 `frame_ms` 恒为 128，永远不会触发；
- 只有"Silero 连续 3 帧超预算 → 任务边界降级 → 本机 libfvad 可用"这条链路才会走到 `apply_backend(Webrtc)`；
- WebRTC 是第二档兜底，多数功能用例根本不会进入。

### 2.3 处置

`pipeline.rs` 新增：

```rust
fn recompute_capacities(&mut self) {
    let frame_ms = (self.frame_ms as usize).max(1);
    let block_samples = frame_ms * 16;
    self.gate_cap_blocks = (self.cfg.output_buffer_ms as usize / frame_ms).max(1);
    self.hist_cap_blocks = ((self.cfg.pre_roll_ms as usize * 16).div_ceil(block_samples)).max(1);
}
```

调用点两处：`apply_backend()`（切档后）与 `apply_runtime_config()`（轻路径改 `output_buffer_ms` 后）。

新增内部单测（`src/pipeline.rs` 的 `boundary_tests`）：

| 用例 | 断言 |
| --- | --- |
| `backend_switch_recomputes_gate_and_hist_capacity` | 128 ms 时 23 / 2；切 100 ms 后 30 / 2；切回 128 ms 又回到 23 / 2 |
| `light_path_reconfig_recomputes_capacity` | 100 ms 档 `output_buffer_ms` 3000→2000 后容量 30→20 |

两处都显式把 `FVAD_DYLIB_PATH` 指向包内 `vendor/libfvad/libfvad.so`，不依赖系统是否装了 libfvad。

> `hist_cap_blocks` 在两档都取整到 2 块（128 ms→256 ms，100 ms→200 ms），实际预卷都比配置的 192 ms 略多，属"多给不欠"的既有语义（设计 §6.3）。它的重算仍必须保留：一旦 `pre_roll_ms` 调大，帧长不同的差异就会显现。

## 3. 缺陷 2：配置重建静默清零统计、时间轴回退

### 3.1 事实（2.0.2 代码）

```rust
let was_flushed = hd.pipe.as_ref().map(|p| p.is_flushed()).unwrap_or(false);
match Handle::build(cfg) {              // 新 Pipeline：Stats::default() + out_pos = 0
    Ok(mut nh) => { if was_flushed { p.inherit_flushed(); } hd.pipe = nh.pipe; ... }
}
```

- 头文件写的是 `begin_sample` 为"全局 16 kHz 输出域样本索引"、`dropped_samples` "自 reset 起累计"；
- 实际重建后 `out_pos` 归零：宿主按 `begin_sample` 拼时间轴会看到**索引回跳**；
- `ApxStats` 全部归零，而设计只写"`apx_reset()` 清统计"，未说重建也清。

### 3.2 处置

- `Pipeline::adopt_state(out_pos, stats)`：承接旧句柄时间轴与统计；
- 两处重建分支（`apx_configure`、`apx_update_config`）收敛为一个 `rebuild_keeping_state()`：继承 `flushed` + `out_pos` + `stats`，只替换 `hd.pipe`，因此 `hd.cb` / `hd.user` 天然保留；
- 契约定性：**重建不等于 reset**；`apx_reset()` 是唯一清零途径。设计 §3.3 已写明。

### 3.3 证据（C 探针，直接对包内 `.so`）

```text
v08 rc=0 in_before=16384 in_after=16384 blocks_before=8 blocks_after=8
    end1=16384 new_begin=16384 events=99
```

- `in_before == in_after`：统计未清零；
- `new_begin == end1`：时间轴继续，未回退到 0；
- `events` 继续增长：回调仍挂在句柄上；
- `rc=0`：重建被接受（句柄确实在 Idle）。

新增集成测试 `config_rebuild_keeps_callback_timeline_and_stats` 覆盖 `apx_update_config` 与 `apx_configure` 两条分支，并断言 `apx_reset()` 之后统计归零。

> 测试编写注意：`is_idle()` 要求 `!gate_open && gate_buf/hist/block_acc/pending` 皆空。所以用例必须先 `apx_set_emit_gate(0)`，且喂入样本数必须是块长整数倍、输入配置要与喂入数据一致（16 kHz 单声道），否则 `pending` 残留会导致热更返回 2003。这条限制已写进测试方案 V-08。

## 4. 文档侧收敛

| 位置 | 改动 |
| --- | --- |
| 设计 §3.2 | 容量是帧长派生量（`gate_cap = output_buffer_ms / frame_ms`）；默认 23 块 = 2944 ms 不是整 3 s；切档/改配置必须重算；`pump_gate` 只在 `apx_feed_pcm` 与 `apx_set_emit_gate` 内推进，开门后不喂帧不会自动排空 |
| 设计 §3.3 | 重建继承集合（`flushed` / `out_pos` / `ApxStats`）；回调保留；唯一清零途径 `apx_reset()`；前置条件 Idle |
| 设计 §19.5 / §20.10 | 测试计数、C 探针实测输出、逐条修复记录 |
| 测试方案 §5.2 | `VAD p95/p99`（p99 无出口）、`超预算游程`、`队列水位`（组件侧无 getter）三行显式标"当前不可判定" |
| 测试方案 §5.3 | 删除悬空的 `P-05/P-06`，改为指向 §5.2 的三条判据 |
| 测试方案 B-05 | 补 burst 上界：启动缓冲 = `queue_capacity`，128 ms→156 帧≈20.0 s，100 ms→200 帧≈20.0 s |
| 测试方案 B-14（新增） | 切档后容量重算；外部不可注入 → 端到端依赖 I-05，当前由内部单测覆盖 |
| 测试方案 V-08（新增） | 配置重建 ≠ reset 的四条断言 + 编写前置条件 |
| 测试方案 S-08 | 改按块数构造：23 块不丢，第 24 块恰好 1 次 `GATE_OVERFLOW`，`dropped_output_samples` 增量 2048 |
| 测试方案 S-09 | 补 `pump_gate` 释放时机 |

## 5. 验证清单（2.0.3 实跑）

| 项 | 结果 |
| --- | --- |
| `cargo test`（组件） | 31 单元 + 24 集成，全绿 |
| `cargo test --no-default-features`（组件） | 30 + 24，全绿 |
| `cargo test`（core） | 49 通过 + 1 ignored |
| `nm -D --defined-only` | `apx_*` 恰 14 个；core 仍 18 个 |
| `readelf -d` SONAME | `libaudio_preprocessor.so.1` / `libqwen_asr.so.1` |
| 结构体尺寸（C 侧） | `ApxEvent 72` / `ApxStats 96` / `ApxBuildInfo 64` / `ApxEffective 32` |
| C 冒烟 | `version=2.0.3 abi=1`、`build=2.0.3 ort=0 fvad=1 silero_ready=0 webrtc_ready=1`、`blocks=8`、`SMOKE OK` |
| flush 探针 | 二次 flush 全 0；flush 后 feed 2003；轻路径/重建/冷配置后 feed 仍 2003；reset 后 0 |
| 包自检 | `scripts/verify.sh` 退出码 0 |

## 6. 仍然未闭环（不在 2.0.3 范围）

1. **`usage.duration` 口径**：服务端是否只计语音段未标定；§12.6 只作告警、不作门禁。
2. **I-05 推理超时注入钩子**：没有它，B-14 / S-07 / F-21b 的端到端版本仍不可执行。
3. **`gate_buf` 深度 / p99 getter**：批次 3"组件观测性"交付物；在此之前三条指标不可判定。
4. **每句柄一份 ORT 会话** 与设计 §6.1"会话可共享"表述冲突，倾向改文档，未拍板。
5. **`silence_hold_ms`** 是否纳入配置（与 `speech_pad_ms` 语义重叠），待真实流验证。
6. **I-09b**：构造期缺 ORT 的失败被 `OnceLock` 永久缓存，同进程新建句柄不可恢复，当前按"须重启进程"写。
7. **Q 系列人工标注集**（≥30 min、≥5 说话人、帧级）仍未启动。
