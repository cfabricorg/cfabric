enum E {
    A,
    B,
}

fn main() -> i32 {
    let e = E::A;
    let p: *const E = &e;
    let q: *const E = core::ptr::null();
    if p.is_null() {
        return 1;
    }
    if !q.is_null() {
        return 2;
    }
    0
}
