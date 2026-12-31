trait Mark {
    fn mark(&self) -> i32;
}
mod first {
    pub struct Thing;
    impl crate::Mark for Thing {
        fn mark(&self) -> i32 { 1 }
    }
}
mod second {
    pub struct Thing;
}
fn probe<T: Mark>(x: T) -> i32 {
    x.mark()
}
fn main() {
    let _ = probe(first::Thing);
}
