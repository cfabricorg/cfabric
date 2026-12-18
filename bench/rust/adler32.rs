pub const MOD_ADLER: u32 = 65521;
pub const ITERS: u32 = 2000;

pub fn adler32(data: &[u8]) -> u32 {
    let mut a: u32 = 1;
    let mut b: u32 = 0;
    let mut i: usize = 0;
    while i < data.len() {
        a = (a + (data[i] as u32)) % MOD_ADLER;
        b = (b + a) % MOD_ADLER;
        i += 1;
    }
    (b << 16) | a
}

fn main() {
    let mut buf: [u8; 64] = [0; 64];
    let mut i: usize = 0;
    while i < 64 {
        buf[i] = ((i * 7 + 13) & 255) as u8;
        i += 1;
    }
    let mut acc: u32 = 0;
    let mut r: u32 = 0;
    while r < ITERS {
        acc = acc ^ (adler32(&buf) + r);
        r += 1;
    }
    println!("{}", acc);
}
