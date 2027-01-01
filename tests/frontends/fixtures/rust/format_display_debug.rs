use std::fmt;
#[derive(Debug)]
struct Pair { a: i32, b: &'static str }
impl fmt::Display for Pair {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("pair:")?;
        write!(f, "{}", self.a)
    }
}
fn main() -> i32 {
    let p = Pair { a: 7, b: "x" };
    println!("display={}", p);
    println!("debug={:?}", p);
    println!("fmt={}", format!("{}", p));
    println!("fmtd={}", format!("{:?}", p));
    0
}
