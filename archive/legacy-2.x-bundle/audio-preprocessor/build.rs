fn main() {
    let manifest = std::env::var("CARGO_MANIFEST_DIR").unwrap();
    let map = format!("{manifest}/apx.map");
    println!("cargo:rerun-if-changed={map}");
    println!("cargo:rustc-cdylib-link-arg=-Wl,--version-script={map}");
    println!("cargo:rustc-cdylib-link-arg=-Wl,-soname,libaudio_preprocessor.so.1");
    // libfvad 由运行期 dlopen 加载；让安装包内的同级 libfvad.so 无需 LD_LIBRARY_PATH。
    println!("cargo:rustc-cdylib-link-arg=-Wl,-rpath,$ORIGIN");
}
