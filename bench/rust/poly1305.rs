// 128-bit modular MAC (Poly1305-style accumulate & multiply mod 2^130-5 approx)
// exercising software C99 u128 arithmetic, shifts, and u64::from_le_bytes.
// Compatible with both CFabric Rust and rustc.

fn poly_acc(msg: &[u8], r_lo: u64, r_hi: u64) -> u128 {
    let r: u128 = (r_lo as u128) | ((r_hi as u128) << 64);
    let mut a: u128 = 0 as u128;
    let n: usize = msg.len();
    let mut off: usize = 0;
    while off + 16 <= n {
        let b0: [u8; 8] = [
            msg[off], msg[off + 1], msg[off + 2], msg[off + 3],
            msg[off + 4], msg[off + 5], msg[off + 6], msg[off + 7],
        ];
        let b1: [u8; 8] = [
            msg[off + 8], msg[off + 9], msg[off + 10], msg[off + 11],
            msg[off + 12], msg[off + 13], msg[off + 14], msg[off + 15],
        ];
        let lo: u64 = u64::from_le_bytes(b0);
        let hi: u64 = u64::from_le_bytes(b1);
        let block: u128 = (lo as u128) | ((hi as u128) << 64);
        a = a + block;
        a = a * r;
        off += 16;
    }
    a
}

fn main() {
    let mut buf: [u8; 256] = [0; 256];
    for i in 0..256usize {
        buf[i] = ((i.wrapping_mul(53).wrapping_add(17)) & 0xffusize) as u8;
    }
    let mut out: u64 = 0;
    for round in 0..5000u64 {
        let mac: u128 = poly_acc(&buf[0..256], 0x0ffffffc0fffffffu64.wrapping_add(round), 0x0ffffffc0ffffffcu64);
        out = out ^ (mac as u64) ^ ((mac >> 64) as u64);
    }
    println!("{}", out as u32);
}
