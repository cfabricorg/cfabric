use cf_harness_support::{assert_success, run_cfpkg, write_file};
use serde_json::Value;
use std::path::Path;
use std::process::Command;

fn run_cargo(dir: &Path, args: &[&str]) -> cf_harness_support::RunResult {
    let cargo = std::env::var_os("CARGO").unwrap_or_else(|| "cargo".into());
    let out = Command::new(cargo)
        .current_dir(dir)
        .args(args)
        .env("CARGO_TARGET_DIR", dir.join("cargo-target"))
        .output()
        .expect("run cargo oracle");
    cf_harness_support::RunResult {
        status: out.status.code(),
        success: out.status.success(),
        stdout: String::from_utf8_lossy(&out.stdout).into_owned(),
        stderr: String::from_utf8_lossy(&out.stderr).into_owned(),
    }
}

fn write_cargo_and_cfpkg(dir: &Path, features: &str, source: &str) {
    write_file(
        &dir.join("Cargo.toml"),
        &format!(
            "[package]\nname = \"oracle_demo\"\nversion = \"0.1.0\"\nedition = \"2021\"\n\
             \n[features]\n{features}"
        ),
    );
    write_file(
        &dir.join("cfabric.toml"),
        &format!(
            "[package]\nname = \"oracle_demo\"\nversion = \"0.1.0\"\nlanguage = \"rust\"\nkind = \"bin\"\n\
             \n[[bin]]\nname = \"oracle_demo\"\npath = \"src/main.rs\"\n\
             \n[features]\n{features}"
        ),
    );
    write_file(&dir.join("src/main.rs"), source);
}

#[test]
fn feature_build_output_matches_cargo() {
    let dir = tempfile::tempdir().unwrap();
    write_cargo_and_cfpkg(
        dir.path(),
        "default = []\nextra = []\n",
        r#"#[cfg(feature = "extra")]
fn value() -> i32 { 42 }
#[cfg(not(feature = "extra"))]
fn value() -> i32 { 7 }
fn main() { println!("{}", value()); }
"#,
    );
    for args in [vec![], vec!["--features", "extra"]] {
        let mut cargs = vec!["run", "--quiet"];
        cargs.extend(args.iter().copied());
        let cargo = run_cargo(dir.path(), &cargs);
        assert_success(&cargo, "cargo run");

        let mut fargs = vec!["run"];
        fargs.extend(args.iter().copied());
        let cfpkg = run_cfpkg(dir.path(), &fargs, &[]);
        assert_success(&cfpkg, "cfpkg run");
        assert_eq!(
            cfpkg.stdout, cargo.stdout,
            "cfpkg/cargo output differs for args {args:?}"
        );
    }
}

#[test]
fn metadata_agrees_on_package_identity_and_features() {
    let dir = tempfile::tempdir().unwrap();
    write_cargo_and_cfpkg(
        dir.path(),
        "default = [\"a\"]\na = []\nb = [\"a\"]\n",
        "fn main() {}\n",
    );
    let cargo = run_cargo(
        dir.path(),
        &["metadata", "--no-deps", "--format-version", "1"],
    );
    assert_success(&cargo, "cargo metadata");
    let cargo_json: Value = serde_json::from_str(&cargo.stdout).unwrap();

    let cfpkg = run_cfpkg(dir.path(), &["metadata"], &[]);
    assert_success(&cfpkg, "cfpkg metadata");
    let cfpkg_json: Value = serde_json::from_str(&cfpkg.stdout).unwrap();

    let cargo_pkg = cargo_json["packages"]
        .as_array()
        .unwrap()
        .iter()
        .find(|p| p["name"] == "oracle_demo")
        .expect("cargo package");
    let cfpkg_pkg = cfpkg_json["packages"]
        .as_array()
        .unwrap()
        .iter()
        .find(|p| p["name"] == "oracle_demo")
        .expect("cfpkg package");
    assert_eq!(cfpkg_pkg["version"], cargo_pkg["version"]);

    let mut cargo_features: Vec<_> = cargo_pkg["features"]
        .as_object()
        .unwrap()
        .keys()
        .cloned()
        .collect();
    let mut cfpkg_features: Vec<_> = cfpkg_pkg["features"]
        .as_object()
        .or_else(|| cfpkg_pkg.as_object())
        .map(|o| {
            o.keys()
                .filter(|k| k.as_str() != "name" && k.as_str() != "version")
                .cloned()
                .collect()
        })
        .unwrap_or_default();
    cargo_features.sort();
    cfpkg_features.sort();
    assert!(
        cargo_features.iter().all(|f| cfpkg_features.contains(f)),
        "cfpkg metadata missing Cargo features: cargo={cargo_features:?} cfpkg={cfpkg_features:?}"
    );
}

#[test]
fn test_results_match_cargo() {
    let dir = tempfile::tempdir().unwrap();
    write_file(
        &dir.path().join("Cargo.toml"),
        "[package]\nname = \"oracle_tests\"\nversion = \"0.1.0\"\nedition = \"2021\"\n",
    );
    write_file(
        &dir.path().join("cfabric.toml"),
        "[package]\nname = \"oracle_tests\"\nversion = \"0.1.0\"\nlanguage = \"rust\"\nkind = \"lib\"\n",
    );
    write_file(
        &dir.path().join("src/lib.rs"),
        r#"pub fn add(a: i32, b: i32) -> i32 { a + b }
#[test]
fn adds() { assert_eq!(add(2, 3), 5); }
#[test]
#[should_panic]
fn panics() { panic!("expected"); }
"#,
    );
    let cargo = run_cargo(dir.path(), &["test", "--quiet"]);
    assert_success(&cargo, "cargo test");
    let cfpkg = run_cfpkg(dir.path(), &["test"], &[]);
    assert_success(&cfpkg, "cfpkg test");
    assert!(cfpkg.stdout.contains("2 passed; 0 failed"), "{}", cfpkg.stdout);
    assert!(cargo.stdout.contains("2 passed"), "{}", cargo.stdout);
}
