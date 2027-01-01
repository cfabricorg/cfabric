struct P;
struct W<T> { p: T }
impl<T: std::borrow::Borrow<P>> W<T> {
    fn get(&self) -> i32 { 7 }
}
fn main() -> i32 {
    let w = W { p: P };
    println!("{}", w.get());
    0
}
