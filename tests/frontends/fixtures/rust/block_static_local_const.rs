fn slot(i: usize) -> &'static i32 {
    const LEN: usize = 3;
    const L: i32 = 11;
    static SLOTS: [i32; LEN] = [L; LEN];
    &SLOTS[i % LEN]
}

fn main() -> i32 {
    let a = *slot(1);
    let b = *slot(4);
    if a == 11 && b == 11 { 0 } else { 1 }
}
