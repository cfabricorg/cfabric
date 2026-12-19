fn main() {
    println!("cargo:rerun-if-changed=src/lib.rs");
    println!("cargo:rerun-if-env-changed=CFPKG_DEMO_REBUILD");
    println!("cargo:rustc-check-cfg=cfg(checksum_build_info)");
    println!("cargo:rustc-cfg=checksum_build_info");
    println!("cargo:rustc-env=CHECKSUM_BUILD_TAG=cfpkg-demo");
    println!("cargo:warning=checksum build script ran");
}
