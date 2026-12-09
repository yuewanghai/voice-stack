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

/// 改造前的切片拷贝模型：同一块 ring、同样的 wrap 和读写语义，
/// 但没有 AtomicI16/代际校验。用它作为成本下界，不和真实并发正确性混在一起。
struct PlainRing {
    buf: Vec<i16>,
    cap: usize,
    mask: usize,
    w: u64,
    r: u64,
}

impl PlainRing {
    fn new(cap: usize) -> Self {
        assert!(cap.is_power_of_two());
        Self {
            buf: vec![0; cap],
            cap,
            mask: cap - 1,
            w: 0,
            r: 0,
        }
    }

    fn write(&mut self, src: &[i16]) {
        let start = self.w as usize & self.mask;
        let first = src.len().min(self.cap - start);
        self.buf[start..start + first].copy_from_slice(&src[..first]);
        if first < src.len() {
            let rest = src.len() - first;
            self.buf[..rest].copy_from_slice(&src[first..]);
        }
        self.w += src.len() as u64;
        if self.w - self.r > self.cap as u64 {
            self.r = self.w - self.cap as u64;
        }
    }

    fn peek(&self, dst: &mut [i16]) -> usize {
        let avail = (self.w - self.r) as usize;
        let n = avail.min(dst.len());
        if n == 0 {
            return 0;
        }
        let start = self.r as usize & self.mask;
        let first = n.min(self.cap - start);
        dst[..first].copy_from_slice(&self.buf[start..start + first]);
        if first < n {
            let rest = n - first;
            dst[first..first + rest].copy_from_slice(&self.buf[..rest]);
        }
        n
    }

    fn commit(&mut self, n: usize) {
        self.r = (self.r + n as u64).min(self.w);
    }
}

fn frame() -> Vec<i16> {
    (0..FRAME_SAMPLES)
        .map(|i| ((i * 37 + 11) % 2000) as i16 - 1000)
        .collect()
}

fn bench_plain(name: &str, ring_ms: usize) -> f64 {
    let cap = ring_ms * SAMPLE_RATE / 1000;
    let mut ring = PlainRing::new(cap);
    let src = frame();
    let frames = AUDIO_SECONDS * 1000 / FRAME_MS;
    let mut dst = vec![0i16; FRAME_SAMPLES];
    let t0 = Instant::now();
    let mut read_bytes = 0u64;
    for _ in 0..frames {
        ring.write(&src);
        let n = ring.peek(&mut dst);
        read_bytes += (n * 2) as u64;
        ring.commit(n);
    }
    let elapsed = t0.elapsed();
    let us = elapsed.as_secs_f64() * 1_000_000.0 / AUDIO_SECONDS as f64;
    println!(
        "{{\"mode\":\"{}\",\"audio_s\":{},\"wall_ms\":{:.3},\"us_per_audio_s\":{:.1},\"read_bytes\":{},\"ring_bytes\":{}}}",
        name,
        AUDIO_SECONDS,
        elapsed.as_secs_f64() * 1000.0,
        us,
        read_bytes,
        cap * 2
    );
    us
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
    let plain_us = bench_plain("plain_slice", ring_ms);
    bench("single", &Ring::new(cap), false);
    bench("dual_shared", &Ring::new(cap), true);
    // 再跑一次 atomic 单读，用于和 plain 做同口径比值。
    let atomic_us = {
        let mut dst = vec![0i16; FRAME_SAMPLES];
        let ring = Ring::new(cap);
        let src = frame();
        let frames = AUDIO_SECONDS * 1000 / FRAME_MS;
        let t0 = Instant::now();
        for _ in 0..frames {
            let seq = ring.read_seq();
            ring.write(&src);
            let n = ring.peek(&mut dst);
            let _ = ring.commit_if_same(n, seq);
        }
        t0.elapsed().as_secs_f64() * 1_000_000.0 / AUDIO_SECONDS as f64
    };
    println!(
        "{{\"mode\":\"atomic_ratio\",\"plain_us_per_audio_s\":{:.1},\"atomic_us_per_audio_s\":{:.1},\"ratio\":{:.2}}}",
        plain_us, atomic_us, atomic_us / plain_us
    );
    bench_preroll(ring_ms);
}
