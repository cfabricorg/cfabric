extern crate mymacros;
use mymacros::Deserialize;
pub trait Deserialize { fn make(&self) -> i32; }
struct S;
impl Deserialize for S { fn make(&self) -> i32 { 7 } }
fn main() -> i32 {
    println!("{}", S.make());
    0
}
