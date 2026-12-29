use cf_harness_support::{assert_failure, cases_dir, normalize, run_cfabric_path};
use std::fs;

#[test]
fn compile_fail_diagnostics_match_snapshots() {
    let dir = cases_dir().join("diagnostics");
    let mut entries: Vec<_> = fs::read_dir(&dir)
        .expect("diagnostics fixture directory")
        .map(|e| e.unwrap().path())
        .filter(|p| p.extension().and_then(|e| e.to_str()) == Some("rs"))
        .collect();
    entries.sort();

    for path in entries {
        let name = path.file_stem().unwrap().to_str().unwrap();
        let tmp = tempfile::tempdir().unwrap();
        let result = run_cfabric_path(&path, &[], &[], tmp.path());
        assert_failure(&result, name);
        assert!(
            !result.stderr.trim().is_empty(),
            "{name}: compile failure must explain itself on stderr"
        );
        let stderr = normalize(&result.stderr, tmp.path());
        let settings = insta::Settings::clone_current();
        insta::with_settings!({ snapshot_path => "../tests/snapshots" }, {
            let _guard = settings.bind_to_scope();
            insta::assert_snapshot!(name.to_string(), stderr);
        });
    }
}
