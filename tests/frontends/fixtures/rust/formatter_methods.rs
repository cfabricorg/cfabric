use std::fmt;

struct S;

impl fmt::Debug for S {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if f.alternate() {
            write!(f, "alternate")
        } else {
            write!(f, "plain")
        }
    }
}

fn main() -> i32 {
    let _ = format!("{:?}", S);
    0
}
