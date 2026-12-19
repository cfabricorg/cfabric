use sums::adler32;
use sums::crc32;
use sums::fnv1a64;

fn main() -> i32 {
    let data: &[u8] = b"123456789";
    assert_eq!(crc32(data), 0xCBF43926);
    assert_eq!(adler32(data), 0x091E01DE);
    assert_eq!(fnv1a64(data), 0x06D5573923C6CDFC);
    println!("checksum vectors: ok");

    let mut out: [u8; 16] = [0; 16];
    assert_eq!(codec::base64_encode(data, &mut out), 12);
    println!("base64 prefix: {} {} {} {}", out[0], out[1], out[2], out[3]);

    let lz: &[u8] = b"abcabcabcdabcdabcabcabcdabcdabcabcabcd";
    assert_eq!(codec::lz77_match_sum(lz), 345);
    println!("lz77 sum: 345");
    sums::print_build_tag();
    0
}
