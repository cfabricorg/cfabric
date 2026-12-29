use cf_harness_support::{assert_success, normalize, run_cfpkg, write_file};
use goldenfile::Mint;
use std::io::Write;
use std::path::Path;

#[test]
fn cargo_import_writes_expected_manifest() {
    let dir = tempfile::tempdir().unwrap();
    write_file(
        &dir.path().join("Cargo.toml"),
        r#"[package]
name = "imported_demo"
version = "0.2.0"
edition = "2021"

[lib]
name = "imported_demo"
path = "src/lib.rs"

[dependencies]
"#,
    );
    write_file(
        &dir.path().join("src/lib.rs"),
        "pub fn answer() -> i32 { 42 }\n",
    );
    let import = run_cfpkg(dir.path(), &["import", "cargo"], &[]);
    assert_success(&import, "cfpkg import cargo");

    let generated = std::fs::read_to_string(dir.path().join("cfpkg.toml"))
        .expect("cfpkg import cargo should write cfpkg.toml");
    let generated = normalize(&generated, dir.path());

    let golden_dir = Path::new(env!("CARGO_MANIFEST_DIR")).join("tests/goldenfiles");
    let mut mint = Mint::new(&golden_dir);
    let mut golden = mint
        .new_goldenfile("imported_cargo_manifest.toml")
        .expect("open golden file");
    golden.write_all(generated.as_bytes()).unwrap();
}
