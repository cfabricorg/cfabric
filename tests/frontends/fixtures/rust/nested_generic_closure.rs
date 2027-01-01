fn two<F>(mut it: F) where F: FnMut(isize) { it(0); it(1); }
fn main() -> i32 {
    let mut sum = 0;
    two(|i| { two(|j| { sum += i * 10 + j; }); });
    println!("sum={}", sum);
    0
}
