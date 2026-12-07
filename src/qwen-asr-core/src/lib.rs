// 4.0 骨架期：旧 3.0.6 内部实现暂未被新 ABI 引用，先压掉 dead_code 噪音。
#![cfg_attr(feature = "abi-v4", allow(dead_code))]

//! Qwen-Audio-3.1-ASR-Flash-Message 云端 ASR 会话核心库。
//!
//! 路线：Rust 内核 + 稳定 C ABI 包装层。本期只实现协议会话、状态机、事件归一化、
//! 背压与错误归一化；音频采集 / 重采样 / 本地 VAD、输入法 UI 适配、密钥持久化
//! 均为上层预留插槽（见设计文档）。

#[cfg(not(feature = "abi-v4"))]
mod abi;
#[cfg(feature = "abi-v4")]
mod abi_v4;
#[allow(dead_code)]
mod agg;
mod channel;
mod config;
mod connection;
mod error;
mod event;
// 3.0：输入层从 audio-preprocessor 迁入（下混 + soxr 重采样），VAD 已删除。
// 3.0.3 起 `feed_pcm_ex` 的会话路径已实际调用 `Resampler` / `downmix_to_mono`；
// 保留 `allow(dead_code)` 只为压掉重采样器自带的少量未用辅助方法。
#[allow(dead_code)]
mod input;
mod protocol;
mod runtime;
mod session;
mod state;
mod transport;

#[cfg(all(test, not(feature = "abi-v4")))]
mod tests;

// 静态校验：头文件 ABI 版本与库实现版本在编译期一致。
#[cfg(not(feature = "abi-v4"))]
const _: () = assert!(abi::ABI_VERSION == 3);
