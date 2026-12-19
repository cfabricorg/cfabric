//! Cargo-importable checksum crate for the cfpkg conversion demo.

pub fn print_build_tag() {
    if env!("IMPORT_BUILD_TAG") == "import-demo" {
        println!("build-tag: import-demo");
    } else {
        println!("build-tag: unexpected");
    }
}

#[cfg(import_build)]
pub fn from_build_script() -> bool {
    true
}

#[cfg(not(import_build))]
pub fn from_build_script() -> bool {
    false
}

#[cfg(feature = "crc32")]
pub fn crc32(data: &[u8]) -> u32 {
    let mut crc: u32 = 0xFFFFFFFF;
    let mut i: usize = 0;
    while i < data.len() {
        crc = crc ^ (data[i] as u32);
        let mut bit: u32 = 0;
        while bit < 8 {
            if (crc & 1) != 0 {
                crc = (crc >> 1) ^ 0xEDB88320;
            } else {
                crc = crc >> 1;
            }
            bit += 1;
        }
        i += 1;
    }
    crc ^ 0xFFFFFFFF
}

#[cfg(feature = "adler32")]
pub fn adler32(data: &[u8]) -> u32 {
    let mut a: u32 = 1;
    let mut b: u32 = 0;
    let mut i: usize = 0;
    while i < data.len() {
        a = (a + (data[i] as u32)) % 65521;
        b = (b + a) % 65521;
        i += 1;
    }
    (b << 16) | a
}

#[cfg(all(test, feature = "crc32"))]
#[test]
fn crc32_vector() {
    assert_eq!(crc32(b"123456789"), 0xCBF43926);
}
