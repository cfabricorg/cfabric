trait Compute {
    fn compute(&self) -> i32;
}
struct Value(i32);
impl Compute for Value {
    fn compute(&self) -> i32 { self.0 }
}
fn run<T: Compute>(x: T) -> i32 {
    x.compute() + 1
}
fn main() -> i32 {
    run(Value(6))
}
