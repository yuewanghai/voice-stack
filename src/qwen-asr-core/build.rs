//! 链接期收口：Linux ELF 下通过 version script 限定导出符号，并设置 soname。
//! 同时把 vendored soxr 与适配垫片编译进 cdylib（不链接系统 libsoxr，不用 cmake）。
//!
//! soxr 源文件清单与上游 CMakeLists 的
//! WITH_CR32 / WITH_CR32S / WITH_CR64 / WITH_CR64S / WITH_VR32 / WITH_PFFFT 组合一致，
//! 与 `WITH_LSR_BINDINGS=OFF` 的静态构建产物逐项对应。

fn compile_soxr() {
    let root = std::path::PathBuf::from("third_party/soxr");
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
        "cr64s.c",
        "pffft64s.c",
        "util64s.c",
    ];

    // soxr 的 64 位 SIMD 分支（pffft64s / cr64s / util64s）在 PFFFT_DOUBLE 下
    // 无条件 include pffft-avx.h，必须用 -mavx 编译；其余文件用默认 x86-64 + SSE2。
    // 上游 CMake 也是这样按文件分组的（SIMD32_C_FLAGS / SIMD64_C_FLAGS）。
    let avx_sources = ["cr64s.c", "pffft64s.c", "util64s.c"];
    let plain: Vec<&str> = sources
        .iter()
        .copied()
        .filter(|f| !avx_sources.contains(f))
        .collect();

    cc::Build::new()
        .include(&src)
        .include(root.join("shim"))
        .flag_if_supported("-O3")
        .flag_if_supported("-std=c99")
        .flag_if_supported("-fno-strict-aliasing")
        .flag_if_supported("-msse2")
        .define("SOXR_LIB", None)
        .warnings(false)
        .files(plain.iter().map(|f| src.join(f)))
        .file(root.join("shim/soxr_shim.c"))
        .compile("soxr_core");

    cc::Build::new()
        .include(&src)
        .flag_if_supported("-O3")
        .flag_if_supported("-std=c99")
        .flag_if_supported("-fno-strict-aliasing")
        .flag_if_supported("-mavx")
        .define("SOXR_LIB", None)
        .warnings(false)
        .files(avx_sources.iter().map(|f| src.join(f)))
        .compile("soxr_avx");

    println!("cargo:rerun-if-changed={}", src.display());
    println!(
        "cargo:rerun-if-changed={}",
        root.join("shim/soxr_shim.c").display()
    );
}

fn main() {
    compile_soxr();

    let target = std::env::var("TARGET").unwrap_or_default();
    if target.contains("linux") {
        println!("cargo:rustc-link-arg=-Wl,--version-script=version-script.map");
        // soname 跟 ABI 主版本走：3.0.6 是 .so.3，4.0（abi-v4 feature）是 .so.4。
        // 两个 ABI 不能共用一个 soname，否则宿主加载到哪个版本全凭搜索路径顺序。
        let soname = if std::env::var_os("CARGO_FEATURE_ABI_V4").is_some() {
            "libqwen_asr.so.4"
        } else {
            "libqwen_asr.so.3"
        };
        println!("cargo:rustc-link-arg=-Wl,-soname,{soname}");
    }
    println!("cargo:rerun-if-changed=version-script.map");
}
