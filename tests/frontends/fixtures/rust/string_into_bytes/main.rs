fn main() -> i32 {
    let text = String::from("abc");
    let mut bytes = text.into_bytes();
    bytes[0] = b'x';
    if bytes.len() == 3 && bytes[0] == b'x' && bytes[1] == b'b' { 0 } else { 1 }
}
