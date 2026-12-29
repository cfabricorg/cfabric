use cf_harness_support::{cases_dir, run_cfabric_path};
use expect_test::expect;

#[test]
fn small_program_ast_is_stable() {
    let tmp = tempfile::tempdir().unwrap();
    let path = cases_dir().join("ast_small.rs");
    let result = run_cfabric_path(&path, &[], &[("CF_RUST_DUMP_AST", "1")], tmp.path());
    assert!(
        result.success,
        "cfabric failed\nstdout:\n{}\nstderr:\n{}",
        result.stdout, result.stderr
    );
    // The debug AST dump is written to stdout before compilation; the fixture
    // has no runtime output, so stdout is the AST text.
    expect![[r#"
        fn add(a: i32, b: i32) -> i32 {
            (a + b)
        }
        fn main() {
            let p = Pair { left: 1, right: 2 };
            let total = add(p.left, p.right);
            let _ = total;
        }
    "#]].assert_eq(&result.stdout);
}
