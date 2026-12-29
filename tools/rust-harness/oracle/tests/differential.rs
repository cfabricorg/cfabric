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
        r#"use std::collections::BTreeMap;
use std::cmp::Ordering;
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
struct Key(i32);
impl Ord for Key {
    fn cmp(&self, other: &Key) -> Ordering { other.0.cmp(&self.0) }
}
impl PartialOrd for Key {
    fn partial_cmp(&self, other: &Key) -> Option<Ordering> { Some(self.cmp(other)) }
}
fn main() {
    let mut m: BTreeMap<Key, i32> = BTreeMap::new();
    m.insert(Key(1), 10);
    m.insert(Key(3), 30);
    m.insert(Key(2), 20);
    m.retain(|k, v| *v >= 20);
    print!("{:?} {:?} ", m.first_key_value(), m.last_key_value());
    print!("{:?} ", m.get_key_value(&Key(2)));
    print!("{:?} ", m.range(Key(3)..Key(1)).map(|(k, v)| (*k, *v)).collect::<Vec<_>>());
    let ks: Vec<Key> = m.into_keys().collect();
    print!("{:?}", ks);
}"#,
        r#"struct Wrap<T: ?Sized> { tag: u8, val: T }
use std::ops::{Deref, DerefMut};
struct W<T>(T);
impl<T> Deref for W<T> {
    type Target = T;
    fn deref(&self) -> &T { &self.0 }
}
impl<T> DerefMut for W<T> {
    fn deref_mut(&mut self) -> &mut T { &mut self.0 }
}
fn main() {
    let w: Wrap<[i32; 3]> = Wrap { tag: 5u8, val: [4, 5, 6] };
    let r: &Wrap<[i32]> = &w;
    print!("{} {} {} {} ", r.tag, r.val.len(), r.val[1],
           std::mem::size_of_val(r));
    let b: Box<Wrap<[i32]>> = Box::new(w);
    print!("{} {} ", b.val.len(), b.val[2]);
    let mut v = W(vec![1, 2, 3]);
    v[1] = 9;
    v.push(4);
    print!("{:?}", v.0);
}"#,
        r#"fn main() {
    let s = "a\u{2003}b\u{00A0} c";
    let words: Vec<&str> = s.split_whitespace().collect();
    print!("{:?} {} ", words, s.split_whitespace().count());
    let t = " \u{2003}hi\u{3000} ";
    print!("{} {:?} ", t.trim().len(), t.trim());
    let d = "a\u{80}b\u{7f}\"\\\n";
    print!("{:?} ", d);
    print!("{:?} {:?} {:?} ", "hello".split_once("l"),
           "hello".strip_prefix("he"), "hello".find("o"));
    print!("{} {} {}", "hello".replace("l", "L"),
           "hello".to_uppercase(), "hello".to_lowercase());
    print!("{:?} {:?}", "xxayy".trim_start_matches("x"),
           "xxayy".trim_end_matches("y"));
}"#,
        r#"use std::ffi::{OsStr, OsString};
use std::borrow::Cow;
fn main() {
    let os = OsStr::new("abc");
    print!("{} {:?} ", os.to_string_lossy(), os.to_str().unwrap());
    let mut so = os.to_os_string();
    so.push("de");
    print!("{} {} ", so.to_string_lossy(), so.as_os_str().len());
    let mut c = Cow::from(String::from("xy"));
    c.to_mut().push_str("z");
    print!("{} ", c);
    let borrowed: Cow<str> = Cow::Borrowed("hi");
    print!("{}", borrowed);
}"#,
        r#"use std::fs;
fn main() {
    let p = "/tmp/cfabric_oracle_rw.txt";
    let _ = fs::remove_file(p);
    fs::write(p, "hello").unwrap();
    let s = fs::read_to_string(p).unwrap();
    let b = fs::read(p).unwrap();
    let e = std::path::Path::new(p).exists();
    let q = std::path::PathBuf::from(p);
    print!("{} {} {} {} ", s, b.len(), e, q.exists());
    fs::remove_file(p).unwrap();
    print!("{}", std::path::Path::new(p).exists());
}"#,
        r#"fn main() {
    let v = vec![1, 2, 3, 4, 5];
    print!("{:?} ", v.iter().step_by(2).collect::<Vec<_>>());
    print!("{:?} ", v.iter().rev().step_by(2).collect::<Vec<_>>());
    let r: Vec<i32> = (0..10).step_by(2).collect();
    print!("{:?} ", r);
    print!("{:?} ", v.chunks(2).collect::<Vec<_>>());
    print!("{:?} ", v.windows(3).collect::<Vec<_>>());
    print!("{:?} ", b"abcde".chunks(2).collect::<Vec<_>>());
    print!("{:?} ", "a,b,,c,".split(',').collect::<Vec<_>>());
    print!("{:?} ", "a,b,,c,".rsplit(',').collect::<Vec<_>>());
    print!("{:?} ", "a,b,c".splitn(2, ',').collect::<Vec<_>>());
    print!("{:?} ", "a,b,c".rsplitn(2, ',').collect::<Vec<_>>());
    print!("{:?} ", "abc".split("").collect::<Vec<_>>());
    print!("{:?} ", "abc".rsplit("").collect::<Vec<_>>());
    print!("{:?} ", String::from("x:y:z").split(':').collect::<Vec<_>>());
    print!("{:?} ", "a,b,c".split(',').rev().collect::<Vec<_>>());
    print!("{:?} ", "a,b,c".split(',').skip(1).collect::<Vec<_>>());
    for p in "a:b:c".split(':') { print!("[{}]", p); }
    for p in "a,b,c".splitn(2, ',') { print!("[{}]", p); }
    print!(".");
}"#,
        r#"use std::path::{Path, PathBuf};
use std::collections::HashMap;
fn main() {
    let mut p = PathBuf::from("a/b");
    p.push("c");
    let q = Path::new("x/y").join("z");
    let r = PathBuf::from("/tmp/a.txt");
    let mut s = r.clone();
    s.set_extension("md");
    print!("{:?} {:?} {:?} {:?} ", p.display(), q.display(), r.file_name(), r.extension());
    print!("{:?} {:?} {:?} ", r.parent(), s.display(), r.with_extension("rs").display());
    print!("{:?} {:?} ", Path::new("a/b/").file_name(), Path::new("/a/").parent());
    let mut u = PathBuf::from("a/b/c");
    print!("{} {:?} ", u.pop(), u.display());
    print!("{:?} {:?} {:?} ", "hello".find('l'), "hello".split_once('l'),
           "hello".strip_prefix('h'));
    print!("{:?} {:?} ", "a\nb\r\nc\n".lines().collect::<Vec<_>>(),
           "a,b,".split_inclusive(',').collect::<Vec<_>>());
    print!("{:?} {:?} ", "a,b,".split_terminator(',').collect::<Vec<_>>(),
           "a\nb\n".lines().rev().collect::<Vec<_>>());
    print!("{:?} {} ", "abαβ".chars().rev().collect::<Vec<_>>(),
           "a1b2".chars().filter(|c| c.is_ascii_digit()).collect::<String>());
    print!("{:?} {:?} {} {} ", '7'.to_digit(10), 'f'.to_digit(16),
           'a'.to_ascii_uppercase(), 'é'.len_utf8());
    let v = [1, 2, 3, 4, 5];
    print!("{:?} {:?} ", v.rchunks(2).collect::<Vec<_>>(),
           v.chunks(2).rev().collect::<Vec<_>>());
    let mut z = [3, 1, 2];
    z.sort();
    z.swap(0, 2);
    z.reverse();
    print!("{:?} {:?} {:?} ", z, z.first(), z.get(1..3));
    let mut c = vec![1, 2, 3, 4];
    for ch in c.chunks_mut(2) { ch[0] += 10; }
    print!("{:?} ", c);
    let o: Option<i32> = None;
    print!("{:?} {:?} ", o.or(Some(3)), o.or_else(|| Some(8)));
    print!("{:?} {:?} ", vec![1, 2, 3, 4].into_iter().reduce(|a, b| a + b),
           (1..5).reduce(|a, b| a + b));
    let mut m: HashMap<i32, i32> = HashMap::new();
    m.insert(1, 10);
    m.entry(1).and_modify(|x| *x += 1).or_insert(0);
    m.entry(2).or_insert_with(|| 5);
    m.entry(3).or_default();
    print!("{:?} {:?} {:?} ", m.get(&1), m.get(&2), m.get(&3));
    print!("{:>4} {:04} {:.2}", 5, 5, 3.14159);
}
"#,
        r#"use std::path::{Path, PathBuf};
use std::collections::HashMap;
fn main() {
    let v = vec![1, 2, 3, 4];
    print!("{:?} ", v.iter().copied().find_map(|x| if x > 2 { Some(x * 10) } else { None }));
    print!("{:?} {:?} ", v.iter().copied().min_by_key(|x| -x),
           v.iter().copied().max_by_key(|x| x % 3));
    print!("{:?} ", v.iter().copied().step_by(2).rev().collect::<Vec<_>>());
    let x: Option<i32> = Some(3);
    let n: Option<i32> = None;
    print!("{:?} {:?} ", x.map_or_else(|| 0, |v| v + 1),
           n.map_or_else(|| 0, |v| v + 1));
    let mut m: HashMap<&str, i32> = HashMap::new();
    *m.entry("a").or_default() += 2;
    print!("{:?} {:?} ", m.remove_entry("a"), m.get("a"));
    print!("{:?} ", "abc".get(1..3));
    let mut w = vec![3, 1, 2];
    w.sort_by(|a, b| b.cmp(a));
    let mut a = [3, 1, 2];
    a.sort_by_key(|x| -x);
    print!("{:?} {:?} ", w, a);
    let mut p = PathBuf::from("x/y.txt");
    p.set_file_name("z.md");
    print!("{} {} {} ", p.display(), Path::new("a/b").is_relative(),
           Path::new("/a").has_root());
    print!("[{:^6}] [{:*>5}] [{:0>4}] [{:+.2}]", "ab", "x", 7, 1.5);
}
"#,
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
