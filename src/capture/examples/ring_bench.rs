//! `Ring` 单读 / 双读 / pre-roll 定位的微基准（不依赖 PipeWire 设备）。
//!
//! 运行：
//!   PATH=/home/yuewanghai/.rustup/toolchains/1.92-x86_64-unknown-linux-gnu/bin:$PATH \
//!     cargo run --release --example ring_bench
//!
//! 这不是端到端采集基准，只测 ring 的写入、peek/commit 和 seek_preroll。
//! 三个数字：每音频秒的 ring 开销、双读额外拷贝、8192 ms 容量内存。

use std::time::Instant;

use qwen_capture::ring::Ring;

const SAMPLE_RATE: usize = 16_000;
const FRAME_MS: usize = 10;
const FRAME_SAMPLES: usize = SAMPLE_RATE * FRAME_MS / 1000;
const AUDIO_SECONDS: usize = 120;

fn frame() -> Vec<i16> {
    (0..FRAME_SAMPLES)
        .map(|i| ((i * 37 + 11) % 2000) as i16 - 1000)
        .collect()
}

fn bench(name: &str, ring: &Ring, dual: bool) {
    let src = frame();
    let frames = AUDIO_SECONDS * 1000 / FRAME_MS;
    let mut dst = vec![0i16; FRAME_SAMPLES];
    let t0 = Instant::now();
    let mut read_bytes = 0u64;
    for _ in 0..frames {
        ring.write(&src);
        let n = ring.peek(&mut dst);
        read_bytes += (n * 2) as u64;
        if dual {
            let n2 = ring.peek(&mut dst);
            read_bytes += (n2 * 2) as u64;
        }
        ring.commit(n);
    }
    let elapsed = t0.elapsed();
    println!(
        "{{\"mode\":\"{}\",\"audio_s\":{},\"wall_ms\":{:.3},\"us_per_audio_s\":{:.1},\"read_bytes\":{},\"ring_bytes\":{}}}",
        name,
        AUDIO_SECONDS,
        elapsed.as_secs_f64() * 1000.0,
        elapsed.as_secs_f64() * 1_000_000.0 / AUDIO_SECONDS as f64,
        read_bytes,
        ring.capacity() * 2
    );
}

fn bench_preroll(ring_ms: usize) {
    let cap = ring_ms * SAMPLE_RATE / 1000;
    let ring = Ring::new(cap);
    let src: Vec<i16> = (0..SAMPLE_RATE).map(|i| i as i16).collect();
    ring.write(&src);
    for preroll_ms in [0usize, 128, 256, 512, 1024] {
        let t0 = Instant::now();
        let rounds = 1_000_000;
        let mut last = 0u64;
        for _ in 0..rounds {
            last = ring.seek_preroll((preroll_ms * SAMPLE_RATE / 1000) as u64);
        }
        let elapsed = t0.elapsed();
        println!(
            "{{\"mode\":\"seek_preroll\",\"preroll_ms\":{},\"rounds\":{},\"ns_per_call\":{:.1},\"last_r\":{}}}",
            preroll_ms,
            rounds,
            elapsed.as_nanos() as f64 / rounds as f64,
            last
        );
    }
}

fn main() {
    let ring_ms = 8192usize;
    let cap = ring_ms * SAMPLE_RATE / 1000;
    println!(
        "{{\"capacity_samples\":{},\"capacity_ms\":{},\"capacity_bytes\":{}}}",
        cap,
        ring_ms,
        cap * 2
    );
    bench("single", &Ring::new(cap), false);
    bench("dual_shared", &Ring::new(cap), true);
    bench_preroll(ring_ms);
}
