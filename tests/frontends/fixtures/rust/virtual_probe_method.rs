enum Parsed<T> {
    Empty,
    Item(T),
}
impl<T> Parsed<T> {
    fn map_it<U>(self, mut f: impl FnMut(T) -> U) -> Parsed<U> {
        match self {
            Parsed::Empty => Parsed::Empty,
            Parsed::Item(v) => Parsed::Item(f(v)),
        }
    }
}
fn broken_unrelated() -> i32 {
    let wrong: i32 = true;
    wrong
}
fn main() {
    let p: Parsed<i32> = Parsed::Item(2);
    let _ = p.map_it(|x| x + 1);
}
