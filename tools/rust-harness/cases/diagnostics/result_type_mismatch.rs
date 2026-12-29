fn main() {
    let e: Result<String, String> = String::from_utf8(vec![0x80u8]);
    let _ = e;
}
