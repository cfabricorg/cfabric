trait Serialize {
    fn serialize(&self) -> i32;
}
struct S(i32);
impl Serialize for S {
    fn serialize(&self) -> i32 { self.0 }
}
impl<T: Serialize> Serialize for &T {
    fn serialize(&self) -> i32 { (*self).serialize() + 1 }
}
fn to_value<T: Serialize>(value: T) -> i32 {
    value.serialize()
}
fn main() -> i32 {
    let s = S(3);
    let via_generic = to_value(&s);
    let direct = (&s).serialize();
    if via_generic == 4 && direct == 4 { 0 } else { 1 }
}
