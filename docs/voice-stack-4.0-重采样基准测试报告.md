# voice-stack 4.0 重采样路径基准测试报告

**日期** 2026-12-06  
**被测对象** `vendored soxr`（项目内置，`third_party/soxr`） vs `PipeWire / libspa resample`（系统版 1.6.4）  
**对应决议项** 《4.0 定稿方案》§13.1、§10.2；《开发指导》§10  
**测试机** 本机 Linux，PipeWire 1.6.4，48 kHz 主时钟，quantum 256（5.33 ms）

---

## 1. 结论

**建议 4.0 的格式转换默认走 `sw`（vendored soxr HQ），`pw` 保留为可选路径但标 experimental，不进默认链路。**

三条依据，按权重排序：

| 权 | 维度 | 结果 | 说明 |
|---|---|---|---|
| 1 | **确定性** | `sw` 显著优 | `pw` 的重采样质量由系统 `resample.quality`（默认 4，范围 0–14，用户可改）+ pulse-server 实现版本决定，且发生在 `pipewire-pulse` 进程内而非 graph 节点；`sw` 在进程内、代码锁定、可单测 |
| 2 | 质量 | 基本打平 | THD 0.0080% vs 0.0023%，差 10 dB；两者都在 16 位量化噪声量级；9 kHz / 14 kHz 混叠两者**均为零残留** |
| 3 | CPU | `sw` 快 59 倍 | 0.011% vs 0.66% 单核 —— 差 59 倍，但绝对值都可忽略，**不构成决策理由** |

如果只看质量，原判据（§10.4「8 kHz 以上残留 < −60 dBFS 且文本 diff = 0 → 用 `pw`」）**会指向 `pw`**——因为两条链路都达标了。本报告认为该判据不完整：它只测了质量，没有把"质量由谁的配置决定"计入。详见 §6。

---

## 2. 测试装置

### 2.1 统一激励信号

三组测试喂同一份输入，避免激励差异污染对比。

`/tmp/rbench/src48.raw`，48 kHz / mono / s16le，9.0 s，864 000 B：

| 时间轴（源） | 结构轴 | 内容 | 测什么 |
|---|---|---|---|
| 0–0.5 s | — | 静音 | 前导保护，容忍录制起点误差 |
| 0.5–2.5 s | 0–2 s | 1 kHz 正弦，幅度 0.5 | THD（2/3/4/5 kHz 谐波） |
| 2.5–4.5 s | 2–4 s | 9 kHz 正弦，幅度 0.5 | 抗混叠：失败会在 7 kHz 出镜像 |
| 4.5–6.5 s | 4–6 s | 14 kHz 正弦，幅度 0.5 | 抗混叠：失败会在 2 kHz 出镜像（更严苛） |
| 7.0 s | 6.5 s | 单样本冲激，幅度 0.9 | 时间对齐 |

9 kHz 与 14 kHz 都高于 16 kHz 的奈奎斯特（8 kHz），理想输出应为**全零**。这是判据最硬的一项。

### 2.2 三条链路

| 组 | 链路 | 说明 |
|---|---|---|
| A-HQ | `bench_soxr 4` | 项目默认档，`SOXR_HQ`，256 样本/块喂入，模拟 graph quantum |
| A-VHQ | `bench_soxr 6` | 上限档，用于看"多花的算力能换多少质量" |
| B | `pacat` 48k → null-sink / HDMI sink → `parec` 16k | 走 `pipewire-pulse`，重采样由系统完成 |

**重要**：B 组第一轮曾用 `pactl module-null-sink` 搭虚拟落地端，结果 `pw-top` 显示该 sink `QUANT=0 RATE=0`（无硬件时钟，靠 Freewheel 驱动），quantum 被拉到 32 000 样本一次。这种"大块离线"模式测出的 CPU 与延迟都不代表实时场景，**该批数据已废弃**。最终 B 组数据取自 **HDMI 真实 ALSA 设备**（`QUANT=2048 / 48 kHz`，正常实时时钟）。

### 2.3 测量手段

- 质量：Goertzel 单频能量检测（本机无 numpy/scipy）。窗长 1.6 s，1 kHz 段取 0.7–2.3 s（源轴），避开段边界瞬态。
- CPU：`/proc/<pid>/task/*/schedstat` 纳秒累加，45 s 音频（5 轮），并减去 48k→48k 无重采样对照的基线。
- 对齐：按冲激峰值定位，`offset = 0.8 s`（B 组为"先录后播"，录制比播放早 0.8 s 起）。

---

## 3. 质量结果

`dBFS` 均以输入正弦幅度 0.5（= 16 383 LSB）为 0 dB 参考。

| 指标 | soxr HQ (q=4) | soxr VHQ (q=6) | PipeWire (quality=4) |
|---|---|---|---|
| 1 kHz 基波 | 0.0 dBFS | 0.0 | 0.0 |
| **THD** | **0.0023 %（−92.6 dBc）** | 0.0023 % | **0.0080 %（−82.0 dBc）** |
| 2 kHz 谐波 | 数值零 | 数值零 | −88 dBFS |
| 3 kHz 谐波 | −92.7 dBFS | −92.7 | −91 dBFS |
| 4 kHz 谐波 | 数值零 | 数值零 | −88 dBFS |
| 5 kHz 谐波 | −110.6 dBFS | −110.6 | −86 dBFS |
| **9 kHz → 7 kHz 镜像** | **零** | 零 | **零** |
| **14 kHz → 2 kHz 镜像** | **零** | 零 | **零** |
| 9 kHz 段全带 RMS | 零 | 零 | 零 |
| 14 kHz 段全带 RMS | 零 | 零 | 零 |

读法：

- 「数值零」= Goertzel 输出被 clamp 到 1e−12（−324.3 dBFS 是 clamp 值）。s16 输出下这意味着该分量 < 0.5 LSB，即彻底不存在，而非"很小"。
- soxr 唯一的实测量化残差在 3 kHz（−92.7 dBFS），等于 16 位量化噪声底。
- PW 的谐波抬到 −86 ~ −91 dBFS，比 soxr 高 4–10 dB，仍是 16 位噪声量级。
- **抗混叠两者都完美**：9 kHz / 14 kHz 输入经 48k→16k 后整段为 0。这一项没有区分度。

**质量判断**：0.008 % 的 THD 对 16 kHz 语音 ASR 完全无感（人耳可闻阈值在 0.1 %–1 % 量级，ASR 的声学模型对 −40 dB 以下的失真基本不敏感）。质量项**不构成否决理由**。

**A-VHQ 的结论**：多花 4.4 倍 CPU（1.02 ms → 4.47 ms）换来的质量提升**在本次测试里测不出来**（主要指标完全相同）。4.0 没有理由用 VHQ。

---

## 4. CPU 与延迟

### 4.1 CPU

45 s 音频，`schedstat` 纳秒累加，已扣基线：

| 组 | CPU 时间 | RTF（相对 45 s） | 占单核 |
|---|---|---|---|
| soxr HQ | 5.09 ms | 0.000113 | 0.011 % |
| soxr VHQ | 22.3 ms | 0.000496 | 0.050 % |
| PipeWire 48k→16k（增量） | 298.9 ms | 0.00664 | 0.66 % |

B 组的算法：`(pipewire 298.9 + pulse 374.9) − (pipewire 159.1 + pulse 215.8)`，即"录 16k"减去"录 48k（无重采样）"的同链路基线，把 pulse 协议传输与 ALSA 开销扣掉。

**soxr HQ 比 PipeWire 快约 59 倍**（298.9 / 5.09）。

但这个差距不改变决策：0.66 % 单核对一个输入法前端毫无压力，soxr 的 0.011 % 也没有可感知收益。**性能不是取舍点，确定性才是。**

### 4.2 延迟

| 组 | 冲激对齐偏差 | 可比较性 |
|---|---|---|
| soxr HQ | 0.0 ms（±1 样本内） | 只反映"输出时间轴是否线性"，未单独分离群延迟 |
| PipeWire | +53.4 ms | **不可用于比较**：该值主要来自 `pacat`/`parec` 的默认 buffer（`--latency` 缺省 100 ms），不代表 ASR 采集场景 |

延迟项本次**不下结论**。真实端到端延迟应在采集层落地后用 `pre-roll 320 ms` 覆盖窗口实测，届时以 `feed_pcm` 首帧时间戳与设备 `hw_ptr` 之差为准。

顺便记录一个观测：`resample.prefill` 默认 `true`，意味着 PipeWire 在启动重采样时会**预填一段静音**以抹平启动瞬态——这段静默会计入首帧延迟，在按键即说的场景里是纯损耗。

---

## 5. 机制探测

### 5.1 PipeWire 用的什么重采样器

`pw-dump` 中该 param 的定义：

```
name: "resample.quality"
description: "Resample Quality"
type: { "default": 4, "min": 0, "max": 14 }
```

系统配置 `/usr/share/pipewire/client.conf`、`pipewire.conf` 里 `#resample.quality = 4` 处于**注释态**，即取内置默认 4。

实现是 libspa 的 `resample-native`（多相 sinc 插值），quality 控制滤波器长度与过采样因子，0–14 共 15 档。

**这 15 档是系统级配置，不是每任务参数**。用户改一次 `~/.config/pipewire/` 就影响全局；PipeWire 升级也可能改变映射。这是 §1 里"确定性"那条的实际含义。

### 5.2 重采样发生在哪个进程

`pw-top` 全程**没有出现 `audioresample` 节点**，只有：

```
R   63  2048  48000  ...  S32LE 2 48000  alsa_output.pci-....hdmi-stereo-extra3
R  143 32000  16000  ...  S16LE 1 16000  + parec
```

即 48k 的 sink 与 16k 的 stream 直接相连，转换在 `pipewire-pulse` 进程内完成（`schedstat` 里 pulse 的增量高于 pipewire 主进程，也印证这点）。

含义：**用 `pw` 就等于把格式转换外包给一个你无法观测、无法单测、无法按任务设参的第三方进程**。出问题时只能通过"听起来对不对"判断。

### 5.3 一个陷阱：虚拟 sink 不能用来测实时性能

`pactl module-null-sink` 建出来的 sink 没有硬件时钟，`pw-top` 显示 `QUANT=0 RATE=0`，靠 Freewheel 驱动，一次处理 32 000 样本。这种模式下：

- 测出的 CPU 偏小（大块批处理利于向量化）
- 时间轴不真实（quantum 不是 5.33 ms）
- 首帧延迟完全失真

**后续任何人复跑这套基准，必须用真实 ALSA 设备**，否则数据会被系统性低估。

---

## 6. 判据修订建议

原 §10.4 判据：

> 8 kHz 以上残留 < −60 dBFS 且两条链路文本 diff = 0 → 采用 `pw`；任一不达标 → 用 `sw`

本次实测两条链路**都通过**了质量判据。若机械执行，结论是"用 `pw`"。但报告建议**改成 `sw`**，理由是判据漏了三项：

| 漏项 | 后果 |
|---|---|
| 未约束"质量由谁配置" | 用户改 `resample.quality` 或升级 PipeWire，质量可能在无人察觉时劣化 |
| 未约束"转换在哪执行" | 转换在 `pipewire-pulse` 内，故障不可观测、不可单测 |
| 未计入 `resample.prefill` | 启动预填静音直接吃首帧延迟，按键即说场景是纯损耗 |

**建议的新判据（写入 §10.2）**：

> 默认 `format_convert = "sw"`（vendored soxr HQ）。`"pw"` 仅在以下条件同时成立时启用：宿主已强制锁定 `resample.quality ≥ 10` 且拒绝链接 soxr；并且 `resample.prefill` 已置 false。启用时须在 `stats` 里上报协商结果，便于事后归因。

注意这不是"质量不够所以不用 pw"——质量够。是"质量不受我们控制，所以不用"。

---

## 7. 复现

```bash
# A 组：soxr
cd "/home/yuewanghai/Documents/Voice stack/work/vs300/tools/resample_bench"
sh build.sh                                  # 产物 /tmp/rbench/bench_soxr
python3 -c "..."                             # 生成 /tmp/rbench/src48.raw（见 §2.1）
/tmp/rbench/bench_soxr 4 /tmp/rbench/soxr_q4.raw /tmp/rbench/src48.raw
python3 analyze.py /tmp/rbench/soxr_q4.raw "soxr HQ"

# B 组：PipeWire（必须真实 ALSA 设备，不要用 module-null-sink）
export XDG_RUNTIME_DIR=/run/user/1000
SINK=alsa_output.pci-0000_03_00.1.hdmi-stereo-extra3
ORIG=$(pactl get-default-sink); pactl set-default-sink "$SINK"
timeout 13 parec --device=@DEFAULT_MONITOR@ --rate=16000 --channels=1 \
  --format=s16le --raw > /tmp/rbench/hdmi16.raw &
sleep 0.8
pacat --playback --rate=48000 --channels=1 --format=s16le --raw /tmp/rbench/src48.raw
pactl set-default-sink "$ORIG"

# CPU：schedstat 纳秒累加
SST(){ s=0; for f in /proc/$1/task/*/schedstat; do s=$((s+$(awk '{print $1}' $f))); done; echo $s; }
```

产物留存：`/tmp/rbench/{src48,soxr_q4,soxr_q6,hdmi16}.raw`，脚本在 `tools/resample_bench/{bench_soxr.c,build.sh,analyze.py}`。

---

## 8. 局限

1. **只测了单声道**。双声道（麦克风阵列）下 `sw` 的成本线性翻倍，`pw` 的增量未知。
2. **B 组的 CPU 含 pulse 协议开销**。扣基线已尽量消除，但 16k 与 48k 的传输量不同，"增量"里仍可能混入少量非重采样成本。数量级结论（快 59 倍、绝对 0.66 %）不受影响。
3. **延迟未测准**。`pacat`/`parec` 的默认 buffer 掩盖了重采样器本身的群延迟。该值对 4.0 的 `pre-roll 320 ms` 判据影响不大，但需要在采集层落地后实测。
4. **只测了 PipeWire 1.6.4 默认档**。quality 5–14 未测，理论上能追平甚至超越 soxr HQ，但那需要改系统配置，与"确定性"前提冲突——测了也不能用。
5. **未测长时间稳定性**（如 1 小时连续转换的温度/降频影响）。soxr 的 RTF 0.011 % 余量足够大，风险低。
