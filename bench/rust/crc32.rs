const POLY: u32 = 0xEDB88320;
const ITERS: u32 = 2000;
const LEN: usize = 256;

fn crc32_round(seed: u32) -> u32 {
    let mut crc: u32 = 0xFFFFFFFF;
    let mut i: usize = 0;
    while i < LEN {
        let b: u32 = ((i as u32) * 31 + seed) & 0xFF;
        crc = crc ^ b;
        let mut j: u32 = 0;
        while j < 8 {
            if (crc & 1) != 0 {
                crc = (crc >> 1) ^ POLY;
            } else {
                crc = crc >> 1;
            }
            j += 1;
        }
        i += 1;
    }
    crc ^ 0xFFFFFFFF
}

fn main() {
    let mut acc: u32 = 0;
    let mut r: u32 = 0;
    while r < ITERS {
        acc = acc ^ crc32_round(r);
        r += 1;
    }
    println!("{}", acc);
}
