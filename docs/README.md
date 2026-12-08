# docs — voice-stack 5.0 文档索引

文档头统一带：

```yaml
status: current | design | archived
version: 5.0.0-alpha.1
verified_commit: <commit>
scope: <模块/范围>
```

## 主文档

| 文档 | 状态 | 作用 |
| --- | --- | --- |
| `modules/asr.md` | current | ASR 唯一权威：ABI、线程、状态机、租约、快照、错误码、测试 |
| `contracts/capture.md` | current | 采集契约：begin/end、feed 返回码、end 先于 stop、stats |
| `modules/ui.md` | current | UI 工程：Controller/Mock/HUD、Fcitx5 target broker、真实 commit、测试与缺口 |
| `product/voice-stack-5.0.md` | design | 整体产品：模块串联、指标、验收、风险 |

## 设计文档

| 文档 | 状态 | 作用 |
| --- | --- | --- |
| `design/atlas-guideline.md` | design | Architecture Atlas 设计稿指导方针：语义缩放、统一表达语言、模块页模板、ASR 状态机页规范、交互与验收 |
| `design/rapid-repress-slot-pool.md` | current | 快速重按槽位池：真实 ready、三槽、异步收尾、tail 接管与实测边界 |
| `design/rapid-repress-tail-window.md` | design | 快速重按 tail 观察窗：G 内续接、G~tail 切分、rapid 短按丢弃与串行 flush 边界 |
| `reports/rapid-repress-2026-12-08.md` | current | 第一批/第二批/第三批对比测试报告：改前改后矩阵、修复项与剩余风险 |
| `reports/pre-roll-multi-reader-2026-12-08.md` | current | pre-roll 与 multi-reader 离线验证：脚本、真实录音结果、ring/常开流成本与取舍 |
| `reports/end-to-end-perf-2026-12-08.md` | current | 60 条真实录音端到端性能：首字、收尾、RTF、相对识别保持率，256/512/门控对照与历史基线 |
| `reports/rapid-tail-window-2026-12-08.md` | current | tail 观察窗实现与回归：G 内续接、G 边界切分、rapid 短按丢弃、串行 flush 剩余风险 |
| `reports/ui-race-audit-2026-12-08.md` | current | UI 交互与时序竞态：G 延迟补偿、取消/失焦竞态、迟到 finishing、旧 ticket focus_out 与切分回退 rapid 语义 |
| `reports/capsule-esc-themes-2026-12-08.md` | current | 胶囊 Esc 取消与 classic/ribbon/aurora 三套主题：协议、ticket 校验、固定尺寸、测试与未覆盖项 |
| `reports/real-corpus-metrics-2026-12-08.md` | current | 200 条本机真人录音实测：55 条有效样本首字/收尾、p256 配置对比、OpenLess 历史对照与 polish 保真度，含 CSV 与 SVG |
| `reports/qwen-asr-only-2026-12-08.md` | current | Qwen ASR-only 重算：排除 OpenLess history/GLM/DeepSeek polish，55 条首字/收尾/质量，含 CSV、JSON 与 SVG；附三槽池 ready 修复 |
| `atlas/README.md` | current | Atlas V1 数据模型、层级视图、交互、构建校验与验收 |
| `atlas/index.html` | current | 可交互 Architecture Atlas 单页 |
| `atlas/atlas.yaml` | current | Atlas 唯一手写数据源 |

## 支撑文档

| 文档 | 作用 |
| --- | --- |
| `reference/glossary.md` | 术语与版本术语 |
| `reference/build-and-diagnostics.md` | 构建、测试、真机探针、故障排查 |
| `reference/deb-packaging.md` / `.html` | `.deb` 打包策略：支持矩阵、包边界、文件布局、依赖、systemd/autostart、配置与密钥、迁移与验收（设计稿，未实现） |
| `adr/0001-git-normalization.md` | 单一活跃树 + git tag/branch |
| `adr/0002-lease-hardening.md` | 软/硬两阶段租约 + 看门狗 |
| `adr/0003-ui-controller-boundary.md` | controller 单持有句柄 |
| `adr/0004-end-before-stop.md` | 采集先 end 再 stop |
| `adr/0005-text-delivery.md` | target lease + 文本交付能力阶梯；输入法 commit 为主路径；ProtocolSink 已实现 |

## 历史材料

`archive/docs-pre-5.0/` 是 2.x–4.x 的旧文档与旧图，只读。任何当前决策不得引用其中结论；需要追溯时，先核对 `status` 与对应 tag。

## 图

- `diagrams/asr-pipeline.svg`：ASR 运行时流水线。
- `diagrams/asr-state.svg`：ASR 五态与租约收尾。
- `diagrams/ui-flow.svg`：热键→采集→ASR→HUD 的端到端时序。UI 的内部拓扑与流水线当前用 `docs/modules/ui.md` 的 Mermaid 图表达；PNG 草图不进入活跃文档。

图由 `tools/docs/gen_5_0_diagrams.py` 生成；改图先改脚本，不手改 SVG。
