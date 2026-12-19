#[cfg(feature = "with-fancy")]
fn main() -> i32 {
    let data: &[u8] = b"123456789";
    let crc: u32 = digest::crc32(data);
    println!("crc32: {}", crc);
    println!("adjusted: {}", fancy::adjust(crc));
    if digest::from_build_script() {
        println!("build-script: yes");
    } else {
        println!("build-script: no");
    }
    digest::print_build_tag();
    0
}

#[cfg(not(feature = "with-fancy"))]
fn main() -> i32 {
    let data: &[u8] = b"123456789";
    println!("crc32: {}", digest::crc32(data));
    digest::print_build_tag();
    0
}

#[cfg(all(test, feature = "with-fancy"))]
#[test]
fn adjusted_crc32() {
    let crc: u32 = digest::crc32(b"123456789");
    assert_eq!(fancy::adjust(crc), 160525);
}
