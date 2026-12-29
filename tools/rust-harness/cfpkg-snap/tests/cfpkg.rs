use cf_harness_support::{assert_failure, assert_success, run_cfpkg, write_file};
use std::path::Path;

fn demo_package() -> tempfile::TempDir {
    let dir = tempfile::tempdir().unwrap();
    write_file(
        &dir.path().join("cfabric.toml"),
        r#"[package]
name = "harness_demo"
version = "0.1.0"
language = "rust"

[lib]
name = "harness_demo"
path = "src/lib.rs"

[[bin]]
name = "harness_demo"
path = "src/main.rs"

[features]
default = ["extra"]
extra = []
"#,
    );
    write_file(
        &dir.path().join("src/lib.rs"),
        r#"pub fn add(a: i32, b: i32) -> i32 { a + b }

#[test]
fn adds() {
    assert_eq!(add(2, 3), 5);
}
"#,
    );
    write_file(
        &dir.path().join("src/main.rs"),
        r#"fn main() {
    print!("{}", 2 + 3);
}
"#,
    );
    dir
}

fn snapshot(name: &str, value: &str) {
    let settings = insta::Settings::clone_current();
    insta::with_settings!({ snapshot_path => "../tests/snapshots" }, {
        let _guard = settings.bind_to_scope();
        insta::assert_snapshot!(name.to_string(), value);
    });
}

fn render(result: &cf_harness_support::RunResult) -> String {
    format!(
        "status: {:?}\n--- stdout ---\n{}--- stderr ---\n{}",
        result.status, result.stdout, result.stderr
    )
}

#[test]
fn run_and_test_output_is_stable() {
    let dir = demo_package();
    let run = run_cfpkg(dir.path(), &["run"], &[]);
    assert_success(&run, "cfpkg run");
    snapshot("cfpkg_run", &render(&run));

    let test = run_cfpkg(dir.path(), &["test"], &[]);
    assert_success(&test, "cfpkg test");
    snapshot("cfpkg_test", &render(&test));
}

#[test]
fn metadata_and_tree_are_stable() {
    let dir = demo_package();
    let metadata = run_cfpkg(dir.path(), &["metadata"], &[]);
    assert_success(&metadata, "cfpkg metadata");
    snapshot("cfpkg_metadata", &metadata.stdout);

    let tree = run_cfpkg(dir.path(), &["tree"], &[]);
    assert_success(&tree, "cfpkg tree");
    snapshot("cfpkg_tree", &render(&tree));
}

#[test]
fn diagnostics_are_stable() {
    let dir = demo_package();
    let unknown = run_cfpkg(dir.path(), &["check", "--features", "nope"], &[]);
    assert_failure(&unknown, "cfpkg check --features nope");
    snapshot("cfpkg_unknown_feature", &render(&unknown));

    let bad = tempfile::tempdir().unwrap();
    write_file(
        &bad.path().join("cfabric.toml"),
        "[package]\nname = \"bad name\"\nversion = \"0.1.0\"\nlanguage = \"rust\"\n",
    );
    let err = run_cfpkg(bad.path(), &["check"], &[]);
    assert_failure(&err, "cfpkg check invalid package name");
    snapshot("cfpkg_invalid_name", &render(&err));
}

#[test]
fn cargo_import_output_is_stable() {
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
    snapshot("cfpkg_import_cargo", &render(&import));

    let manifest = Path::new(dir.path()).join("cfpkg.toml");
    assert!(manifest.is_file(), "import cargo should write cfpkg.toml");
}
