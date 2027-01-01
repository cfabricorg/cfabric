fn check(i: usize) -> i32 {
    if i == 0 { panic!("expected char at offset {i}") }
    0
}
fn main() -> i32 {
    check(0)
}
