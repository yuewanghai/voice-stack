//! 伪造源：不需要 PipeWire，也不需要真实时钟，直接把"生产—消费"循环跑起来。
//!
//! 目的不是测延时（那必须接真设备），而是测**帧守恒**：
//!
//! ```text
//! 写入总样本 W  ==  成功喂入 F  +  因 ASR 拒收而重试丢失 D  +  ring 内滞留 R
//! ```
//!
//! 这条等式一旦破，说明 ring 的读指针被谁偷偷动了，或者 commit 了不该 commit 的帧。
//! 它比任何延时数字都更早暴露 bug。

use qwen_capture::ring::ms_to_samples;
use qwen_capture::{Cfg, Capture, PumpOutcome};

/// 48 kHz 下一个 256 样本 quantum（5.333 ms）折算到 16 kHz 域是 85.33 样本，
/// 所以交替写 85 与 86，长期平均严格等于 1/3。
fn quantum_samples(i: u64) -> usize {
    if i % 3 == 0 {
        86
    } else {
        85
    }
}

#[test]
fn frame_conservation_with_rejections() {
    let cfg = Cfg::default();
    let cap = Capture::new(cfg);
    // 绑定一个假句柄：非 0 即可（pump_once 只看是否绑定）
    let fake_asr = 0xdead_beef_usize;
    cap.bind_for_test(fake_asr);

    let mut written: u64 = 0;
    let mut fed: u64 = 0;
    let mut rejected: u64 = 0;

    // 模拟 3 秒音频（约 563 个 quantum），前 20 个 quantum 里 ASR 还没起来（返回 1003）
    let quanta = 563u64;
    for i in 0..quanta {
        let len = quantum_samples(i);
        let chunk: Vec<i16> = (0..len).map(|k| (i as i16) * 3 + k as i16).collect();
        cap.push_pcm(&chunk);
        written += len as u64;

        // 每写一个 quantum 就尝试喂一帧 128 ms（2048 样本）
        loop {
            let started = i >= 20;
            let outcome = cap.pump_once(2048, |frame| {
                if !started {
                    Some(1003) // 任务未启动：帧被拒，读指针必须原地不动
                } else {
                    assert!(frame.len() <= 2048);
                    None
                }
            });
            match outcome {
                PumpOutcome::Fed(s) => fed += s as u64,
                PumpOutcome::Rejected { samples, .. } => {
                    rejected += samples as u64;
                    break; // 拒收后不要死循环重试同一帧
                }
                PumpOutcome::RingEmpty | PumpOutcome::NoTarget => break,
            }
        }
    }

    let in_ring = cap.ring().available() as u64;
    assert_eq!(
        written,
        fed + in_ring,
        "帧守恒破：written={written} fed={fed} in_ring={in_ring} rejected={rejected}"
    );
    assert!(fed > 0, "应该有帧被喂进去");
    // 拒收期间不推进读指针 → 这些样本最终都会以"成功喂入"或"仍在 ring 里"的形式出现，
    // 所以 rejected 不应导致样本消失。
}

#[test]
fn preroll_cold_and_warm() {
    let cap = Capture::new(Cfg::default());
    let ring = cap.ring();
    // 冷启动：只有 100 ms
    ring.write(&vec![1i16; ms_to_samples(100) as usize]);
    ring.seek_preroll(ms_to_samples(256));
    assert_eq!(ring.backlog(), ms_to_samples(100), "不足 320ms 时按实际长度回捞");

    // 热态：有 1 s
    ring.write(&vec![2i16; ms_to_samples(900) as usize]);
    let before = ring.backlog();
    ring.seek_preroll(ms_to_samples(256));
    assert_eq!(ring.backlog(), ms_to_samples(256), "足够时只取 320ms（before={before}）");
}

#[test]
fn inactive_stops_feed_but_keeps_ring_writing() {
    let cap = Capture::new(Cfg::default());
    cap.set_active(false);
    assert!(!cap.is_active());
    let dropped = cap.push_pcm(&[0i16; 2048]);
    assert_eq!(dropped, 0, "active=0 只停 ASR 消费，ring 必须继续写");
    let ring = cap.ring();
    assert_eq!(ring.available(), 2048, "暂停期音频应留在 ring，供后续 pre-roll");

    // 恢复只跳过暂停期积压，不擦样本；pre-roll 仍能回捞。
    cap.set_active(true);
    assert_eq!(ring.available(), 0, "恢复时跳过旧积压");
    ring.seek_preroll(ms_to_samples(128));
    assert_eq!(ring.available(), ms_to_samples(128), "pre-roll 样本仍在 ring 里");
    cap.push_pcm(&[0i16; 2048]);
    assert_eq!(ring.available(), ms_to_samples(128) + 2048);
}

/// `mark_floor` 是隐私边界：锁屏后不得再回捞更早音频。
#[test]
fn preroll_floor_blocks_old_audio() {
    let cap = Capture::new(Cfg::default());
    let ring = cap.ring();
    ring.write(&vec![1i16; ms_to_samples(400) as usize]);
    cap.mark_preroll_floor();
    ring.write(&vec![2i16; ms_to_samples(400) as usize]);
    ring.seek_preroll(ms_to_samples(1024));
    assert_eq!(ring.available(), ms_to_samples(400), "只能回捞 floor 之后的 400ms");
}

/// 账本单位：ring 常写后，暂停不再产生丢弃；只有真正溢出才记账。
#[test]
fn inactive_does_not_count_dropped_bytes() {
    let cap = Capture::new(Cfg::default());
    cap.set_active(false);
    let chunk: Vec<i16> = vec![0; 1600];
    let d = cap.push_pcm(&chunk);
    assert_eq!(d, 0, "暂停不丢样本");
    let stats = cap.stats_json();
    assert!(
        stats.contains("\"dropped_bytes\":0"),
        "暂停不应产生 dropped_bytes：{stats}"
    );
    assert!(
        stats.contains("\"feed_active\":0") && stats.contains("\"write_active\":1"),
        "stats 必须区分 feed 与 write：{stats}"
    );
}

#[test]
fn overflow_never_loses_more_than_capacity() {
    // 生产远快于消费：ring 应稳定在容量上限，多余样本计入丢弃
    let cap = Capture::new(Cfg::default());
    let mut dropped_total: u64 = 0;
    for _ in 0..1000 {
        dropped_total += cap.push_pcm(&[3i16; 256]);
    }
    let ring = cap.ring();
    assert_eq!(ring.available() as usize, ring.capacity(), "满后应稳定在容量");
    let total = 1000 * 256u64;
    let kept = ring.available();
    assert_eq!(dropped_total, total - kept, "丢弃数 = 写入 - 留存");
}

/// ring 溢出路径同样按字节记账，且账本与“写不进 ring 的那部分”严格对齐。
#[test]
fn dropped_bytes_on_ring_overflow_is_bytes() {
    let cap = Capture::new(Cfg::default());
    let cap_samples = ms_to_samples(cap.cfg().ring_ms as u64) as usize;
    let extra: usize = 500;
    let chunk: Vec<i16> = (0..cap_samples + extra).map(|i| i as i16).collect();
    let dropped_samples = cap.push_pcm(&chunk);
    assert_eq!(dropped_samples, extra as u64, "只有超出的部分被丢");
    let stats = cap.stats_json();
    assert!(
        stats.contains(&format!("\"dropped_bytes\":{}", extra * 2)),
        "溢出必须记 {} 字节：{stats}",
        extra * 2
    );
}

#[test]
fn cfg_tail_grid_and_bounds() {
    // 默认：pre-roll 8 帧、tail 8 帧。
    let d = qwen_capture::Cfg::default();
    assert_eq!(d.preroll_ms, 256);
    assert_eq!(d.tail_ms, 256);
    assert_eq!(d.tail_min_ms, 128);

    // 非 64 ms 整数倍向下取整，不报错（真实值进 stats）。
    let c = qwen_capture::Cfg::parse(Some(r#"{"preroll_ms":200,"tail_ms":200}"#)).unwrap();
    assert_eq!(c.preroll_ms, 192);
    assert_eq!(c.tail_ms, 192);
    assert_eq!(c.tail_min_ms, 128, "默认 tail_min 不超过 tail_ms");
    let c = qwen_capture::Cfg::parse(Some(r#"{"preroll_ms":100}"#)).unwrap();
    assert_eq!(c.preroll_ms, 64, "pre-roll 按 64 ms 网格取整");

    // 超出 0–640 直接 1002。
    assert!(qwen_capture::Cfg::parse(Some(r#"{"tail_ms":700}"#)).is_err());
    // tail=0 合法：只投喂残留，不加墙钟。
    let z = qwen_capture::Cfg::parse(Some(r#"{"tail_ms":0}"#)).unwrap();
    assert_eq!(z.tail_ms, 0);
    assert_eq!(z.tail_min_ms, 0, "tail=0 时 tail_min 也必须为 0");
    let m = qwen_capture::Cfg::parse(Some(r#"{"tail_ms":64,"tail_min_ms":200}"#)).unwrap();
    assert_eq!(m.tail_min_ms, 64, "tail_min 不得超过 tail_ms");
}
