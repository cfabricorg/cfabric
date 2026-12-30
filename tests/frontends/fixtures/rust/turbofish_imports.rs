use std::cmp::min;

struct Backtrace;

fn outer() {
    fn assert<T>() {}
    assert::<Backtrace>();
}

fn min_test(a: usize, b: usize) -> usize { min(a, b) }
fn sep_test(s: &str) -> bool { s.starts_with(std::path::is_separator) }
fn size_test() -> usize {
    use core::mem::size_of as s;
    s::<u32>()
}

fn main() -> i32 {
    outer();
    let _ = min_test(1, 2);
    let _ = sep_test("x");
    let _ = size_test();
    0
}
