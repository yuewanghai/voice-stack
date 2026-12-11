    use super::*;

    #[test]
    fn write_then_read_roundtrip() {
        let ring = Ring::new(1024);
        let data: Vec<i16> = (0..100).collect();
        assert_eq!(ring.write(&data), 0);
        assert_eq!(ring.available(), 100);

        let mut out = vec![0i16; 100];
        assert_eq!(ring.peek(&mut out), 100);
        assert_eq!(out, data);
        // peek 不推进
        assert_eq!(ring.available(), 100);
        ring.commit(100);
        assert_eq!(ring.available(), 0);
    }

    #[test]
    fn peek_does_not_advance_without_commit() {
        let ring = Ring::new(1024);
        let data: Vec<i16> = (0..40).collect();
        ring.write(&data);

        // 模拟 feed_pcm 三次失败：读指针原地不动，重读同一段
        for _ in 0..3 {
            let mut out = vec![0i16; 40];
            assert_eq!(ring.peek(&mut out), 40);
            assert_eq!(out, data, "重试必须读到完全相同的内容");
            assert_eq!(ring.read_pos(), 0);
        }
        ring.commit(40);
        assert_eq!(ring.read_pos(), 40);
    }

    #[test]
    fn overflow_drops_oldest_and_counts() {
        let cap = 64;
        let ring = Ring::new(cap);
        // 写 100 个，前 36 个应被覆盖
        let data: Vec<i16> = (0..100).collect();
        let dropped = ring.write(&data);
        assert_eq!(dropped, 36, "丢最旧：100 - 64");
        assert_eq!(ring.available(), 64);

        let mut out = vec![0i16; 64];
        ring.peek(&mut out);
        assert_eq!(out[0], 36, "最旧的 0..36 被覆盖，起点应为 36");
        assert_eq!(out[63], 99);
    }

    #[test]
    fn has_voice_detects_silence_and_speech() {
        let ring = Ring::new(1024);
        ring.write(&vec![0i16; 320]);
        assert!(!ring.has_voice(320, 300), "全静音不应判为有语音");

        let mut speech = vec![0i16; 320];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);
        assert!(ring.has_voice(320, 300), "周期信号应判为有语音");
    }

    fn tone(n: usize, amp: i16) -> Vec<i16> {
        (0..n)
            .map(|i| if i % 2 == 0 { amp } else { -amp })
            .collect()
    }

    fn speech_then_silence(pre_speech_ms: u64, trailing_silence_ms: u64) -> Vec<i16> {
        let mut v = tone(ms_to_samples(pre_speech_ms) as usize, 800);
        v.extend(std::iter::repeat_n(
            0,
            ms_to_samples(trailing_silence_ms) as usize,
        ));
        v
    }

    #[test]
    fn preroll_selects_128ms_for_short_word_at_edge_after_guard() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(64, 0));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(
            sel.samples,
            ms_to_samples(128),
            "64 ms 短词 + 32 ms 起点护栏应保留 128 ms"
        );
        assert_eq!(sel.last_voice_gap_ms, 0);
        assert_eq!(sel.voiced_blocks, 1);
    }

    #[test]
    fn preroll_rounds_short_voice_up_to_64ms() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(24, 0));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(
            sel.samples,
            ms_to_samples(64),
            "不足 64 ms 应向上补到 64 ms"
        );
        assert_eq!(sel.last_voice_gap_ms, 0);
    }

    #[test]
    fn preroll_trims_leading_silence_but_keeps_contiguous_tail() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        // 128 ms 语音 + 128 ms 静音：语音结束点距按键 128 ms，属于上一句尾巴。
        ring.write(&speech_then_silence(128, 128));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, 0, "末次语音距按键超过 64 ms 应判为上一句尾巴");

        // 192 ms 语音 + 64 ms 静音：结束点仍在 64 ms 窗口内，保留完整后缀。
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(192, 64));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, ms_to_samples(256));
        assert_eq!(sel.last_voice_gap_ms, 64);
    }

    #[test]
    fn preroll_selects_192ms_then_256ms() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(128, 0));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, ms_to_samples(192));
        assert_eq!(sel.voiced_blocks, 2);

        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; ms_to_samples(1_000) as usize]);
        ring.write(&speech_then_silence(256, 0));
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, ms_to_samples(256));
        assert_eq!(sel.voiced_blocks, 4);
    }

    #[test]
    fn preroll_rejects_low_level_noise_only() {
        let ring = Ring::new(16_384);
        let mut v = vec![0i16; ms_to_samples(1_000) as usize];
        v.extend(tone(ms_to_samples(256) as usize, 50));
        ring.write(&v);
        let sel = ring.select_preroll(ms_to_samples(256));
        assert_eq!(sel.samples, 0, "低电平噪声不应被当成语音");
    }

    #[test]
    fn preroll_adaptive_floor_does_not_swallow_speech_after_noise() {
        let ring = Ring::new(16_384);
        let mut v = tone(ms_to_samples(1_000) as usize, 60); // 持续底噪
        v.extend(tone(ms_to_samples(128) as usize, 900)); // 明显高于底噪的语音
        ring.write(&v);
        let sel = ring.select_preroll(ms_to_samples(128));
        assert_eq!(sel.samples, ms_to_samples(128));
        assert!(
            sel.threshold_rms > 140.0,
            "门限应随底噪抬高：{}",
            sel.threshold_rms
        );
        assert!(
            sel.threshold_rms < 900.0,
            "门限不应高到吞掉语音：{}",
            sel.threshold_rms
        );
    }

    #[test]
    fn write_larger_than_capacity_keeps_tail() {
        let ring = Ring::new(64);
        let data: Vec<i16> = (0..1000).collect();
        let dropped = ring.write(&data);
        assert_eq!(dropped, 1000 - 64);
        let mut out = vec![0i16; 64];
        ring.peek(&mut out);
        assert_eq!(out[0], 1000 - 64);
        assert_eq!(out[63], 999);
    }

    #[test]
    fn preroll_cold_start_gives_what_it_has() {
        let ring = Ring::new(16384);
        // 只有 100 ms（1600 样本），要 320 ms
        let data = vec![7i16; 1600];
        ring.write(&data);
        let pos = ring.seek_preroll(ms_to_samples(320));
        // 起点被夹到 w - cap 的下界之上；实际可回捞 1600，所以 r 应为 0
        assert_eq!(pos, 0);
        assert_eq!(ring.backlog(), 1600);
    }

    #[test]
    fn preroll_exact_320ms() {
        let ring = Ring::new(16384);
        // 写 1 s，读指针停在 0
        let data = vec![1i16; 16000];
        ring.write(&data);
        let pos = ring.seek_preroll(ms_to_samples(320));
        assert_eq!(pos, 16000 - 5120);
        assert_eq!(ring.backlog(), 5120);
    }

    #[test]
    fn preroll_can_rewind_but_not_before_floor() {
        let ring = Ring::new(16384);
        ring.write(&vec![1i16; 16000]);
        let _pos1 = ring.seek_preroll(ms_to_samples(320));
        ring.commit(1000);
        // 再 seek：允许回退到 w-320ms，保证 end 后流常开也能回捞按键前音频。
        let pos2 = ring.seek_preroll(ms_to_samples(320));
        assert_eq!(pos2, ring.write_pos() - ms_to_samples(320));
        // floor 之后不得再回退。
        ring.mark_floor();
        let pos3 = ring.seek_preroll(ms_to_samples(320));
        assert_eq!(pos3, ring.write_pos(), "锁屏 floor 之后不允许回捞更早音频");
    }

    #[test]
    fn preroll_clamped_by_capacity() {
        let cap = 1024;
        let ring = Ring::new(cap);
        // 写 10 个整环，r 仍在 0，w - cap 早已超过 preroll
        for _ in 0..10 {
            ring.write(&vec![3i16; cap]);
        }
        let w = ring.write_pos();
        let pos = ring.seek_preroll(ms_to_samples(320)); // 5120 > cap
        assert_eq!(pos, w - cap as u64, "preroll 大于容量时夹到 w - cap");
    }

    #[test]
    fn wrap_around_preserves_order() {
        let cap = 128;
        let ring = Ring::new(cap);
        let mut expect: i16 = 0;
        for round in 0..50 {
            let chunk: Vec<i16> = (0..cap as i16).map(|i| i + round * 128).collect();
            let d = ring.write(&chunk);
            assert_eq!(d, 0, "恰好整环写入不丢弃（r 同步跟进）");
            let mut out = vec![0i16; cap];
            assert_eq!(ring.peek(&mut out), cap);
            for (i, v) in out.iter().enumerate() {
                assert_eq!(*v, chunk[i], "round {} idx {}", round, i);
            }
            ring.commit(cap);
            expect = chunk[cap - 1];
        }
        let _ = expect;
    }

    #[test]
    fn clear_sets_r_to_w() {
        let ring = Ring::new(1024);
        ring.write(&vec![5i16; 500]);
        assert_eq!(ring.available(), 500);
        ring.clear();
        assert_eq!(ring.available(), 0);
        let mut out = vec![0i16; 16];
        assert_eq!(ring.peek(&mut out), 0);
    }

    #[test]
    fn idle_trim_keeps_latest_window() {
        let ring = Ring::new(16384);
        ring.write(&vec![7i16; 24_000]);
        assert_eq!(ring.available(), 16_384);
        ring.trim_to(ms_to_samples(1_000));
        assert_eq!(
            ring.available(),
            ms_to_samples(1_000),
            "空闲裁剪只保留最近 1 秒"
        );
        // 下一次 begin 仍能在 1 秒窗口内回捞 256 ms 的 pre-roll。
        let pos = ring.seek_preroll(ms_to_samples(256));
        assert_eq!(pos, ring.write_pos() - ms_to_samples(256));
        // 更短的保留窗口只会继续丢弃，不会把读指针拉回到更早位置。
        ring.trim_to(ms_to_samples(64));
        assert_eq!(
            ring.available(),
            ms_to_samples(64),
            "trim_to 只前移读指针，不回退"
        );
        ring.trim_to(0);
        assert_eq!(ring.available(), 0, "keep=0 等价清空");
    }


    #[test]
    fn gated_pre_roll_drops_silent_lead_and_keeps_voiced_lead() {
        let ring = Ring::new(16_384);
        // 100 ms 静音 + 50 ms 语音：onset 在 50 ms，前导 64 ms 全是静音。
        ring.write(&vec![0i16; 800]);
        let speech = tone(800, 800);
        ring.write(&speech);
        assert_eq!(ring.voice_onset_ms(), Some(50));
        let pos = ring
            .seek_voice_onset_gated(64, 300.0)
            .expect("静音前导也应定位到 onset");
        assert_eq!(pos, 800, "前导静音不应被当作 pre-roll 上传");

        // 手动把 onset 放到 100 ms：前导 36–100 ms 是语音，应保留 64 ms pre-roll。
        let ring = Ring::new(16_384);
        ring.write(&tone(1_600, 800));
        ring.voice_onset.0.store(1_600, Ordering::Release);
        let pos = ring
            .seek_voice_onset_gated(64, 300.0)
            .expect("有声前导应保留");
        assert_eq!(pos, 1_600 - ms_to_samples(64), "有声 pre-roll 应回捞 64 ms");
    }

    #[test]
    fn voice_marker_finds_first_energy_frame() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; 1_600]); // 100 ms 旧音频，不能算进本轮
        ring.reset_voice_marker();
        ring.write(&vec![0i16; 800]); // 50 ms 前导静音
        let mut speech = vec![0i16; 800];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);

        assert_eq!(ring.voice_onset_ms(), Some(50));
        let pos = ring.seek_voice_onset(0).expect("应能定位到能量起点");
        assert_eq!(pos, 2_400, "100 ms 旧音频 + 50 ms 静音后才是起点");
        assert_eq!(ring.read_pos(), pos);
    }

    #[test]
    fn voice_marker_reset_ignores_previous_speech() {
        let ring = Ring::new(16_384);
        let mut speech = vec![0i16; 800];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);
        // 构造后写入的语音会自然命中；provisional 的语义由 reset 重新划界。
        ring.reset_voice_marker();
        ring.write(&vec![0i16; 1_600]);
        assert!(ring.voice_onset_ms().is_none(), "reset 后的静音不能触发");
        assert!(ring.seek_voice_onset(0).is_none(), "无能量时读指针不应移动");
    }

    #[test]
    fn stale_onset_is_cleared_and_rescanned() {
        let ring = Ring::new(16_384);
        ring.write(&vec![0i16; 1_600]);
        ring.reset_voice_marker();
        // 模拟 reset 与生产者发布之间的窗口：旧 epoch 的 onset 落在新 epoch 之前。
        ring.voice_onset.0.store(1_500, Ordering::Release);
        assert!(ring.voice_onset_ms().is_none());
        assert_eq!(
            ring.voice_onset.0.load(Ordering::Acquire),
            u64::MAX,
            "无效 onset 必须被清回 MAX，否则后续写入永远不再扫描"
        );

        ring.write(&vec![0i16; 800]);
        let mut speech = vec![0i16; 800];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);
        assert_eq!(ring.voice_onset_ms(), Some(50), "清回 MAX 后必须重新命中");
    }

    #[test]
    fn vad_mode_suppresses_raw_onset_and_accepts_external_publish() {
        let ring = Ring::new(16_384);
        ring.set_raw_onset_enabled(false);
        ring.reset_voice_marker();
        let mut speech = vec![0i16; 800];
        for (i, x) in speech.iter_mut().enumerate() {
            *x = if i % 2 == 0 { 800 } else { -800 };
        }
        ring.write(&speech);
        assert!(
            ring.voice_onset_ms().is_none(),
            "VAD 模式下原始 RMS/peak 不得直接发布 onset"
        );
        assert!(ring.publish_vad_onset(0), "模型确认后应能发布起点");
        assert_eq!(ring.voice_onset_ms(), Some(0));
        assert!(!ring.publish_vad_onset(0), "onset 只能发布一次");
    }

    #[test]
    fn copy_abs_maybe_pads_before_ring_floor() {
        let ring = Ring::new(64);
        ring.write(&vec![7i16; 64]);
        let out = ring.copy_abs_maybe(32, 64);
        assert_eq!(out.len(), 64);
        assert_eq!(out[0], 7);
        assert_eq!(out[31], 7);
        assert_eq!(out[32], 0, "越过写指针的部分补零");
        assert_eq!(out[63], 0);
    }

    #[test]
    fn counters_on_separate_cache_lines() {
        let ring = Ring::new(64);
        assert!(ring.counters_are_separate(), "w 与 r 必须不同 cache line");
        assert_eq!(std::mem::align_of::<Padded>(), 64);
    }

    #[test]
    fn commit_if_same_rejects_stale_window_after_clear() {
        let ring = Ring::new(16);
        ring.write(&[1i16; 8]);
        let seq = ring.read_seq();
        let mut out = vec![0i16; 8];
        let window = ring.peek_window(&mut out);
        assert_eq!(window.n, 8);
        assert_eq!(window.seq, seq);
        ring.clear();
        assert!(!ring.commit_if_same(&window), "clear 后旧窗口的 commit 必须被拒");
        assert_eq!(ring.read_pos(), ring.write_pos());
    }

    #[test]
    fn overflow_advances_read_seq_and_keeps_consumer_cursor_safe() {
        let ring = Ring::new(8);
        ring.write(&[1i16; 8]);
        let seq0 = ring.read_seq();
        ring.write(&[3i16; 16]);
        assert_eq!(ring.read_pos(), 8);
        assert!(ring.read_seq() > seq0, "生产者覆盖样本时必须递增读代际");
    }

    #[test]
    fn concurrent_writer_reader_and_control_do_not_corrupt_cursor() {
        use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
        use std::sync::Arc;
        use std::time::Duration;

        let ring = Arc::new(Ring::new(4096));
        let stop = Arc::new(AtomicBool::new(false));
        let produced = Arc::new(AtomicUsize::new(0));
        let consumed = Arc::new(AtomicUsize::new(0));

        let writer = {
            let ring = ring.clone();
            let produced = produced.clone();
            std::thread::spawn(move || {
                for i in 0..2_000usize {
                    let chunk = vec![(i % 97) as i16; 160];
                    ring.write(&chunk);
                    produced.fetch_add(chunk.len(), Ordering::Relaxed);
                    if i % 10 == 0 {
                        std::thread::sleep(Duration::from_micros(200));
                    }
                }
            })
        };

        let reader = {
            let ring = ring.clone();
            let stop = stop.clone();
            let consumed = consumed.clone();
            std::thread::spawn(move || {
                let mut dst = vec![0i16; 576];
                while !stop.load(Ordering::Acquire) {
                    let window = ring.peek_window(&mut dst);
                    assert!(window.n <= dst.len(), "peek 不得越过目标缓冲");
                    if window.n > 0 && ring.commit_if_same(&window) {
                        consumed.fetch_add(window.n, Ordering::Relaxed);
                    }
                }
            })
        };

        let control = {
            let ring = ring.clone();
            let stop = stop.clone();
            std::thread::spawn(move || {
                for i in 0..10_000usize {
                    if stop.load(Ordering::Acquire) {
                        break;
                    }
                    let _ = ring.seek_preroll(256);
                    let _ = ring.seek_voice_onset(64);
                    if i % 17 == 0 {
                        ring.trim_to(1024);
                    }
                    if i % 97 == 0 {
                        ring.clear();
                    }
                    std::thread::yield_now();
                }
            })
        };

        writer.join().unwrap();
        std::thread::sleep(Duration::from_millis(5));
        stop.store(true, Ordering::Release);
        reader.join().unwrap();
        control.join().unwrap();

        assert_eq!(produced.load(Ordering::Relaxed), 320_000);
        assert!(
            consumed.load(Ordering::Relaxed) > 0,
            "并发 seek/clear 下读者不能完全饥饿"
        );
        assert!(ring.read_pos() <= ring.write_pos(), "读指针不得越过写指针");
        assert!(ring.write_pos() - ring.read_pos() <= ring.capacity() as u64);
    }
