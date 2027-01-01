use std::io::Write;
fn main() -> i32 {
    let mut v: Vec<u8> = Vec::new();
    v.write_all(b"hello").unwrap();
    let n = v.write(b" world").unwrap();
    println!("n={} text={}", n, std::str::from_utf8(&v).unwrap());
    0
}
