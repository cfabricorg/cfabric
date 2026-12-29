struct Pair {
    left: i32,
    right: i32,
}

fn add(a: i32, b: i32) -> i32 {
    a + b
}

fn main() {
    let p = Pair { left: 1, right: 2 };
    let total = add(p.left, p.right);
    let _ = total;
}
