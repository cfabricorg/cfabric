fn main() {
    println!("cargo:rerun-if-changed=src/lib.rs");
    println!("cargo:rustc-check-cfg=cfg(import_build)");
    println!("cargo:rustc-cfg=import_build");
    println!("cargo:rustc-env=IMPORT_BUILD_TAG=import-demo");
    println!("cargo:warning=import demo build script ran");
}
