//! 用真实 16k/mono/s16le raw 文件跑 `Ring::select_preroll`，输出 JSONL。
//!
//! 用法：`cargo run --release --example preroll_probe -- file1.raw file2.raw ...`
//! 每个文件只取末尾 `--window-ms`（默认 256 ms）作为 pre 窗口，模拟“按键时刻在文件末尾”。

use std::env;
use std::fs;
use qwen_capture::ring::{ms_to_samples, Ring};

fn main() {
    let mut window_ms = 256u64;
    let mut paths = Vec::new();
    let mut args = env::args().skip(1);
    while let Some(a) = args.next() {
        if a == "--window-ms" {
            window_ms = args.next().and_then(|s| s.parse().ok()).unwrap_or(256);
        } else {
            paths.push(a);
        }
    }
    if paths.is_empty() {
        eprintln!("用法：preroll_probe [--window-ms 256] file.raw...");
        std::process::exit(2);
    }
    for path in paths {
        let bytes = match fs::read(&path) {
            Ok(b) => b,
            Err(e) => {
                println!(
                    "{{\"file\":\"{}\",\"error\":\"{}\"}}",
                    path.replace('"', "'"),
                    e.to_string().replace('"', "'")
                );
                continue;
            }
        };
        let samples: Vec<i16> = bytes
            .chunks_exact(2)
            .map(|c| i16::from_le_bytes([c[0], c[1]]))
            .collect();
        let ring = Ring::new(16_384);
        ring.write(&samples);
        let started = std::time::Instant::now();
        let sel = ring.select_preroll(ms_to_samples(window_ms));
        let elapsed_us = started.elapsed().as_micros();
        println!(
            "{{\"file\":\"{}\",\"samples\":{},\"ms\":{},\"floor_rms\":{:.2},\"threshold_rms\":{:.2},\"voice_gap_ms\":{},\"voiced_blocks\":{},\"select_us\":{}}}",
            path.replace('"', "'"),
            sel.samples,
            sel.samples * 1000 / 16_000,
            sel.floor_rms,
            sel.threshold_rms,
            if sel.last_voice_gap_ms == u32::MAX { 0 } else { sel.last_voice_gap_ms },
            sel.voiced_blocks,
            elapsed_us
        );
    }
}
