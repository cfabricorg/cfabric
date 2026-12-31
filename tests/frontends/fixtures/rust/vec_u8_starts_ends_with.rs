fn main() -> i32 {
    let v: Vec<u8> = vec![45u8, 45u8, 118u8];
    let ok = v.starts_with(b"--") && v.ends_with(b"-v") &&
        !v.starts_with(b"-x") && !v.ends_with(b"x-");
    if ok { 0 } else { 1 }
}
