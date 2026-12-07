//! AudioPreprocessor —— `qwen-asr-core` 之上的宿主音频接入层。
//!
//! 模块划分与设计规范一一对应：
//! - [`config`]   §10 / §10.1 配置解析与校验
//! - [`resample`] §2 下混公式、§7.3 重采样群延迟
//! - [`segment`]  §7.2 语音段状态机、§7.3 时间基准
//! - [`vad`]      §6 后端策略、§6.3 档位联动、§4.1 预算
//! - [`pipeline`] §4 线程纪律、§5 对齐矩阵、§9.5 门控、§11 时序
//! - [`abi`]      §9 C ABI（14 个导出符号）

// C ABI 入口按 C 约定必须是 safe extern fn（C 侧无法传递 Rust 的 unsafe 语义），
// 指针解引用由入口内部的空指针 + 魔数校验承担，因此关闭该 lint。
#![allow(clippy::not_unsafe_ptr_arg_deref)]

pub mod abi;
pub mod config;
pub mod pipeline;
pub mod resample;
pub mod segment;
pub mod vad;
