//! Fixed-buffer checksums used by the cfpkg demo workspace.

pub fn print_build_tag() {
    if env!("CHECKSUM_BUILD_TAG") == "cfpkg-demo" {
        println!("build-tag: cfpkg-demo");
    } else {
        println!("build-tag: unexpected");
    }
}

#[cfg(checksum_build_info)]
pub fn from_build_script() -> bool {
    true
}

#[cfg(not(checksum_build_info))]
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

#[cfg(feature = "fnv1a")]
pub fn fnv1a64(data: &[u8]) -> u64 {
    let mut state: u64 = 0xcbf29ce484222325;
    let mut i: usize = 0;
    while i < data.len() {
        state = state ^ (data[i] as u64);
        state = state * 0x100000001b3;
        i += 1;
    }
    state
}

#[cfg(all(test, feature = "crc32"))]
#[test]
fn crc32_vector() {
    let data: &[u8] = b"123456789";
    assert_eq!(crc32(data), 0xCBF43926);
}

#[cfg(all(test, feature = "adler32"))]
#[test]
fn adler32_vector() {
    let data: &[u8] = b"123456789";
    assert_eq!(adler32(data), 0x091E01DE);
}

#[cfg(all(test, feature = "fnv1a"))]
#[test]
fn fnv1a64_vector() {
    let data: &[u8] = b"123456789";
    assert_eq!(fnv1a64(data), 0x06D5573923C6CDFC);
}
