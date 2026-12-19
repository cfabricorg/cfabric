#[cfg(feature = "with-digest")]
fn print_digest(data: &[u8]) {
    println!("crc32: {}", digest::crc32(data));
    #[cfg(feature = "extended")]
    {
        println!("adler32: {}", digest::adler32(data));
        println!("fnv1a64: {}", digest::fnv1a64(data));
    }
    digest::print_build_tag();
    if digest::from_build_script() {
        println!("build-script: yes");
    } else {
        println!("build-script: no");
    }
}

#[cfg(feature = "with-codec")]
fn print_base64(data: &[u8]) {
    let mut out: [u8; 32] = [0; 32];
    let n: usize = codec::base64_encode(data, &mut out);
    println!("base64-len: {}", n);
    println!("base64-prefix: {} {} {} {}", out[0], out[1], out[2], out[3]);
}

#[cfg(feature = "compress")]
fn print_lz77() {
    let data: &[u8] = b"abcabcabcdabcdabcabcabcdabcdabcabcabcd";
    println!("lz77-sum: {}", codec::lz77_match_sum(data));
}

fn main() -> i32 {
    let data: &[u8] = b"123456789";
    println!("payload-len: {}", data.len());
    #[cfg(feature = "with-digest")]
    {
        print_digest(data);
    }
    #[cfg(feature = "with-codec")]
    {
        print_base64(data);
    }
    #[cfg(feature = "compress")]
    {
        print_lz77();
    }
    0
}

#[cfg(all(test, feature = "with-digest"))]
#[test]
fn crc32_matches_testkit() {
    let data: &[u8] = b"123456789";
    assert!(testkit::crc32_ok(digest::crc32(data)));
}

#[cfg(all(test, feature = "extended"))]
#[test]
fn extended_digests_match_testkit() {
    let data: &[u8] = b"123456789";
    assert!(testkit::adler32_ok(digest::adler32(data)));
    assert!(testkit::fnv1a64_ok(digest::fnv1a64(data)));
}

#[cfg(all(test, feature = "with-codec"))]
#[test]
fn base64_encodes_known_prefix() {
    let data: &[u8] = b"123456789";
    let mut out: [u8; 16] = [0; 16];
    assert_eq!(codec::base64_encode(data, &mut out), 12);
    assert_eq!(out[0], b'M');
    assert_eq!(out[1], b'T');
    assert_eq!(out[2], b'I');
    assert_eq!(out[3], b'z');
}
