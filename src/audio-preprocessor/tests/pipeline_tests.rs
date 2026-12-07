use std::collections::VecDeque;
use std::os::raw::{c_int, c_void};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Mutex;

use audio_preprocessor::abi::*;
use audio_preprocessor::config::Config;
use audio_preprocessor::vad::Backend;

#[derive(Debug, Clone, Copy)]
struct Ev {
    kind: u32,
    begin: u64,
    end: u64,
    len: usize,
    dropped: u64,
    frame_ms: i32,
}

static EVENTS: Mutex<VecDeque<Ev>> = Mutex::new(VecDeque::new());
static SERIAL: Mutex<()> = Mutex::new(());

fn serial() -> std::sync::MutexGuard<'static, ()> {
    SERIAL.lock().unwrap_or_else(|e| e.into_inner())
}

fn push_ev(e: Ev) {
    let mut q = EVENTS.lock().unwrap();
    if q.len() < 8192 {
        q.push_back(e);
    }
}

extern "C" fn cb(_user: *mut c_void, ev: *const ApxEvent) {
    let e = unsafe { &*ev };
    push_ev(Ev {
        kind: e.type_,
        begin: e.begin_sample,
        end: e.end_sample,
        len: e.pcm_len,
        dropped: e.dropped_samples,
        frame_ms: e.frame_ms,
    });
}

fn take_events() -> Vec<Ev> {
    EVENTS.lock().unwrap().drain(..).collect()
}

fn make_handle(json: &str) -> *mut c_void {
    let h = new_handle_for_test(Config::from_json(json).expect("cfg")).expect("handle");
    assert_eq!(apx_set_callback(h, Some(cb), std::ptr::null_mut()), 0);
    h
}

/// 48k 立体声正弦，1 秒 = 48000 帧 = 96000 i16
fn stereo_tone(seconds: f32, amp: i16) -> Vec<u8> {
    let n = (48_000.0 * seconds) as usize;
    let mut out = Vec::with_capacity(n * 4);
    for i in 0..n {
        let v = ((i as f32 * 2.0 * std::f32::consts::PI * 220.0 / 48_000.0).sin()
            * amp as f32) as i16;
        out.extend_from_slice(&v.to_le_bytes());
        out.extend_from_slice(&v.to_le_bytes());
    }
    out
}

/// 16k 单声道恒定幅度：绕开重采样器，残块样本数可精确断言，且补零尾巴可辨
fn mono16(n: usize, amp: i16) -> Vec<u8> {
    let mut out = Vec::with_capacity(n * 2);
    for i in 0..n {
        let v = if i % 7 == 0 { amp } else { amp - 1 };
        out.extend_from_slice(&v.to_le_bytes());
    }
    out
}

fn feed(h: *mut c_void, pcm: &[u8]) -> c_int {
    apx_feed_pcm(h, pcm.as_ptr(), pcm.len())
}

static CHECK_TOTAL: AtomicUsize = AtomicUsize::new(0);

#[test]
fn default_handle_uses_energy_without_ort() {
    let _g = serial();
    let h = new_handle_for_test(Config::default());
    // 无 ORT / libfvad 时，auto 退到内置能量后端，绝不假装 Silero
    if let Ok(h) = h {
        let mut eff = ApxEffective {
            struct_size: std::mem::size_of::<ApxEffective>() as u32,
            ..Default::default()
        };
        assert_eq!(apx_get_effective(h, &mut eff), 0);
        assert_eq!(eff.frame_ms, 128);
        assert_eq!(eff.backend, Backend::Energy.as_i32());
        assert_eq!(eff.vad_samples, 512);
        assert_eq!(eff.gated, 0);
        assert!(eff.latency_samples > 0, "重采样群延迟必须如实上报");
        apx_free(h);
    }
}

#[test]
fn blocks_are_produced_at_128ms_with_gate_open() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000}"#);
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    take_events();
    let pcm = stereo_tone(1.0, 1200);
    assert_eq!(feed(h, &pcm), 0);
    let evs = take_events();
    let blocks: Vec<_> = evs.iter().filter(|e| e.kind == 0).collect();
    // 1 秒 128ms 分帧 ≈ 7~8 块
    assert!(blocks.len() >= 7 && blocks.len() <= 8, "blocks={}", blocks.len());
    let mut last_begin = 0u64;
    for b in blocks {
        assert_eq!(b.len, 4096, "块长必须是 128ms/4096B");
        assert_eq!(b.frame_ms, 128);
        // 输出域样本索引必须单调
        assert!(b.begin >= last_begin, "begin 必须单调不减");
        last_begin = b.begin;
    }
    apx_free(h);
}

#[test]
fn gate_closed_buffers_then_releases_without_loss() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000}"#);
    assert_eq!(apx_set_emit_gate(h, 0), 0);
    take_events();
    // 0.6 秒音频压在缓冲里（false 时不该产生任何 BLOCK）
    let pcm = stereo_tone(0.6, 1200);
    assert_eq!(feed(h, &pcm), 0);
    let evs = take_events();
    assert!(evs.iter().all(|e| e.kind != 0), "gate=0 不得直接输出");

    // 打开门控：立刻按 ≤2× 补发（首块应当直接出）
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    let evs = take_events();
    assert!(evs.iter().any(|e| e.kind == 0), "开门后应立即补发首块");
    apx_free(h);
}

#[test]
fn gate_overflow_drops_oldest_and_reports() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":1000}"#);
    assert_eq!(apx_set_emit_gate(h, 0), 0);
    take_events();
    // 2 秒音频 > 1 秒缓冲（1000ms/128ms ≈ 7 块），必溢出
    let pcm = stereo_tone(2.0, 1200);
    assert_eq!(feed(h, &pcm), 0);
    let evs = take_events();
    let ov: Vec<_> = evs.iter().filter(|e| e.kind == 6).collect();
    assert!(!ov.is_empty(), "应产生 GATE_OVERFLOW");
    assert!(ov[0].dropped > 0, "溢出应累计 dropped_samples");
    apx_free(h);
}

#[test]
fn flush_emits_residual_and_completed() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000}"#);
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    take_events();
    // 0.30 秒：128ms 循环后余 44ms，必须有短残块
    let pcm = stereo_tone(0.30, 1200);
    assert_eq!(feed(h, &pcm), 0);
    assert_eq!(apx_flush_tail(h), 0);
    let evs = take_events();
    let blocks: Vec<_> = evs.iter().filter(|e| e.kind == 0).collect();
    assert!(blocks.iter().any(|b| b.len < 4096), "应输出不补零的短残块");
    assert!(evs.iter().any(|e| e.kind == 7), "必须发 FLUSH_COMPLETED");
    apx_free(h);
}

#[test]
fn flush_twice_is_idempotent_and_feed_after_flush_is_2003() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000}"#);
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    take_events();
    let pcm = stereo_tone(0.30, 1200);
    assert_eq!(feed(h, &pcm), 0);
    assert_eq!(apx_flush_tail(h), 0);
    let evs1 = take_events();
    let blocks1 = evs1.iter().filter(|e| e.kind == 0).count();

    // 第二次 flush：严格幂等，不产生任何事件（含 FLUSH_COMPLETED），否则宿主会收到两个任务边界
    assert_eq!(apx_flush_tail(h), 0);
    let evs2 = take_events();
    assert!(evs2.is_empty(), "重复 flush 必须完全 no-op，实际事件数={}", evs2.len());
    assert_eq!(blocks1, evs1.iter().filter(|e| e.kind == 0).count());

    // flush 后未 reset 直接 feed：2003
    assert_eq!(feed(h, &mono16(128, 1000)), 2003, "flush 后 feed 须 2003");

    // 关掉 host gate 才回到 Idle（is_idle 要求 gate 已关且缓冲为空）
    assert_eq!(apx_set_emit_gate(h, 0), 0);

    // 轻路径热更不重建 Pipeline，仍须保持 2003
    assert_eq!(apx_update_config(h, c"{\"log_level\":\"debug\"}".as_ptr()), 0);
    assert_eq!(feed(h, &mono16(128, 1000)), 2003, "轻路径后 feed 仍须 2003");

    // 触发 VAD/容量重建的配置也不能绕过 flush 边界
    assert_eq!(apx_update_config(h, c"{\"output_buffer_ms\":3001}".as_ptr()), 0);
    assert_eq!(feed(h, &mono16(128, 1000)), 2003, "重建后 feed 仍须 2003，除非 reset");

    // 冷配置 apx_configure 走重建分支，同样不得清除 flush 边界
    assert_eq!(apx_configure(h, c"{\"output_buffer_ms\":3002}".as_ptr()), 0);
    assert_eq!(feed(h, &mono16(128, 1000)), 2003, "configure 重建后 feed 仍须 2003，除非 reset");

    // reset 后可正常开始新会话
    assert_eq!(apx_reset(h), 0);
    assert_eq!(feed(h, &mono16(2048, 1000)), 0);
    apx_free(h);
}

#[test]
fn flush_clears_pre_roll_and_returns_to_idle() {
    let _g = serial();
    // 门控模式才会积累 hist/pre-roll
    let h = make_handle(r#"{"vad_gate_audio":true,"output_buffer_ms":3000}"#);
    take_events();
    let pcm = stereo_tone(0.30, 1200);
    assert_eq!(feed(h, &pcm), 0);
    assert_eq!(apx_flush_tail(h), 0);
    take_events();
    // flush 后 hist 已清，update_config 的 Idle 门禁应放行（未 reset 也能改非 VAD 字段）
    let rc = apx_update_config(h, c"{\"log_level\":\"debug\"}".as_ptr());
    assert_eq!(rc, APX_OK, "flush 后应回到 Idle，实际 rc={rc}");
    apx_free(h);
}

#[test]
fn config_rebuild_keeps_callback_timeline_and_stats() {
    let _g = serial();
    // 2.0.3 契约：配置重建（apx_configure / apx_update_config 的全量重建分支）
    // 不等于 apx_reset()——回调注册保留、begin_sample 不回退、统计不清零。
    let h = make_handle(r#"{"output_buffer_ms":3000,"in_sample_rate":16000,"in_channels":1}"#);
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    take_events();
    // 16k 单声道、整块喂入（2048 样本/块），才能让 block_acc 归零回到 Idle
    assert_eq!(feed(h, &mono16(16_384, 1200)), 0);
    let evs = take_events();
    let last_end = evs
        .iter()
        .filter(|e| e.kind == 0)
        .map(|e| e.begin + (e.len as u64) / 2)
        .max()
        .expect("至少一个音频块");
    assert!(last_end > 0);

    let read_stats = |h: *mut c_void| {
        let mut s = ApxStats {
            struct_size: std::mem::size_of::<ApxStats>() as u32,
            ..Default::default()
        };
        assert_eq!(apx_get_stats(h, &mut s), 0);
        s
    };
    let before = read_stats(h);
    assert!(before.input_samples > 0);

    // 关掉 host gate 才回到 Idle（is_idle 要求 gate 已关且缓冲为空），否则热更 2003
    assert_eq!(apx_set_emit_gate(h, 0), 0);

    // output_buffer_ms 在 same_vad_setup 内 → 走全量重建（新 Pipeline::new）
    assert_eq!(apx_update_config(h, c"{\"output_buffer_ms\":3001}".as_ptr()), 0);
    let after_rebuild = read_stats(h);
    assert_eq!(
        after_rebuild.input_samples, before.input_samples,
        "重建不得静默清零统计；唯一清零途径是 apx_reset()"
    );
    assert_eq!(after_rebuild.output_blocks, before.output_blocks);

    // 回调仍挂在句柄上：重建后继续喂音频必须照常出事件
    take_events();
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    assert_eq!(feed(h, &mono16(4_096, 1200)), 0);
    let evs2 = take_events();
    assert!(!evs2.is_empty(), "配置重建后回调必须保留");
    let first_begin = evs2.iter().filter(|e| e.kind == 0).map(|e| e.begin).min().unwrap();
    assert!(
        first_begin >= last_end,
        "重建后 begin_sample 必须继续单调递增，不得回退到 0（last_end={last_end}, first_begin={first_begin}）"
    );
    let mid_end = evs2.iter().filter(|e| e.kind == 0).map(|e| e.begin + (e.len as u64) / 2).max().unwrap();
    let mid_stats = read_stats(h);

    // apx_configure 冷配置重建走同一分支
    assert_eq!(apx_set_emit_gate(h, 0), 0);
    assert_eq!(apx_configure(h, c"{\"output_buffer_ms\":3002,\"in_sample_rate\":16000,\"in_channels\":1}".as_ptr()), 0);
    assert_eq!(
        read_stats(h).input_samples,
        mid_stats.input_samples,
        "configure 重建同样不得清零统计"
    );
    take_events();
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    assert_eq!(feed(h, &mono16(4_096, 1200)), 0);
    let evs3 = take_events();
    let first3 = evs3.iter().filter(|e| e.kind == 0).map(|e| e.begin).min().unwrap();
    assert!(first3 >= mid_end, "configure 重建后时间轴同样不得回退");

    // reset 才是清零与重新计时
    assert_eq!(apx_reset(h), 0);
    assert_eq!(read_stats(h).input_samples, 0, "apx_reset 必须清零统计");
    apx_free(h);
}

#[test]
fn reset_clears_position_and_counters() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000}"#);
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    feed(h, &stereo_tone(0.4, 1200));
    let mut s = ApxStats {
        struct_size: std::mem::size_of::<ApxStats>() as u32,
        ..Default::default()
    };
    assert_eq!(apx_get_stats(h, &mut s), 0);
    assert!(s.output_blocks > 0);
    assert_eq!(apx_reset(h), 0);
    let mut s2 = ApxStats {
        struct_size: std::mem::size_of::<ApxStats>() as u32,
        ..Default::default()
    };
    assert_eq!(apx_get_stats(h, &mut s2), 0);
    assert_eq!(s2.output_blocks, 0);
    assert_eq!(s2.input_samples, 0);

    // reset 之后句柄必须回到 Idle，否则紧接着的热更会被误判成 2003
    let json = std::ffi::CString::new(r#"{"min_speech_ms":128}"#).unwrap();
    assert_eq!(apx_update_config(h, json.as_ptr()), 0, "reset 后应可热更");
    apx_free(h);
}

#[test]
fn update_config_rejected_while_not_idle() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000}"#);
    assert_eq!(apx_set_emit_gate(h, 0), 0);
    feed(h, &stereo_tone(0.3, 1200));
    let json = std::ffi::CString::new(r#"{"min_speech_ms":128}"#).unwrap();
    assert_eq!(apx_update_config(h, json.as_ptr()), 2003, "非 Idle 必须拒绝热更");
    apx_free(h);
}

#[test]
fn invalid_frame_tier_rejected() {
    let _g = serial();
    let h = new_handle_for_test(Config::default()).expect("h");
    let json = std::ffi::CString::new(r#"{"audio_frame_ms":120}"#).unwrap();
    assert_eq!(apx_configure(h, json.as_ptr()), 2002);
    apx_free(h);
}

#[test]
fn odd_byte_pcm_rejected() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000}"#);
    let odd = [0u8; 3];
    assert_eq!(apx_feed_pcm(h, odd.as_ptr(), odd.len()), 2004);
    apx_free(h);
}

#[test]
fn check_event_counter_smoke() {
    let _g = serial();
    // 确保静态计数不会跨测试泄漏
    CHECK_TOTAL.store(0, Ordering::SeqCst);
}

#[test]
fn auto_degrades_instead_of_failing_when_adapter_missing() {
    let _g = serial();
    use audio_preprocessor::pipeline::{EvKind, OutEvent, Pipeline};
    use audio_preprocessor::vad::probe::Probe;

    // 探针明确报告"没有 ORT"时，auto 必须降级到 Energy，而不是返回 NULL。
    let mut pipe = Pipeline::new(
        Config::default(),
        Probe {
            onnxruntime_available: false,
            webrtc_available: false,
            ..Default::default()
        },
    )
    .expect("auto 必须降级而非构造失败");
    assert_eq!(pipe.backend, Backend::Energy);

    let mut kinds: Vec<u32> = Vec::new();
    {
        let mut sink = |ev: &OutEvent<'_>| kinds.push(ev.kind as u32);
        pipe.feed_pcm(&stereo_tone(0.3, 1200), &mut sink).unwrap();
    }
    assert_eq!(kinds.first().copied(), Some(EvKind::BackendFallback as u32));
    assert_eq!(pipe.stats.backend_switches, 1);
}

#[test]
fn route_b_rejects_backend_tier_mismatch() {
    let _g = serial();
    let h = new_handle_for_test(Config::default()).expect("h");
    for json in [
        r#"{"vad_backend":"silero_v6","audio_frame_ms":100}"#,
        r#"{"vad_backend":"webrtc","audio_frame_ms":128}"#,
        r#"{"audio_frame_ms":160}"#,
    ] {
        let c = std::ffi::CString::new(json).unwrap();
        assert_eq!(apx_configure(h, c.as_ptr()), 2002, "{json} 必须被拒绝");
    }
    // 配对合法只代表配置通过；Silero 适配层是否可用取决于本机 ORT/模型：
    // 已接线返回 0，未接线/版本不兼容返回 2005。
    let c = std::ffi::CString::new(r#"{"vad_backend":"silero_v6","audio_frame_ms":128}"#).unwrap();
    let rc = apx_configure(h, c.as_ptr());
    assert!(rc == 0 || rc == 2005, "silero_v6+128 应返回 0 或 2005，实际 {rc}");
    // auto + 显式档位 = "在能产出该档位的后端里选"：本机有 libfvad 时落 WebRTC（0），
    // 否则 100ms 无候选 → 2002。apx_configure 用的是运行期真实探针。
    let webrtc_ok = audio_preprocessor::vad::probe::probe().webrtc_available;
    let c = std::ffi::CString::new(r#"{"vad_backend":"auto","audio_frame_ms":100}"#).unwrap();
    let rc = apx_configure(h, c.as_ptr());
    if webrtc_ok {
        assert_eq!(rc, 0, "有 libfvad 时 auto + 100ms 应落 WebRTC");
    } else {
        assert_eq!(rc, 2002, "无 libfvad 时 auto + 100ms 无后端可配对");
    }
    let c = std::ffi::CString::new(r#"{"vad_backend":"auto","audio_frame_ms":128}"#).unwrap();
    assert_eq!(apx_configure(h, c.as_ptr()), 0, "auto + 128ms 可落 Energy");
    apx_free(h);
}

#[test]
fn block_length_is_exact_for_declared_frame_ms() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000,"audio_frame_ms":128}"#);
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    take_events();
    feed(h, &stereo_tone(1.0, 1200));
    let evs = take_events();
    for b in evs.iter().filter(|e| e.kind == 0) {
        assert_eq!(b.len, 2048 * 2, "128 ms 块必须是 4096 字节");
        assert_eq!(b.frame_ms, 128);
    }
    apx_free(h);
}

#[test]
fn flush_residual_excludes_padding() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000,"audio_frame_ms":128,"in_sample_rate":16000,"in_channels":1}"#);
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    take_events();
    // 16k 单声道：4800 样本 = 9 帧(4608) + 192；残块 = 512(未满块) + 192 = 704 样本
    feed(h, &mono16(4800, 1200));
    assert_eq!(apx_flush_tail(h), 0);
    let evs = take_events();
    let last = evs.iter().rev().find(|e| e.kind == 0).expect("残块");
    assert_eq!(last.len, 704 * 2, "补零不得进入输出（否则会多出 640 字节）");
    apx_free(h);
}

#[test]
fn flush_drains_gate_buffer() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000}"#);
    assert_eq!(apx_set_emit_gate(h, 0), 0);
    take_events();
    feed(h, &stereo_tone(0.5, 1200));
    take_events();
    // gate 关闭时全部压在缓冲里；flush 必须把它们都交付，再发 FLUSH_COMPLETED
    assert_eq!(apx_flush_tail(h), 0);
    let evs = take_events();
    let blocks: Vec<_> = evs.iter().filter(|e| e.kind == 0).collect();
    assert!(!blocks.is_empty(), "flush 必须排空门控缓冲");
    let flush_idx = evs.iter().position(|e| e.kind == 7).expect("FLUSH_COMPLETED");
    let last_block_idx = evs.iter().rposition(|e| e.kind == 0).unwrap();
    assert!(last_block_idx < flush_idx, "块必须在 FLUSH_COMPLETED 之前交付");
    apx_free(h);
}

#[test]
fn gated_pre_roll_respects_gate() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000,"vad_gate_audio":true,"pre_roll_ms":192}"#);
    assert_eq!(apx_set_emit_gate(h, 0), 0);
    take_events();
    feed(h, &stereo_tone(0.6, 1600));
    let evs = take_events();
    assert!(evs.iter().any(|e| e.kind == 1), "应检测到 SpeechStart");
    assert!(evs.iter().all(|e| e.kind != 0), "gate=0 时 pre-roll 也不得直发");

    assert_eq!(apx_set_emit_gate(h, 1), 0);
    let evs = take_events();
    assert!(evs.iter().any(|e| e.kind == 0), "开门后应补发");
    apx_free(h);
}

#[test]
fn oversized_struct_size_is_accepted() {
    let _g = serial();
    let h = new_handle_for_test(Config::default()).expect("h");
    // 宿主头文件比库新（声明更大）应视为前向兼容，而不是 ABI 错误
    #[repr(C)]
    struct Big {
        struct_size: u32,
        pad: [u8; 200],
    }
    let mut big = Big {
        struct_size: (4 + 200) as u32,
        pad: [0xAB; 200],
    };
    assert_eq!(apx_get_stats(h, &mut big as *mut Big as *mut ApxStats), 0);
    assert_eq!(big.struct_size, 204, "回写调用方声明的 struct_size");
    // 库 sizeof(ApxStats)=96，前缀之内允许覆盖；越过 96 字节的尾部必须保持原值
    assert_eq!(big.pad[190], 0xAB, "尾部不得被库覆盖");
    apx_free(h);
}

#[test]
fn configure_rejected_when_not_idle() {
    let _g = serial();
    let h = make_handle(r#"{"output_buffer_ms":3000}"#);
    assert_eq!(apx_set_emit_gate(h, 0), 0);
    feed(h, &stereo_tone(0.3, 1200));
    let c = std::ffi::CString::new(r#"{"min_speech_ms":112}"#).unwrap();
    assert_eq!(apx_configure(h, c.as_ptr()), 2003, "非 Idle 时 configure 必须拒绝");
    apx_free(h);
}

/// WebRTC 走 dlopen；本机没有 libfvad 时跳过，有则验证 Route B 的 100 ms / 320 样本。
#[test]
fn webrtc_route_b_produces_100ms_blocks() {
    let _g = serial();
    use audio_preprocessor::pipeline::{EvKind, OutEvent, Pipeline};
    use audio_preprocessor::vad::probe::{self, Probe};

    if !probe::probe().webrtc_available {
        eprintln!("skip: libfvad 不可用");
        return;
    }
    let cfg = Config::from_json(
        r#"{"vad_backend":"webrtc","audio_frame_ms":100,"in_sample_rate":16000,"in_channels":1}"#,
    )
    .unwrap();
    let mut pipe = Pipeline::new(
        cfg,
        Probe {
            onnxruntime_available: false,
            webrtc_available: true,
            ..Default::default()
        },
    )
    .expect("webrtc pipeline");
    assert_eq!(pipe.backend, Backend::Webrtc);
    assert_eq!(pipe.frame_ms, 100);
    assert_eq!(pipe.vad_samples(), 320);

    let mut blocks: Vec<usize> = Vec::new();
    {
        let mut sink = |ev: &OutEvent<'_>| {
            if ev.kind == EvKind::Block {
                blocks.push(ev.pcm.map(|p| p.len()).unwrap_or(0));
            }
        };
        pipe.set_gate_and_pump(true, &mut sink);
        pipe.feed_pcm(&mono16(16_000, 800), &mut sink).unwrap();
        pipe.flush_tail(&mut sink).unwrap();
    }
    assert!(
        blocks.contains(&3200),
        "100 ms 块必须是 1600 样本 / 3200 字节，实际 {:?}",
        blocks
    );
}

#[test]
fn build_info_capabilities_are_consistent_with_dependencies() {
    let _g = serial();
    let mut bi: ApxBuildInfo = unsafe { std::mem::zeroed() };
    bi.struct_size = std::mem::size_of::<ApxBuildInfo>() as u32;
    assert_eq!(apx_get_build_info(&mut bi), 0);
    // ready 不得突破运行期可用性：没装 ORT 就不能宣称 Silero 可跑
    assert!(
        bi.silero_adapter_ready <= bi.onnxruntime_available,
        "silero ready({}) > ort available({})",
        bi.silero_adapter_ready,
        bi.onnxruntime_available
    );
    assert_eq!(
        bi.webrtc_adapter_ready, bi.webrtc_available,
        "webrtc ready 必须等于运行期可用性"
    );
    // 未真正加载模型时必须是 none，而不是冒充 embedded
    if bi.silero_adapter_ready == 0 {
        let src = unsafe { std::ffi::CStr::from_ptr(bi.silero_model_source) };
        assert_eq!(src.to_str().unwrap(), "none");
        let sha = unsafe { std::ffi::CStr::from_ptr(bi.silero_model_sha256) };
        assert!(sha.to_str().unwrap().is_empty());
    }
}

#[test]
fn light_config_fields_do_not_force_vad_rebuild() {
    let a = Config::from_json(r#"{"log_level":"info","rms_emit_ms":32,"infer_budget_ms":3}"#).unwrap();
    let b = Config::from_json(r#"{"log_level":"debug","rms_emit_ms":16,"infer_budget_ms":5}"#).unwrap();
    assert!(a.same_vad_setup(&b), "日志/统计周期/预算变更不应触发 VAD 重建");

    let c = Config::from_json(r#"{"silero_threshold":0.5}"#).unwrap();
    let d = Config::from_json(r#"{"silero_threshold":0.7}"#).unwrap();
    assert!(!c.same_vad_setup(&d), "VAD 阈值变更必须重建（否则新阈值不生效）");

    let e = Config::from_json(r#"{"audio_frame_ms":128}"#).unwrap();
    let f = Config::from_json(r#"{"audio_frame_ms":100}"#).unwrap();
    assert!(!e.same_vad_setup(&f), "档位变更必须重建");
}

// ---------------------------------------------------------------------------
// 2.0.4 / V-09：silence_hold_ms 与 speech_pad_ms 是否重复（API 级核实）
//
// 结论：`silence_hold_ms`（"连续 N 块静音才停上传"）没有独立语义，它就是
// `speech_pad_ms` 在门控模式下的行为——pad 越大，尾随静音上传得越多。
// 直通模式（vad_gate_audio=false）下 SDK 根本不截断，pad 无差别。
// 因此 2.0.4 不新增该字段，并在配置层明确拒绝该键。
// ---------------------------------------------------------------------------

#[test]
fn silence_hold_is_covered_by_speech_pad_on_the_api() {
    let _g = serial();
    // 1) 该键已经不存在：配置层明确拒绝，且错误信息指向 speech_pad_ms
    let err = Config::from_json(r#"{"speech_pad_ms":96,"silence_hold_ms":500}"#)
        .expect_err("silence_hold_ms 必须被拒绝");
    let msg = format!("{err}");
    assert!(msg.contains("silence_hold_ms"), "错误信息应点名该键：{msg}");
    assert!(msg.contains("speech_pad_ms"), "错误信息应指向替代项：{msg}");

    // 2) 直通模式（默认 vad_gate_audio=false）：pad 96 与 300 交付完全相同，
    //    SDK 不依据 VAD 截断任何音频 —— hold 语义没有可作用的空间
    let voiced = 20_480usize; // 10 块 × 128 ms
    let silent = 24_576usize; // 12 块
    let total = (voiced + silent) as u64;

    let h = make_handle(r#"{"in_sample_rate":16000,"in_channels":1,"speech_pad_ms":96}"#);
    assert_eq!(apx_set_emit_gate(h, 1), 0);
    take_events();
    let mut pcm = mono16(voiced, 8000);
    pcm.extend_from_slice(&mono16(silent, 1));
    assert_eq!(feed(h, &pcm), 0);
    let evs = take_events();
    let delivered: u64 = evs
        .iter()
        .filter(|e| e.kind == 0)
        .map(|b| (b.len / 2) as u64)
        .sum();
    assert_eq!(delivered, total, "直通模式必须全量交付，与 pad 无关");
    apx_free(h);

    // 3) 门控模式：交付量随 pad 单调增长，SPEECH_END 的 end 恒为语音末帧
    let mut prev = 0u64;
    for pad in [96u32, 300, 1000] {
        let h = make_handle(&format!(
            r#"{{"in_sample_rate":16000,"in_channels":1,"speech_pad_ms":{pad},"vad_gate_audio":true}}"#
        ));
        assert_eq!(apx_set_emit_gate(h, 1), 0);
        take_events();
        let mut pcm = mono16(voiced, 8000);
        pcm.extend_from_slice(&mono16(silent, 1));
        assert_eq!(feed(h, &pcm), 0);
        let evs = take_events();
        let d: u64 = evs
            .iter()
            .filter(|e| e.kind == 0)
            .map(|b| (b.len / 2) as u64)
            .sum();
        let end_ev: Vec<_> = evs.iter().filter(|e| e.kind == 2).collect();
        assert_eq!(end_ev.len(), 1, "pad={pad} 应恰好闭合一段");
        assert_eq!(
            end_ev[0].end, voiced as u64,
            "pad={pad}: SPEECH_END.end 必须是最后一个语音帧末尾，不能被 pad 撑大"
        );
        assert!(
            d > prev,
            "pad={pad} 的交付量应大于更小的 pad（prev={prev}, now={d}）——这正是 hold 语义"
        );
        assert!(
            d <= total,
            "交付量不得超过输入总量（pad={pad}: {d} vs {total}）"
        );
        prev = d;
        apx_free(h);
    }

    // 4) pad 上限（2000 ms）时也远达不到"无限 hold"，静音 12 块必然截断
    assert!(prev < total, "门控模式下尾部静音应被截断，而非全量上传");
}
