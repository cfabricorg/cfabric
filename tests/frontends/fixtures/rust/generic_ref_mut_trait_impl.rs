trait Tr {
    fn f(&self) -> i32;
}
struct S(i32);
impl Tr for S {
    fn f(&self) -> i32 { self.0 }
}
impl<T: Tr> Tr for &mut T {
    fn f(&self) -> i32 { (*self).f() + 2 }
}
fn call<T: Tr>(x: T) -> i32 { x.f() }
fn main() -> i32 {
    let mut s = S(3);
    let a = call(&mut s);
    let mut s2 = S(4);
    let b = (&mut s2).f();
    if a == 5 && b == 6 { 0 } else { 1 }
}
