use cf_harness_support::{
    cases_dir, run_cfabric_source, run_rustc_source,
};
use proptest::prelude::*;
use std::fs;

#[test]
fn tool_versions_are_available() {
    for tool in ["rustc", "cargo"] {
        let out = std::process::Command::new(tool)
            .arg("--version")
            .output()
            .unwrap_or_else(|e| panic!("required oracle tool '{tool}' unavailable: {e}"));
        assert!(
            out.status.success(),
            "required oracle tool '{tool}' failed: {}",
            String::from_utf8_lossy(&out.stderr)
        );
        let version = String::from_utf8_lossy(&out.stdout);
        assert!(!version.trim().is_empty());
        eprintln!("oracle: {tool}: {}", version.trim());
    }
}

#[test]
fn compile_fail_fixtures_are_rejected_by_both_compilers() {
    let dir = cases_dir().join("diagnostics");
    let mut files: Vec<_> = fs::read_dir(&dir)
        .expect("diagnostics fixtures")
        .map(|e| e.unwrap().path())
        .filter(|p| p.extension().and_then(|e| e.to_str()) == Some("rs"))
        .collect();
    files.sort();
    assert!(!files.is_empty());

    for path in files {
        let name = path.file_stem().unwrap().to_str().unwrap();
        let source = fs::read_to_string(&path).unwrap();
        let cf = run_cfabric_source(&source, &[], &[]);
        let rs = run_rustc_source(&source, &[]);
        assert!(!cf.success, "{name}: cfabric unexpectedly accepted");
        assert!(!rs.compiled, "{name}: rustc unexpectedly accepted\n{}", rs.compile_stderr);
        assert!(
            !cf.stderr.trim().is_empty(),
            "{name}: cfabric compile failure has no diagnostic"
        );
        assert!(
            !rs.compile_stderr.trim().is_empty(),
            "{name}: rustc compile failure has no diagnostic"
        );
    }
}

#[test]
fn run_pass_fixtures_match_rustc_output() {
    let programs = [
        r#"fn main() { print!("{}", 2 + 3 * 4); }"#,
        r#"struct Point { x: i32, y: i32 }
fn main() { let p = Point { x: 2, y: 5 }; print!("{}", p.x + p.y); }"#,
        r#"fn main() {
    let mut v = Vec::new();
    for i in 0..5 { v.push(i * i); }
    let sum: i32 = v.iter().sum();
    print!("{}", sum);
}"#,
        r#"trait Show { fn show(&self) -> i32; }
struct S(i32);
impl Show for S { fn show(&self) -> i32 { self.0 * 2 } }
fn main() { let s = S(21); print!("{}", s.show()); }"#,
        r#"fn main() {
    let x = Some(7);
    let msg = match x { Some(v) if v > 5 => "big", Some(_) => "small", None => "none" };
    print!("{}", msg);
}"#,
        r#"fn main() {
    let a = [1, 2, 3, 4, 5];
    let s = &a[1..4];
    print!("{}:{}", s.len(), s[1]);
}"#,
        r#"fn main() {
    let x = 10;
    let f = |y: i32| x + y;
    print!("{}", f(5));
}"#,
        r#"fn main() {
    let s = String::from("hello");
    let t = s.clone();
    print!("{} {}", s.len(), t.len());
}"#,
        r#"fn main() {
    let s = String::from("a\0b");
    let t = "x\0y";
    print!("{} {} {} {}", s.len(), &s[0..3], t.len(), &t[0..3]);
}"#,
        r#"use std::process::Command;
fn main() {
    let mut has_path = false;
    for (k, _) in std::env::vars() { if k == "PATH" { has_path = true; } }
    print!("{} ", has_path);
    if let Some(v) = std::env::var_os("PATH") {
        print!("{} ", v.to_string_lossy().len() > 0);
    }
    let out = Command::new("echo").arg("hello").output().unwrap();
    print!("{}", String::from_utf8_lossy(&out.stdout));
}"#,
        r#"fn main() {
    let c = 'é';
    let q = '\'';
    print!("{} {:?} {:?} {:?} ", c, c, q, '\n');
    for ch in "éa".chars() { print!("{}{:?}", ch, ch); }
}"#,
        r#"fn main() {
    let s = String::from("a\0b\n\t\r\"\\");
    print!("{:?} {:?}", s, "x\0y\n");
    println!("{:?} {:?}", (false, true), (true, 5, "x", 2.5));
}"#,
        r#"use std::collections::HashMap;
fn main() {
    let mut map = HashMap::new();
    map.insert(String::from("Blue"), 10);
    let mut refmap = HashMap::new();
    refmap.insert("Key", 7);
    print!("{:?} {:?}", map, refmap);
}"#,
        r#"fn main() {
    let mut map = std::collections::HashMap::<String, i32>::new();
    map.insert("k".to_string(), 3);
    let mut inferred = std::collections::HashMap::new();
    inferred.insert("a", 1);
    let mut v = std::vec::Vec::<i32>::new();
    v.push(2);
    let o = std::ffi::OsString::from("hi");
    let e = std::ffi::OsString::new();
    print!("{:?} {:?} {:?} {:?} {:?} ", map, inferred, v, o, e);
    if let Some(p) = std::env::var_os("PATH") {
        print!("{}", !p.to_string_lossy().is_empty());
    }
}"#,
        r#"fn main() {
    let a = String::from_utf8_lossy(&[0x66u8, 0x80, 0x66]);
    let b = String::from_utf8_lossy(&[0xe2u8, 0x82, 0x66]);
    let c = String::from_utf8_lossy(&[0xf0u8, 0x80, 0x80, 0x41]);
    let d = String::from_utf8_lossy(&[0xc3u8, 0x28]);
    let o = std::ffi::OsString::from("hello");
    print!("{} {:?} {} {:?} {} {:?} {} {:?} {} {}", a.len(), a,
           b.len(), b, c.len(), c, d.len(), d,
           o.to_string_lossy().len(), o.to_string_lossy());
}"#,
        r#"fn main() {
    let mut v = Vec::new();
    v.push(0x61u8);
    v.push(0u8);
    v.push(0x62u8);
    let s = String::from_utf8(v).unwrap();
    let bad = String::from_utf8(vec![0x61u8, 0x80]);
    let t: Result<String, std::string::FromUtf8Error> =
        String::from_utf8(vec![0x80u8]);
    let u = unsafe { String::from_utf8_unchecked(vec![0x78u8, 0x79u8]) };
    let ok = std::str::from_utf8(&[0x68u8, 0x69u8]);
    let err = std::str::from_utf8(&[0x66u8, 0x80u8]);
    print!("{} {:?} {} {} {} {} {}", s.len(), s, bad.is_err(), t.is_err(),
           u, ok.is_ok(), err.is_err());
}"#,
        r#"use std::collections::{BTreeMap, HashMap};
use std::ffi::OsString;
use std::process::Command;
fn main() {
    let mut bm: BTreeMap<&str, i32> = BTreeMap::new();
    bm.insert("b", 4);
    bm.insert("a", 1);
    bm.insert("c", 3);
    let mut nm: BTreeMap<i32, &str> = BTreeMap::new();
    nm.insert(10, "ten");
    nm.insert(-2, "neg");
    nm.insert(3, "three");
    let mut om: HashMap<OsString, i32> = HashMap::new();
    om.insert(OsString::from("key"), 7);
    let out = Command::new(OsString::from("echo"))
        .arg(OsString::from("ok"))
        .output()
        .unwrap();
    print!("{:?} {:?} {:?} {}", bm, nm, om,
           String::from_utf8_lossy(&out.stdout));
}"#,
        r#"use std::collections::{BTreeMap, HashMap};
use std::ops::Deref;
struct Wrap<T>(T);
impl<T> Deref for Wrap<T> {
    type Target = T;
    fn deref(&self) -> &Self::Target { &self.0 }
}
struct Dst { len: usize, data: [u8] }
fn main() {
    let mut bm: BTreeMap<&str, i32> = BTreeMap::new();
    bm.insert("c", 3); bm.insert("a", 1); bm.insert("b", 2);
    for (k, v) in bm.iter() { print!("{}{} ", k, v); }
    for k in bm.keys() { print!("{} ", k); }
    for v in bm.values() { print!("{} ", v); }
    let mut hm: HashMap<&str, i32> = HashMap::new();
    hm.insert("x", 7);
    for (k, v) in hm.iter() { print!("{}{} ", k, v); }
    let r = std::str::from_utf8(&[0x66u8, 0x80, 0x66]);
    let e = r.unwrap_err();
    print!("{} {:?} ", e.valid_up_to(), e.error_len());
    let bad = String::from_utf8(vec![0x61u8, 0x80, 0x62]).unwrap_err();
    print!("{} {} {} ", bad.as_bytes().len(), bad.as_bytes()[0], bad.as_bytes()[2]);
    let bytes = bad.into_bytes();
    print!("{} {} ", bytes.len(), bytes[1]);
    let s = Wrap(String::from("hi"));
    print!("{} {} ", s.len(), s.starts_with("h"));
    print!("{} ", std::mem::size_of::<*const Dst>());
    let t = String::from("\u{2003} hi \u{00A0}");
    let u = "\u{2003} hi \u{00A0}";
    print!("[{}] [{}]", t.trim(), u.trim());
}"#,
        r#"trait State {
    fn request_review(self: Box<Self>) -> Box<dyn State>;
    fn content(&self) -> &str { "" }
}
struct Draft {}
struct Done {}
impl State for Draft {
    fn request_review(self: Box<Self>) -> Box<dyn State> { Box::new(Done {}) }
}
impl State for Done {
    fn request_review(self: Box<Self>) -> Box<dyn State> { self }
    fn content(&self) -> &str { "done" }
}
fn main() {
    let mut s: Box<dyn State> = Box::new(Draft {});
    s = s.request_review();
    print!("{}", s.content());
}"#,
    ];
    for (i, source) in programs.iter().enumerate() {
        let cf = run_cfabric_source(source, &[], &[]);
        let rs = run_rustc_source(source, &[]);
        assert!(cf.success, "program {i}: cfabric failed:\n{}\n{source}", cf.stderr);
        assert!(rs.compiled, "program {i}: rustc failed:\n{}", rs.compile_stderr);
        assert_eq!(
            cf.stdout, rs.stdout,
            "program {i}: cfabric/rustc stdout differ\nsource:\n{source}"
        );
        assert_eq!(cf.status, rs.run_status, "program {i}: run status differs");
    }
}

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

fn expr() -> impl Strategy<Value = Expr> {
    (0i32..20)
        .prop_map(Expr::Lit)
        .prop_recursive(3, 16, 2, |inner| {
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

proptest! {
    #![proptest_config(ProptestConfig::with_cases(
        std::env::var("PROPTEST_CASES").ok().and_then(|v| v.parse().ok()).unwrap_or(8)
    ))]

    #[test]
    fn generated_programs_match_rustc(e in expr()) {
        let expected = e.eval();
        prop_assume!(expected >= 0 && expected <= i32::MAX as i64);
        let source = format!(
            "fn main() {{ let v = {}; print!(\"{{}}\", v); }}",
            e.render()
        );
        let cf = run_cfabric_source(&source, &[], &[]);
        let rs = run_rustc_source(&source, &[]);
        prop_assert!(cf.success, "cfabric failed on {}: {}", source, cf.stderr);
        prop_assert!(rs.compiled, "rustc failed on {}: {}", source, rs.compile_stderr);
        prop_assert_eq!(&cf.stdout, &rs.stdout);
        prop_assert_eq!(cf.stdout.trim(), expected.to_string());
    }
}
