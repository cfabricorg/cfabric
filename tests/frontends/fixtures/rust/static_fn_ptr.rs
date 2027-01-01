fn f(x: i32) -> i32 { x + 7 }
static F: fn(i32) -> i32 = f;
fn main() -> i32 {
    println!("{}", F(3));
    0
}
