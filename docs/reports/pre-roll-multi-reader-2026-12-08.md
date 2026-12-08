---
status: report
version: 5.0.0-alpha.1
date: 2026-12-08
verified_commit: f88d965
scope: pre-roll 与 multi-reader 的离线可行性/有效性验证
---

# pre-roll 与 multi-reader 离线验证报告

## 结论

1. **pre-roll 有正收益，但当前 256 ms 不是“足够”的窗口。** 在三条已有录音上，按键前已经开始说话的场景里，0 ms 会丢开头；256 ms 只能补回一部分；512 ms 明显改善；1024 ms 在两条长录音上都恢复到了整句。是否把默认值从 256 提到 512/1024，取决于产品更在意“首字完整”还是“回捞窗口尽量短”。pre-roll 本身不增加首字延迟，主要成本是 ring 保留更久。
2. **multi-reader 的收益明确，但不能只加两个读指针。** 旧 tail 与新 pre-roll 重叠是必然的：真实录音上旧 tail “数据库的一个报表。”与新句开头“一个报表，那么……”重叠 4 个字，占旧 tail 的 50%、新句的 16.7%；另一条录音上旧 tail “对。”被新句“对可以支持。”完整重复。没有 overlap/dedup 策略时，multi-reader 会把“旧尾字截断”换成“旧尾字重复上屏”。
3. **资源成本很低，不是 blocking 因素。** 8192 ms ring 只有 262,144 字节（256 KB）；Rust `Ring` 微基准单读约 2.8 µs/音频秒，双读约 3.3 µs/音频秒；常开 16k/mono 流用 `pw-record` 采样 10 s，峰值 RSS 约 10.4 MB，CPU 约 6 个 tick（约 60 ms/10 s，0.6% 单核）。真正的风险在文本正确性和 cursor 生命周期，不在内存或吞吐。
4. **脚本已经可复用，但还没有改生产代码。** 本报告只验证方案；`src/capture` 的 `active` 三层语义、常开 ring、双 cursor 都未落地。

## 一、测试脚本

### 1. `tools/pre_roll_study.py`

离线加载 WAV，转 16k/mono，自动找有声段，前面补 1 s 静音，在“语音起点 + lead_ms”处设按键 marker。然后按 `preroll_ms` 切片送 Qwen-ASR，比较整句 CER/相似度。

```bash
set -a && source config/local.env && set +a
export DASHSCOPE_API_KEY="${QWEN_ASR_API_KEY}"
python3 tools/pre_roll_study.py \
  --wav /path/to/recording.wav \
  --mode pre-roll \
  --lead-ms 100 \
  --prerolls 0,256,512,1024 \
  --json-out /tmp/pre_roll.json
```

`--mode multi` 会模拟旧会话 release、新会话 press，旧 cursor 取 `[release-old_context, release+tail]`，新 cursor 取 `[press-preroll, end]`，分别送两个 ASR 任务，输出两段文本的重叠字符数和比例。

### 2. `tools/ring_multi_reader_bench.py`

Python 字节级代理基准，比较 baseline / single / dual_shared / dual_queues 的写入、读取、额外拷贝和 Python 峰值内存。它只用于相对关系，绝对值看 Rust 微基准。

### 3. `src/capture/examples/ring_bench.rs`

直接使用生产 `Ring`，在 8192 ms 容量下跑 120 s 音频：

```bash
cd src/capture
PATH=/home/yuewanghai/.rustup/toolchains/1.92-x86_64-unknown-linux-gnu/bin:$PATH \
  cargo run --release --example ring_bench
```

## 二、pre-roll 结果

场景：按键发生在语音起点之后 100 ms，模拟“用户先开口、再按 F8”。这比“先按键再说话”更苛刻；如果按键在语音之前，pre-roll 里主要是静音，不会丢字。

### 2.1 真实录音 `real_183111.wav`

参考文本：`如果需要 AI 帮忙统计一下数据库的一个报表，那么我们应该把它的权限设计为。读取的时候是。`

| pre-roll | 转写 | CER | 相似度 |
|---:|---|---:|---:|
| 0 ms | `AI帮忙统计一下数据库的一个报表，那么我们应该把它的权限设计为？读取的时候是。` | 0.100 | 0.947 |
| 128 ms | 同上 | 0.100 | 0.947 |
| 256 ms | 同上 | 0.100 | 0.947 |
| 512 ms | `要 AI 帮忙统计一下数据库的一个报表，那么我们应该把它的权限设计为。读取的时候是。` | 0.075 | 0.961 |
| 1024 ms | `如果需要AI帮忙统计一下数据库的一个报表，那么我们应该把它的权限设计为。读取的时候是。` | 0.000 | 1.000 |

这条样本里，256 ms 没有改变结果；512 ms 只补回一个“要”；1024 ms 才补回“如果需要”。

### 2.2 真实录音 `08d2b1d0...wav`

参考文本：`然后的话就是。比如说。可以支持。`

| pre-roll | 转写 | CER | 相似度 |
|---:|---|---:|---:|
| 0 ms | `是。比如说。可以支持。` | 0.385 | 0.762 |
| 256 ms | `就是。比如说。可以支持。` | 0.308 | 0.818 |
| 512 ms | `话就是。比如说。可以支持。` | 0.231 | 0.870 |
| 1024 ms | `然后的话就是。比如说。可以支持。` | 0.000 | 1.000 |

这条样本呈单调改善：256 ms 补回“就”，512 ms 补回“话就”，1024 ms 补回“然后的话就”。

### 2.3 TTS 对照 `espeak_short.wav`

参考文本：`这是一次真实语音输入测试。`

| pre-roll | 转写 | CER | 相似度 |
|---:|---|---:|---:|
| 0 ms | `语音输入测试。` | 0.500 | 0.667 |
| 128 ms | `真实语音输入测试。` | 0.333 | 0.800 |
| 256 ms | `真实语音输入测试。` | 0.333 | 0.800 |
| 512 ms | `此真实语音输入测试。` | 0.333 | 0.762 |

这条 TTS 短句在 128 ms 后进入平台期，512 ms 反而多了一个“此”。说明 pre-roll 的效果不是“窗口越大越好”，还受 ASR 对起始音节的切分影响；需要多条真实录音取分布，而不是单条定值。

## 三、multi-reader 结果

场景：旧会话 release 后 60 ms 新会话 press；旧 cursor 读 `[release-1000ms, release+256ms]`，新 cursor 读 `[press-256ms, end]`。两个 ASR 任务独立转写。

### 3.1 `real_183111.wav`

- 旧 tail：`数据库的一个报表。`
- 新句开头：`一个报表，那么我们应该把它的权限设计为。读取的时候是。`
- 重叠：`一个报表`，4 个字符；占旧 tail 50%，占新句 16.7%。

这正好是“旧尾字保留”与“新句重复”的冲突：旧 cursor 保住了 tail，但新 cursor 的 pre-roll 又把同一段话带进来。

### 3.1.1 按 tail 256 / pre-roll 256 精确复测

把窗口改成用户提出的默认组合：`tail=256 ms`、`pre-roll=256 ms`、`press gap=60 ms`。

- 旧 tail：`数据库的一个报表。`
- 新句开头：`报表，那么我们应该把它的权限设计为。读取的时候是。`
- 重叠：`报表`，2 个字符；占旧 tail 25%，占新句 9.1%。

把 `tail` 改成 0 ms 和 128 ms 再跑，旧 tail 的转写文本仍然是 `数据库的一个报表。`。原因是 ASR 的 final 不以“tail 音频截止点”为句边界，它会把整句回退到句首；`tail` 只控制喂给 ASR 的音频长度，不控制 ASR 输出的文本起点。因此“第一句按 tail、第二句按 pre”并不能保证两段文本不重叠。

在时间上，旧 tail 与新 pre-roll 的重叠至少是 `pre-roll - press_gap`。本例 `256 - 60 = 196 ms`，足够包含“报表”两个音节；如果旧 tail 还带 256 ms，重叠窗口更大。这个重叠是窗口定义本身带来的，不是润色产生的。

### 3.2 `08d2b1d0...wav`

- 旧 tail：`对。`
- 新句：`对可以支持。`
- 重叠：`对`，1 个字符；占旧 tail 100%，占新句 20%。

短 tail 更容易被完整重复。若直接上线双 cursor，用户会看到“对。对可以支持。”这种拼接。

### 3.3 快速重按：`tail=0 / pre=0` 与 bridge 方案

用户提出的快速重按规则：旧会话 `tail=0`，新会话 `pre=0`，在 release/press 处直接切开。另加一个 bridge 变体：`tail=0`，`pre = press - release`（本例 60 ms），让两头刚好在 release 处相接，不留 60 ms 空隙。

复测条件：旧会话从 `0` 到 `release`，新会话从 `press - pre` 到结尾；`release=4100 ms`、`press=4160 ms`。下表的 `norm_err` 计入插入、删除、替换，按 `max(ref, hyp)` 归一化；`cov` 是参考字符被覆盖的比例。`正常` 是 `tail=256 / pre=256`。这批结果每条配置各自重跑了一次 full 转写，跨行 `norm_err` 只能看趋势，不能严格横向比较；共享同一参考的 11 条复核见 3.4。

| 录音 | 方案 | 拼接文本 | norm_err | cov | 现象 |
| --- | --- | --- | ---: | ---: | --- |
| `real_183111` | 正常 | `…一个报表，你。报表，那么…` | 0.070 | 1.000 | 重复“报表”，多一个“你” |
| `real_183111` | split / bridge | `…一个报表。那么…把它权限…` | 0.025 | 0.975 | 不重复，丢一个“的” |
| `08d2b1d0` | 正常 | `…比如。比如说…` | 0.133 | 1.000 | 重复“比如” |
| `08d2b1d0` | split / bridge | `…比如，比如说…` | 0.467 | 0.786 | 仍重复“比如”，且更碎 |
| `56a38f6d` | 正常 | `…非常好，不过我觉。不过我觉得…` | 0.129 | 1.000 | 重复“不过我觉得” |
| `56a38f6d` | split | `…非常好。我觉得…` | 0.074 | 0.926 | 不重复，但丢“不过” |
| `56a38f6d` | bridge | `…非常好。不过我觉得…` | 0.000 | 1.000 | 不重复、不丢字 |
| `e2668b1c` | 正常 / split | 两方案文本相同 | 0.056 | 0.972 | 切点本来就在句边界，split 无额外收益 |

结论：

- `tail=0 / pre=0` **有时更好，有时更差**。切点落在句边界或静音时（`e2668b1c`、`real_183111`）能消掉重复；切点落在词内部时（`08d2b1d0` 的“比如”）两路 ASR 仍会各自重建同一个词，split 没有解决问题。
- `pre=0` 会把 `press-release` 的 60 ms 悬空。把 `pre` 设成实际 gap（bridge）更合理：旧会话到 release 为止，新会话从 release 开始，窗口首尾相接，不重复也不漏掉 gap。`56a38f6d` 就是这个变体下唯一做到 `norm_err=0、cov=1.0` 的样本。
- bridge 仍不能防止“词跨切点”被两路 ASR 同时重建；要彻底解决，切点需要吸附到静音/词边界，或者保留一个很小的文本重叠保护。仅靠 `tail=0 / pre=0` 不是通用解。
- 这 4 条小样本曾让 bridge 看起来更稳，但 11 条共享参考复核推翻了这一点：bridge 对 split 0 胜 2 负。最终规则改为 **`tail=0 / pre=0`，其他情况仍用正常 `tail/pre`**；`pre=0` 留下的 60 ms 空隙不再回捞，避免把尾音和半字送进新句。

### 3.4 11 条录音复核：split 略优，bridge 被否

为避免“每条配置各自重跑 full”带来的参考偏差，新增 `tools/rapid_repress_matrix.py`：每条录音只转写一次 full，三套策略共用同一参考；旧窗口固定 `release-5000 → release+tail`，新窗口固定 `press-pre → 结尾`。条件与 3.3 相同：`lead=100 ms`、`release=key+2000 ms`、`gap=60 ms`。

| 方案 | n | 平均 norm_err | 平均 cov | 相对正常：胜/负/平 |
| --- | ---: | ---: | ---: | --- |
| 正常 `256/256` | 11 | 0.1065 | 0.9556 | — |
| split `0/0` | 11 | **0.0946** | 0.9556 | 2 / 1 / 8 |
| bridge `0/60` | 11 | 0.1198 | 0.9495 | 1 / 3 / 7 |

bridge 相对 split：0 胜、2 负，没有任何一条更好。原因是 `pre=60` 会把 release→press 的 60 ms 一起送进新会话，这段音频可能是尾音、环境声或半个字；ASR 会把它当成新句开头，产生 false start。几个典型样本：

- `8386851c`：正常 `…然后我再提我下。提我下一步…` 重复“提我”，`norm_err=0.1034`；split 和 bridge 都是 `…然后我再提。我下一步…`，`norm_err=0`。
- `f29df4d9`：正常和 split 都完整，bridge 新句多出一个“嗯”，`norm_err=0.0769`。
- `1c44a265`：正常 `0.2667`，split `0.2`，bridge `0.4`；bridge 把新句开头识别成“子旭”，比 split 更差。
- `9ec03681`：正常 `0.2105`，split 和 bridge 都是 `0.25`；split 多出一个“就”。

结论：**快速重按最终采用 split，不采用 bridge。** split 的平均误差比正常低 0.0119（约 11% 相对改善），覆盖不变；但它只是“略好”，11 条里 8 条打平、1 条变差，不是强收益。bridge 的“补齐 gap”在 60 ms 这种极短间隙上收益不稳定，反而引入 false start，应当放弃。

实现上还有一个约束：当前 capture 的 `tail_ms / preroll_ms` 是 create 时的全局配置，没有 per-session 参数。要只对“快速重按”这一路生效，需要给 `begin/end` 增加一次性 trim 参数或增加 setter；不能直接把全局 `tail/preroll` 改成 0，否则正常松键也会失去尾音回捞。

## 四、成本

### 4.1 ring 容量与读写

8192 ms @16k/mono/s16：

- 容量：131,072 样本；262,144 字节（256 KB）。
- Rust `Ring` 120 s 音频：单读 2.8 µs/音频秒；双读 3.3 µs/音频秒。
- 双读相对单读只多约 0.5 µs/音频秒；绝对量可以忽略。
- `seek_preroll` 单次约 1.7–1.9 ns（本次基准里多数调用没有实际移动读指针，数字只说明分支成本，不代表回拨拷贝成本）。

### 4.2 常开流

`pw-record --rate 16000 --channels 1` 跑 10 s，采样 `/proc/<pid>/status` 和 `/proc/<pid>/stat`：

- 峰值 RSS：10,464 KB。
- CPU：6 ticks / 10 s；按 100 Hz tick 约 60 ms，约 0.6% 单核。
- 产出音频 10.046 s，流本身稳定。

这个数字包含 `pw-record` 进程、文件写入和重采样，不是 `qwen_capture` 的精确值；但足以判断“常开流”不是资源问题。

## 五、判断与建议

### 5.1 pre-roll

**建议做，但不要把 256 ms 当成已验证的最终值。** 这次三条样本里，256 ms 只补回一部分；1024 ms 才在两条长录音上恢复整句。可选的落地顺序：

1. 先按“流常开、ring 常写、ASR 不消费”落地基础 pre-roll；
2. 把 `preroll_ms` 做成可配置，默认 512 ms，保留 256/1024 两档做 A/B；
3. 用 5–10 条真实录音统计“首词完整率”，再决定默认值；
4. 不建议为了 pre-roll 把 ring 缩到 1024 ms 以下；8192 ms 只占 256 KB，保留余量更稳。

### 5.2 multi-reader

**“旧 tail + 新 pre-roll”分工本身是对的，但它不产生互斥窗口。** 精确 256/256 复测只重复 2 个字“报表”，严重度低于 512 ms pre-roll 时的 4 个字；如果产品能接受一个词级重复，裸双 cursor 不是绝对不可行。是否直接上，取决于 5–10 条录音上的最大重复长度，而不是单条结果。

**“各自独立 WebSocket、各自润色”不能当作去重机制。** 两个 ASR 任务互相看不到对方的 final；润色只会让措辞更自然，不会删除另一条连接已经提交的相同音节。实测里旧 final `数据库的一个报表。` 和新 final `报表，那么……` 都是独立生成的，Controller 仍会先交付旧 final、再交付新 final，重复因此可见。

可选策略：

- **接受小重叠**：把 `tail` 和 `pre-roll` 都控制到 256 ms，重复通常是一个词；先跑 5–10 条录音统计最大重复字符数，再定可接受阈值。
- **文本层裁剪**：新 final 提交前，与上一条已提交文本做后缀/前缀最长匹配；命中则裁掉新 final 的重复前缀。实现简单，但跨句边界可能误删，需要保守阈值（例如至少 2 个连续汉字）。
- **时间层切割**：旧 cursor 只读到 `press`，新 cursor 从 `press - preroll` 开始；重叠窗口变成 `max(0, preroll - gap)`，仍然存在，只是更短。
- **单 cursor 延迟接管**：旧 cursor 读到 `press`，新会话从 `press` 开始；没有 pre-roll 回捞，代价是新句开头可能缺字，等于回到当前问题。

我的判断从“先别做裸双 cursor”调整为：**先按 256/256 跑 5–10 条真实录音；如果最大重复不超过一个词，可以接受裸双 cursor 并上线观察；如果出现整句级重复，再加文本层裁剪。** 不需要为了“润色”额外设计一套跨 WebSocket 的文本合并协议。

快速重按最终走 **split：`tail=0 / pre=0`**，其他情况保留正常 `tail/pre`。11 条共享参考的复核里，split 平均 `norm_err=0.0946`，正常 `0.1065`，bridge `0.1198`；split 对正常 2 胜 1 负 8 平，bridge 对 split 0 胜 2 负。收益是“略好”而不是“明显更好”，且 8 条打平；落地时更适合作为快速重按专用分支，不要改全局配置。

### 5.3 现在不该做的

- 不要把“各自润色”当成去重；它不会消除跨会话重复。
- 不要用单条 TTS 的结果定 `preroll_ms` 默认值；TTS 的起始音节和真实录音差异明显。
- 不要把 `pw-record` 的 10.4 MB 当成 `qwen_capture` 的最终内存；它只是数量级参考。
- 不要在 `task-started` 前提前发音频；这次没有验证协议接受度，仍按现有保守实现。

## 六、复现

```bash
cd "/home/yuewanghai/Documents/Voice stack/work/vs300"

# 1) pre-roll
set -a && source config/local.env && set +a
export DASHSCOPE_API_KEY="${QWEN_ASR_API_KEY}"
python3 tools/pre_roll_study.py \
  --wav /home/yuewanghai/.local/share/OpenLess/recordings/08d2b1d0-6ef7-4420-89ca-007d4d68c43a.wav \
  --mode pre-roll --lead-ms 100 --prerolls 0,256,512,1024 \
  --json-out /tmp/pre_roll_openless.json

# 2) multi-reader
python3 tools/pre_roll_study.py \
  --wav /tmp/real_183111.wav \
  --mode multi --lead-ms 100 --prerolls 0,256 \
  --release-at-ms 2000 --press-gap-ms 50 --tail-ms 256 \
  --json-out /tmp/multi_real.json

# 3) 快速重按：normal / split / bridge 共享同一参考
python3 tools/rapid_repress_matrix.py \
  --wavs \
    /home/yuewanghai/.local/share/OpenLess/recordings/f29df4d9-bfe5-4b69-aa37-94e66b216b4e.wav \
    /home/yuewanghai/.local/share/OpenLess/recordings/8386851c-9660-4c3f-9c96-71254a121fa0.wav \
  --json-out /tmp/rapid_repress_matrix.json --concurrency 4

# 4) ring
python3 tools/ring_multi_reader_bench.py --seconds 120 --ring-ms 8192 \
  --json-out /tmp/ring_multi_reader.json
cd src/capture
PATH=/home/yuewanghai/.rustup/toolchains/1.92-x86_64-unknown-linux-gnu/bin:$PATH \
  cargo run --release --example ring_bench
```

## 七、未覆盖

- 逐段 ASR 文本 5/5 验收仍未做；这次只验证 pre-roll / multi-reader 的音频级效果。
- 只有 3 条录音，样本量不足以定默认 `preroll_ms`；需要用户现有录音目录批量跑。
- `active` 三层语义、锁屏清 ring、失焦清未发数据仍未实现。
- 双 cursor 的真实 Rust 实现、cursor 超时淘汰、ring 容量按最慢 cursor 计算，均未做。
- 真实物理 F8 + Fcitx5 addon 的端到端链路未复测；本脚本绕过 addon 的 60 ms 合并窗口。

## 八、5.2 落地：流常开、per-session trim、floor

本轮把结论落到生产代码，范围是采集层与 UI 接线，不引入 VAD、不做 multi-reader per-session cursor。

### 8.1 代码变化

- 流层：`end_async` 不再 `backend.stop()`，也不 `ring.clear()`；只按 end 时的 `write_pos` 快照做有界 flush。下一次 `begin` 发现 backend 健康就复用，不再付开流与格式协商成本；`destroy` 才显式 `stop_stream`。
- 写入层：`push_pcm` 去掉 `active` 丢弃分支，ring 常写；`set_active` 只切 `feed_enabled`，暂停期继续保留最近音频。
- 消费层：`drain_loop` 每轮检查 `feed_enabled`；暂停时不喂 ASR，但写指针继续前进。恢复只移动读指针跳过积压，不擦样本。
- pre-roll 回捞：`Ring::seek_preroll` 允许回退，但不得早于 `floor`。这一步是关键：end 后 `r` 已追到 `w`，若仍坚持“只前进”，下一次 begin 永远回捞不到按键前音频。
- 隐私边界：`Ring::mark_floor` + `qwen_capture_mark_preroll_floor`。锁屏时推进 floor，之后的 seek 不能跨过它；UI 尚未接系统锁屏信号。
- 快速重按：`qwen_capture_begin_ex(preroll_ms, tail_ms)` 与 `qwen_capture_end_async_ex(tail_ms)`；UI 的 `beginSessionRapid()` 传 `0/0`，普通会话传 `-1/-1`。split 只作用于快速重按，不全局改 0。
- 默认 pre-roll：`Cfg::default()` 与 UI capture config 从 256 改为 512。

### 8.2 测试

```bash
cd src/capture
PATH=/home/yuewanghai/.rustup/toolchains/1.92-x86_64-unknown-linux-gnu/bin:$PATH cargo test
PATH=/home/yuewanghai/.rustup/toolchains/1.92-x86_64-unknown-linux-gnu/bin:$PATH \
  cargo run --release --example ring_bench
cd ../..
cmake --build build/ui -j4
ctest --test-dir build/ui --output-on-failure
python3 tools/repress_probe.py --gap-ms 250 --runs 3
```

结果：

- capture：unit 12 + integration 8 全通过。新增覆盖“暂停仍写、恢复可回捞、floor 阻断旧音频、暂停不记 dropped_bytes、stats 区分 feed/write”。
- ring_bench：8192 ms ring，单读 1.6 µs/音频秒，双读 1.9 µs/音频秒；`seek_preroll` 1.3–2.3 ns/次。floor 分支没有引入可测成本。
- UI：24 + 7 测试全通过；mock 250 ms 快速重按 3 次 `lost=false`，press2→Recording 中位 121 ms，相对 press1 的 128 ms 为 -7 ms，属于噪声范围。
- 真实 ASR + 真麦克风的端到端仍未复测；`begin_ex` 的收益是“避免开流 + pre-roll 可用”，不是首字延迟数字。

### 8.3 仍未覆盖

- 首次 `begin` 之前没有 pre-roll：`create` 不开麦，进程启动到第一次按键这段仍为空。
- 锁屏 floor 只有 API，UI 未接系统锁屏信号；当前锁屏音频仍可能被下一次 pre-roll 回捞。
- 快速重按 split 的收益仍只是 11 条里“略优、8 平 1 负”，没有强统计；本轮只保证行为可开关、可回退。
- multi-reader 的 per-session cursor、`min(r)` 容量、超时淘汰仍未做。
- `run-task` 后立即发前几帧的 opt-in 探针仍未做。


## 9. 2026-12-08 性能实测后的修订

本章第 8.2 节的 512 默认值已被同日 60 条真实录音实测推翻：256 ms 在“按键前已开口 200 ms”场景首字 242 ms、完全一致率 89.1%，512 ms 则是 499 ms、81.8%。512 多出的 256 ms 主要是前导静音，不是有效语音。

生产默认已改回 256，并新增“全静音抑制”：begin 时若 pre-roll 窗口没有任何超过 300 RMS 的 20 ms 帧，就退化为 0；用户先按键后开口时少等约 155 ms。窗口内有语音则原样发完整 256 ms，不做窗口内裁剪——40 ms 上下文会裁掉首音节，使完全一致率从 89.1% 掉到 80.0%。

完整数据、边界场景（lead=400 / lead=-200）与历史基线对比见 `reports/end-to-end-perf-2026-12-08.md`。
