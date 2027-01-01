fn check() -> i32 {
    assert_eq!(1 + 1, 2);
    0
}
mod tests {
    macro_rules! assert_eq {
        ($left:expr, $right:expr) => {{
            if !($left == $right) {
                panic!("custom assert_eq failed");
            }
        }};
    }
    pub fn inner(v: i32) -> i32 {
        assert_eq!(v, 4);
        v
    }
}
fn main() -> i32 {
    let a = check();
    let b = tests::inner(4);
    println!("{}{}", a, b);
    0
}
