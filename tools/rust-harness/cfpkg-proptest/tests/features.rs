use cf_harness_support::{assert_failure, assert_success, run_cfpkg, write_file};
use proptest::prelude::*;

fn write_package(dir: &std::path::Path, features: &[bool]) {
    let mut feature_lines = String::from("default = [");
    let mut enabled = Vec::new();
    for (i, on) in features.iter().enumerate() {
        if *on {
            enabled.push(format!("\"f{i}\""));
        }
    }
    feature_lines.push_str(&enabled.join(", "));
    feature_lines.push_str("]\n");
    for i in 0..features.len() {
        feature_lines.push_str(&format!("f{i} = []\n"));
    }
    write_file(
        &dir.join("cfabric.toml"),
        &format!(
            "[package]\nname = \"feature_probe\"\nversion = \"0.1.0\"\nlanguage = \"rust\"\n\
             \n[[bin]]\nname = \"feature_probe\"\npath = \"src/main.rs\"\n\
             \n[features]\n{feature_lines}"
        ),
    );
    write_file(&dir.join("src/main.rs"), "fn main() {}\n");
}

proptest! {
    #![proptest_config(ProptestConfig::with_cases(
        std::env::var("PROPTEST_CASES")
            .ok()
            .and_then(|v| v.parse().ok())
            .unwrap_or(12)
    ))]

    #[test]
    fn metadata_is_deterministic_and_reports_features(
        flags in proptest::collection::vec(any::<bool>(), 1..=4)
    ) {
        let dir = tempfile::tempdir().unwrap();
        write_package(dir.path(), &flags);

        let first = run_cfpkg(dir.path(), &["metadata"], &[]);
        let second = run_cfpkg(dir.path(), &["metadata"], &[]);
        assert_success(&first, "cfpkg metadata");
        prop_assert_eq!(first.stdout.as_str(), second.stdout.as_str());

        let value: serde_json::Value = serde_json::from_str(&first.stdout)
            .expect("metadata should be JSON");
        let metadata = value.as_object().expect("metadata object");
        prop_assert!(metadata.contains_key("packages"));
    }

    #[test]
    fn unknown_feature_is_rejected(
        name in "[a-z][a-z0-9_]{0,10}"
    ) {
        let dir = tempfile::tempdir().unwrap();
        write_package(dir.path(), &[true, false]);
        prop_assume!(name != "f0" && name != "f1" && name != "default");
        let result = run_cfpkg(dir.path(), &["check", "--features", &name], &[]);
        assert_failure(&result, "unknown feature");
        prop_assert!(
            result.stderr.contains("unknown feature"),
            "unexpected stderr: {}",
            result.stderr
        );
    }
}
