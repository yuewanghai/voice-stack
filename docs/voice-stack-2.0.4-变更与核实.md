# voice-stack 2.0.4 变更说明与核实记录

> - 对象：`voice-stack-2.0.4`（两库均为 `2.0.4`，ABI 均为 1，SONAME 均 `.so.1`）
> - 基线：`voice-stack-2.0.3`
> - 主题：把"`silence_hold_ms` 是不是重复参数"从文档争论变成 API 级可复跑判据，然后按实测结论关掉它
> - 日期：2026-12-05

## 1. 结论

**确认为重复参数，不新增字段，改为显式拒绝。**

`silence_hold_ms`（"连续 N 块静音才停上传"）在代码里从来没有实现过，只存在于设计文档的"待定"表。把它和已生效的 `speech_pad_ms` 放在同一套 API 下实测后，两者是**同一个旋钮**：`speech_pad_ms` 在门控模式下就是"语音结束后继续上传多久静音再收尾"。

| 场景 | 配置 | 交付样本数 | 块数 | `SPEECH_END.end` |
| --- | --- | --- | --- | --- |
| 直通（默认 `vad_gate_audio=false`） | `speech_pad_ms=96` | 45056 | 22 | 20480 |
| 直通（默认） | `speech_pad_ms=300` | 45056 | 22 | 20480 |
| 门控 | `speech_pad_ms=96` | 20480 | 10 | 20480 |
| 门控 | `speech_pad_ms=300` | 24576 | 12 | 20480 |
| 门控 | `speech_pad_ms=1000` | 34816 | 17 | 20480 |

输入固定为 10 块有声（1280 ms）+ 12 块静音（1536 ms），合计 45056 样本。

读法：

1. **直通模式下 pad 完全无差别**：库不依据 VAD 截断任何音频，宿主拿到的就是全部输入。此时"hold 上传"没有任何可作用的空间。
2. **门控模式下 pad 精确控制尾部静音上传时长**：96 → 交付恰好到语音末帧（20480）；300 → 多送 256 ms 静音（24576）；1000 → 多送 896 ms（34816）。这正是 `silence_hold_ms` 想表达的行为。
3. **`SPEECH_END.end` 恒为 20480**：pad 只影响"音频送到哪里"，不污染语音段时间轴。这一条是 pad 语义正确性的关键断言，也说明"再多给一个 hold 参数"没有必要。

补充：把 `silence_hold_ms` 直接写进配置，2.0.3 返回笼统的 `2002`（未知配置项）；2.0.4 改为专门报错并点名替代项，宿主一眼能改对。

## 2. 代码改动（仅两处，都不动 ABI）

### 2.1 `config.rs`：拒绝该键，并指向替代项

```rust
"silence_hold_ms" => {
    return bad("silence_hold_ms 已并入 speech_pad_ms（语义等价，见设计 §15 第 5 项 / §20.11）；请改用 speech_pad_ms")
}
```

- 不加字段、不加解析分支、不加运行逻辑；`Config` 布局与 `same_vad_setup` 均不变。
- 行为上唯一变化是"错误信息更具体"，返回码仍是 `2002`。

### 2.2 头文件：修正 `ApxStats.struct_size` 契约

2.0.3 的头文件写 `struct_size /* 恒为 sizeof(ApxStats) */`，但 `apx_get_stats` 的实现是：

```rust
let size = unsafe { (*out).struct_size as usize };
if size < 4 { return APX_ERR_ABI_MISMATCH; }   // 2011
```

也就是说**调用方必须先写 `struct_size`**。宿主按"恒为"的措辞 `memset(0)` 后直接调用，会拿到 `2011` 且数据全是 0。这个坑是写本次探针时踩出来的（第一版探针 `memset` 后没写该字段，`speech_segments` 读出来是 0，而事件里明明有 `SPEECH_END`）。

2.0.4 改为 in/out 双语义，与 `ApxEffective` 的写法对齐：

```c
uint32_t struct_size;   /* in: 调用方先写入 sizeof(ApxStats)（<4 直接返回 2011）；
                           out: 库自身尺寸。memset 后不写该字段调用 get_stats 会拿到 2011。 */
```

## 3. 新增测试

| 用例 | 位置 | 断言 |
| --- | --- | --- |
| `silence_hold_is_covered_by_speech_pad_on_the_api`（V-09） | `tests/pipeline_tests.rs` | ① 配置含 `silence_hold_ms` → `Err`，错误信息同时含 `silence_hold_ms` 与 `speech_pad_ms`；② 直通模式 pad 96 与 300 交付量相同且等于输入总量；③ 门控模式 pad 96/300/1000 交付量单调递增、每档恰好一次 `SPEECH_END`、`end` 恒为 20480；④ 交付量始终小于输入总量（pad 不是无限 hold） |
| `examples/silence_hold_probe.c` | 随包示例 | 上面那张表的原始来源，宿主机上一条 `gcc` 就能复跑；同时演示了 `ApxStats` 必须先写 `struct_size` 的正确用法 |

计数：`cargo test` **31 单元 + 25 集成**（2.0.3 为 31 + 24）；`--no-default-features` **30 + 25**。

## 4. 文档改动

| 位置 | 改动 |
| --- | --- |
| 设计 §19.4 | `silence_hold_ms` 行从"未纳入，待真实流验证"改为"已核实并入 `speech_pad_ms`（2.0.4 关闭）"+ 实测数值 |
| 设计 §15 第 5 / ⑧ 项 | 同上，并说明配置层已显式拒绝该键 |
| 设计 §20.11（新增） | 两条记录：`silence_hold_ms` 收口、`ApxStats.struct_size` 契约更正 |
| 测试方案 §13 V 系列 | 新增 V-09，把"是否重复"写成四条可判定的 API 判据 |
| 本文件 | 2.0.4 变更说明与实测证据 |

## 5. 仍未闭环（与 2.0.3 同一批，未新增）

1. **I-05 推理超时注入钩子**缺失 → B-14 / S-07 / F-21b 的端到端版本仍不可执行。
2. 组件三条观测性 getter（`gate_buf` 深度、推理 p99、超预算游程）属批次 3。
3. `usage.duration` 是否只计语音段，未标定。
4. 设计 §6.1 "ORT 会话可共享"与实现"每句柄一份"不一致，倾向改文档。
5. I-09b：构造期缺 ORT 的失败被 `OnceLock` 永久缓存，同进程不可恢复，当前按"须重启进程"写。
6. Q 系列人工标注集（≥30 min、≥5 说话人、帧级）未启动。

## 6. 关于"ASR 模型自己也会断句"

宿主侧观测到的"一句话结束就自动出 Final、整句重算"来自 ASR 服务端的 `final` 语义（模型/服务侧自己的端点判断），不是 `speech_pad_ms` 触发的，也不是本组件产生的。两者是**两个独立的断句源**：

- 组件侧 `SPEECH_END` 只告诉宿主"这段音频到此为止"，宿主据此调用 `finish_task`；
- ASR 侧可能在音频流中途就自己产出 `final`。

因此桥接层必须容忍"VAD 尚未 `SPEECH_END`、ASR 已 `final`"的时序，并且不能把 ASR 的 `final` 当成重置组件状态的信号。这条已写入设计 §11 的联动说明，2.0.4 不改代码。
