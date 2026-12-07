//! 构建期收口：
//! 1. 编译 vendored soxr（与 `qwen-asr-core/build.rs` 同一套参数，同一份源码）；
//! 2. 编译 PipeWire 垫片 `pw/pw_shim.c`，通过 pkg-config 取 include/link 参数；
//! 3. 设置 soname `libqwen_capture.so.1`。
//!
//! 不走 bindgen：目标机没有 libclang，且我们只需要极少数 C 结构体（`pw_stream_events`、
//! `spa_buffer`），让 C 垫片承担这些布局，Rust 侧只保留 8 个简单函数，比生成绑定稳定。

use std::path::PathBuf;

fn compile_soxr() {
    let root = PathBuf::from("../qwen-asr-core/third_party/soxr");
    if !root.exists() {
        panic!(
            "找不到 vendored soxr：{}（本 crate 必须与 qwen-asr-core 同仓）",
            root.display()
        );
    }
    let src = root.join("src");

    let sources = [
        "soxr.c",
        "data-io.c",
        "filter.c",
        "dbesi0.c",
        "fft4g64.c",
        "cr.c",
        "cr32.c",
        "fft4g32.c",
        "cr64.c",
        "vr32.c",
        "cr32s.c",
        "pffft32s.c",
        "util32s.c",
    ];
    let avx_sources = ["cr64s.c", "pffft64s.c", "util64s.c"];

    cc::Build::new()
        .include(&src)
        .include(root.join("shim"))
        .flag_if_supported("-O3")
        .flag_if_supported("-std=c99")
        .flag_if_supported("-fno-strict-aliasing")
        .flag_if_supported("-msse2")
        .define("SOXR_LIB", None)
        .warnings(false)
        .files(sources.iter().map(|f| src.join(f)))
        .file(root.join("shim/soxr_shim.c"))
        .compile("qcap_soxr");

    cc::Build::new()
        .include(&src)
        .flag_if_supported("-O3")
        .flag_if_supported("-std=c99")
        .flag_if_supported("-fno-strict-aliasing")
        .flag_if_supported("-mavx")
        .define("SOXR_LIB", None)
        .warnings(false)
        .files(avx_sources.iter().map(|f| src.join(f)))
        .compile("qcap_soxr_avx");

    println!("cargo:rerun-if-changed={}", src.display());
}

fn compile_pw_shim() {
    let mut build = cc::Build::new();
    build
        .file("pw/pw_shim.c")
        .flag_if_supported("-O2")
        .flag_if_supported("-std=c11")
        .warnings(true);

    // pkg-config 同时给出 include 与 -l 参数；找不到就明确失败，
    // 不要退化成"编过了但没链上"。
    match pkg_config::Config::new().probe("libpipewire-0.3") {
        Ok(lib) => {
            for p in &lib.include_paths {
                build.include(p);
            }
        }
        Err(e) => panic!(
            "找不到 libpipewire-0.3 的开发文件（{e}）。缺包时 `sudo apt install libpipewire-0.3-dev libspa-0.2-dev`"
        ),
    }
    build.compile("qcap_pw_shim");

    println!("cargo:rerun-if-changed=pw/pw_shim.c");
}

fn main() {
    compile_soxr();
    compile_pw_shim();

    let target = std::env::var("TARGET").unwrap_or_default();
    if target.contains("linux") {
        println!("cargo:rustc-link-arg=-Wl,-soname,libqwen_capture.so.1");
    }
}
