trait Compute {
    fn compute(&self) -> i32;
}
struct Value(i32);
impl Compute for Value {
    fn compute(&self) -> i32 { self.0 }
}
fn target<T: Compute>(x: T) -> i32 { x.compute() }
fn broken_unrelated() -> i32 {
    let wrong: i32 = true;
    wrong
}
fn main() { let _ = target(Value(3)); }
