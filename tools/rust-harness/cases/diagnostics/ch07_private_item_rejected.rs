mod a { fn hidden() -> i32 { 1 } pub fn ok() -> i32 { hidden() } }
use a::hidden;
fn main() { let _ = hidden(); }
