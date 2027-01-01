fn f1() -> i32 {
    struct T { a: i32 }
    let t = T { a: 1 };
    t.a
}
fn f2() -> i32 {
    struct T { b: i32 }
    let t = T { b: 2 };
    t.b
}
fn main() -> i32 {
    println!("{} {}", f1(), f2());
    0
}
