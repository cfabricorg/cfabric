use cf_harness_support::{run_cfabric_source, strip_ansi};
use proptest::prelude::*;

#[derive(Clone, Debug)]
enum Expr {
    Lit(i32),
    Add(Box<Expr>, Box<Expr>),
    Sub(Box<Expr>, Box<Expr>),
    Mul(Box<Expr>, Box<Expr>),
}

impl Expr {
    fn eval(&self) -> i64 {
        match self {
            Expr::Lit(v) => i64::from(*v),
            Expr::Add(a, b) => a.eval() + b.eval(),
            Expr::Sub(a, b) => a.eval() - b.eval(),
            Expr::Mul(a, b) => a.eval() * b.eval(),
        }
    }

    fn render(&self) -> String {
        match self {
            Expr::Lit(v) => v.to_string(),
            Expr::Add(a, b) => format!("({} + {})", a.render(), b.render()),
            Expr::Sub(a, b) => format!("({} - {})", a.render(), b.render()),
            Expr::Mul(a, b) => format!("({} * {})", a.render(), b.render()),
        }
    }
}

fn leaf() -> impl Strategy<Value = Expr> {
    (0i32..20).prop_map(Expr::Lit)
}

fn expr() -> impl Strategy<Value = Expr> {
    leaf().prop_recursive(3, 16, 2, |inner| {
        (inner.clone(), inner, 0u8..3).prop_map(|(a, b, op)| {
            let (a, b) = (Box::new(a), Box::new(b));
            match op {
                0 => Expr::Add(a, b),
                1 => Expr::Sub(a, b),
                _ => Expr::Mul(a, b),
            }
        })
    })
}

fn render_program(expr: &Expr) -> String {
    format!(
        "fn main() {{\n    let value = {};\n    print!(\"{{}}\", value);\n}}\n",
        expr.render()
    )
}

proptest! {
    #![proptest_config(ProptestConfig::with_cases(
        std::env::var("PROPTEST_CASES")
            .ok()
            .and_then(|v| v.parse().ok())
            .unwrap_or(24)
    ))]

    #[test]
    fn arithmetic_programs_match_reference_value(expr in expr()) {
        let expected = expr.eval();
        prop_assume!(expected >= 0 && expected <= i32::MAX as i64);
        let source = render_program(&expr);
        let result = run_cfabric_source(&source, &[], &[]);
        prop_assert!(
            result.success,
            "cfabric failed on:\n{}\nstderr:\n{}",
            source,
            result.stderr
        );
        prop_assert_eq!(result.stdout.trim(), expected.to_string());
    }

    #[test]
    fn adding_whitespace_and_comments_does_not_change_output(expr in expr()) {
        let expected = expr.eval();
        prop_assume!(expected >= 0 && expected <= i32::MAX as i64);
        let plain = render_program(&expr);
        let noisy = format!(
            "// leading comment\n\n{}\n/* trailing block comment */\n",
            plain.replace("    let", "\n    // local\n    let")
        );
        let a = run_cfabric_source(&plain, &[], &[]);
        let b = run_cfabric_source(&noisy, &[], &[]);
        prop_assert!(a.success, "plain program failed:\n{}\n{}", plain, a.stderr);
        prop_assert!(b.success, "noisy program failed:\n{}\n{}", noisy, b.stderr);
        prop_assert_eq!(a.stdout.trim(), expected.to_string());
        prop_assert_eq!(b.stdout, a.stdout);
    }

    #[test]
    fn compilation_is_deterministic(expr in expr()) {
        let expected = expr.eval();
        prop_assume!(expected >= 0 && expected <= i32::MAX as i64);
        let source = render_program(&expr);
        let a = run_cfabric_source(&source, &[], &[]);
        let b = run_cfabric_source(&source, &[], &[]);
        prop_assert!(a.success && b.success, "{}", a.stderr);
        prop_assert_eq!(&a.stdout, &b.stdout);
        prop_assert_eq!(strip_ansi(&a.stderr), strip_ansi(&b.stderr));
    }

    #[test]
    fn type_errors_fail_cleanly(kind in 0u8..4) {
        let source = match kind {
            0 => "fn main() { let x: i32 = true; }",
            1 => "fn main() { let x: bool = 1; }",
            2 => "fn main() { missing_function(); }",
            _ => "fn main() { let x = 1; let y = x + true; }",
        };
        let result = run_cfabric_source(source, &[], &[]);
        prop_assert!(!result.success, "invalid program compiled:\n{}", source);
        prop_assert!(result.status.is_some(), "compiler terminated by signal");
        prop_assert!(
            !result.stderr.trim().is_empty() && result.stderr.contains("rust:"),
            "missing diagnostic:\nstdout:\n{}\nstderr:\n{}",
            result.stdout,
            result.stderr
        );
    }
}
