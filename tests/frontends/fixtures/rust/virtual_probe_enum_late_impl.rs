enum Boxed<T> {
    Empty,
    Full(T),
}
fn use_before_impl(x: Boxed<i32>) -> i32 {
    match x {
        Boxed::Empty => 0,
        Boxed::Full(v) => v,
    }
}
impl<T> Boxed<T> {
    fn get(&self) -> i32 { 1 }
}
fn main() {}
