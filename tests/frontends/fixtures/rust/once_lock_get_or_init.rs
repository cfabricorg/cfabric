use std::sync::OnceLock;

struct Parser {
    x: i64,
    y: i64,
}

static P: OnceLock<Parser> = OnceLock::new();

fn new_parser() -> &'static Parser {
    P.get_or_init(|| Parser { x: 40, y: 2 })
}

fn clobber() -> i64 {
    let a = [7i64; 64];
    a[63]
}

fn main() -> i32 {
    let p = new_parser();
    let c = clobber();
    let q = new_parser();
    if p.x + p.y + c + q.x - q.x == 49 { 0 } else { 1 }
}
