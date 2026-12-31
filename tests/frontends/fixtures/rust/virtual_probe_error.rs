trait Need {
    fn need(&self) -> i32;
}
struct Marker;
fn generic<T: Need>(x: T) -> i32 { x.need() }
fn main() {
    let _ = generic(Marker);
}
