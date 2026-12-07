---
status: accepted
date: 2026-12-07
deciders: yuewanghai
---

# ADR-0001：用 git tag/branch 管理版本，保留单一活跃源码树

## 背景

2.x–4.x 的旧代码、旧文档、旧结果混在同一个工作树里；目录名带版本，文档 75 份并存，无法判断哪份是当前依据。曾考虑“每个版本一个文件夹”，但这会让构建、测试、IDE、依赖路径都复制一份，且无法可靠回答“当前是哪个版本”。

## 决策

- 活跃源码树只有一份，固定在 `src/asr`、`src/capture`、`src/ui`。
- 版本用 git tag/branch 表达：`v4.1.1-baseline` → `release/5.0` → `refactor/5.0-normalize` → `v5.0.0-alpha.1` → `v5.0.0`。
- 旧模块/旧文档/旧结果移入 `archive/`，只读，不参与构建。
- 发布产物放 `dist/` 或 release 附件，不提交 `.so`、`.a`、`target/`。

## 后果

- 目录不再靠“版本文件夹”区分，靠 tag 和文档头 `version/verified_commit`。
- 旧内容不删除，保留可追溯性；但任何当前决策不得引用 `archive/`。
- 构建脚本路径一次迁移后长期稳定；后续升级不再搬目录。

## 被否决

- 每版本一个文件夹：路径重复、构建重复、无法表达“当前”。
- 直接删除旧内容：丢失回滚与审计材料。
