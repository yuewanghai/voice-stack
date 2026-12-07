# voice-stack 3.0.6 流水线与职责边界

- 版本：v1.0（2026-12-06）
- 对应代码：`src/qwen-asr-core` 3.0.6
- 用途：把“谁负责哪一段音频”画清楚，作为流水线集成测试的分段依据
- 图：三张 PNG/SVG 在 `docs/img/`，绘图脚本 `docs/img/gen_pipeline_diagrams.py`；mermaid 源码见文末附录，供文本检索与 diff

## 一、数据流与职责边界

![图 1](https://aka.doubaocdn.com/s/HiYRUg94Nx)

宿主的职责只有两件：按采集回调的节拍，把**未经加工的原始块**丢给 `feed_pcm_ex`；按键松开时调一次 `flush_and_finish`。下混、重采样、切帧、启动期缓冲都在库内完成。

| 环节 | 归属 | 代码位置 | 说明 |
|---|---|---|---|
| 采集 48 kHz / N ch / 20 ms | 宿主 | — | 块长不限，只要 `rate ∈ [8000,192000]`、`channels ∈ [1,8]` |
| 下混 → 单声道 | 库内 | `abi.rs:679` | `downmix_to_mono` |
| 重采样 → 16 kHz | 库内 | `abi.rs:682-693` | `crate::input::Resampler`；采样率/声道变化时重建 |
| 累积与切整帧 | 库内 | `abi.rs:737-745` | 不足一帧的余量留在 `p.acc`，等下一块补齐 |
| 启动期缓冲 / 上行积压 | 库内 | `post → Command::FeedPcm` | 积压上限 `TARGET_QUEUE_MS = 20000` |
| 整帧上行 | 库内 | 发送泵 | 长度恒定 `audio_frame_ms × 32 B` |
| 收尾 | 库内 + 宿主触发 | `abi.rs:793-833` | 宿主调 `flush_and_finish`；库内排干重采样器与残块后再发 `finish-task` |

## 二、一次按键的时序与延迟口径

![图 2](https://aka.doubaocdn.com/s/wGptrmUCpL)

四段指标必须分开报，不能相加成“一个延迟”：

| 段 | 起点 | 终点 | 反映什么 |
|---|---|---|---|
| T1 握手 | 按键 | `TASK_STARTED` | 建链 + `run-task` 往返 |
| T2 首字 | 按键 | 首个**非空** partial | 用户感知到的首字，含 T1、聚合余量与云端首帧 |
| T3 上屏收尾 | 松手 | final 上屏 | 松手后多久看到定稿文字 |
| T4 任务结束 | 松手 | `TASK_FINISHED` | 比 T3 多一次 `finish-task` 应答往返 |

T3 不能用 `TASK_FINISHED` 代替，否则把 `finish-task` 的往返算进用户感知延迟。

## 三、两条入口的职责划分

![图 3](https://aka.doubaocdn.com/s/OKPwThUcve)

| | A. `feed_pcm_ex`（推荐） | B. `feed_pcm_frame`（旧契约） |
|---|---|---|
| 宿主做什么 | 只送原始块 | 下混 + 重采样 + 切整帧 |
| 库做什么 | 下混 / 重采样 / 切帧 / 缓冲 | 只校验长度，不符 `1002` |
| 长度约束 | 无（任意块长） | 必须 `frame_ms × 32` 字节 |
| 适用 | 能拿到原生采样率与声道 | 宿主已自带重采样链 |

两条路径共用同一个会话状态机与同一条 WS 链路，差别只在“谁负责把音频变成整帧”。同一件事不要做两遍。

## 四、三处缓冲，三种失效模式

| 缓冲 | 位置 | 深度 | 防的是什么 | 稳态是否在路径上 |
|---|---|---|---|---|
| 宿主 pre-roll ring | 宿主 | 200–300 ms（若设） | 按键到会话建立之间丢音 | 否 |
| 启动缓冲 | 库内 | 同上窗口 | `Starting` 期 `feed` 无处可去 | 否 |
| 上行积压队列 | 库内 | ≤ 20 s | 上行变慢 | 是（仅网络慢时积起） |

前两者功能重叠，实际只有一段在起作用——这正是流水线 S1 要量的：两段叠加会不会把首帧推后。

## 五、与测试分段的关系

| 流水线场景 | 主要读哪几段 | 判据来源 |
|---|---|---|
| S1 单句 | T1 / T2 / T3 | 图 2 的四段 |
| S2 连续多句 | `task_id` 更替、每句 T3 | 图 2 的松手路径 |
| S3 句中断链 | `CONNECTION_LOST` → 重建 → `RESUME_ABANDONED` | 图 1 的事件回流边 |
| S4 长跑 | T1 / T2 随任务数的漂移 | 同上 |

## 六、两条待定项

1. **宿主 pre-roll ring 还要不要**：库内已有启动缓冲，宿主那一段覆盖的窗口通常不到一帧。倾向不设，但这条改变的是宿主契约，需要确认。
2. **`idle_timeout_ms` 是否压到 1500**：现有实测 partial 最大间隔 1146.6 ms，压到 1500 只剩 1.3 倍余量。倾向保持 3000，1500 作为可选激进档。

## 附录：mermaid 源码

图 1 用 `flowchart LR` + 三个 `subgraph` 表达泳道；库内链是从 `feed_pcm_ex` 进来的单向下行。

```mermaid
flowchart LR
  subgraph HOST["宿主 / 调用方"]
    direction LR
    A1["采集回调<br/>48 kHz · N ch · 20 ms"] --> A2["feed_pcm_ex()<br/>原始块原样传入"]
    A3["按键按下 → start_task()"] -.-> A2
    A4["按键松开 → flush_and_finish()"] -.-> Q
    EV["事件回流 → 宿主决策<br/>partial / final / 失败 → 上屏或弃句"]
  end
  subgraph CORE["库内 qwen-asr-core 3.0.6"]
    direction LR
    B1["下混 → 单声道"] --> B2["重采样 → 16 kHz（soxr）"]
    B2 --> B3["累积 acc<br/>不足一帧留存"]
    B3 --> B4["切整帧<br/>frame_ms × 32 B"]
    B4 --> Q["命令队列<br/>Starting 缓冲 · 上行积压 ≤ 20 s"]
    Q --> B6["发送泵 · WS 上行"]
  end
  subgraph CLOUD["云端 DashScope"]
    C1["流式 ASR<br/>run-task / finish-task<br/>partial / sentence-final"]
  end
  A2 --> B1
  B6 --> C1
  C1 --> EV
  LEG["旧契约 feed_pcm_frame<br/>宿主自送 16 kHz 整帧，不符 1002"] -.-> Q
```

图 2 用 `sequenceDiagram`；注意 `T2` 的终点是首个**非空** partial，不是 `TASK_STARTED` 之后的任意 partial。

```mermaid
sequenceDiagram
  participant H as 宿主
  participant K as 库内
  participant S as 云端
  H->>K: 按键按下 → start_task()
  K->>S: 建链 + run-task
  S->>K: task-started
  K->>H: TASK_STARTED 事件
  Note over H,K: 首个整帧未凑满（≤ 1 个 audio_frame_ms），音频进 Starting 缓冲
  H->>K: feed_pcm_ex() 每 20 ms 一块
  K->>S: 整帧上行（每 audio_frame_ms 一帧）
  S->>K: partial #1（非空文本）
  K->>H: Intermediate 事件 → 上屏首字
  H->>K: 按键松开 → flush_and_finish()
  K->>S: 残块 + finish-task
  S->>K: sentence-final / task-finished
  K->>H: SentenceFinal / TASK_FINISHED
```

图 3 用 `flowchart TB` 对比两条入口：

```mermaid
flowchart TB
  subgraph A["A. feed_pcm_ex（推荐）"]
    direction LR
    A1["宿主：采集回调<br/>48 kHz · N 声道"] --> A2["库内：下混 → 重采样 → 累积 → 切整帧 → 缓冲"]
    A2 --> A3["WS 上行 → 云端<br/>整帧 = frame_ms × 32 B"]
  end
  subgraph B["B. feed_pcm_frame（旧契约）"]
    direction LR
    B1["宿主：下混 + 重采样 + 切整帧"] --> B2["库：只校验长度<br/>不符 → 1002"]
    B2 --> B3["入队 → WS 上行"]
  end
```
