fn main() -> i32 {
    let data: &[u8] = b"123456789";
    println!("tools crc32: {}", digest::crc32(data));
    digest::print_build_tag();
    0
}
