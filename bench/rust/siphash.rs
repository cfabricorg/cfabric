// SipHash-2-4 kernel using u64::from_le_bytes, wrapping_add, and rotate_left.
// Compatible with both CFabric Rust and rustc.

fn sipround(v0: &mut [u64]) {
    v0[0] = v0[0].wrapping_add(v0[1]);
    v0[1] = v0[1].rotate_left(13);
    v0[1] = v0[1] ^ v0[0];
    v0[0] = v0[0].rotate_left(32);
    v0[2] = v0[2].wrapping_add(v0[3]);
    v0[3] = v0[3].rotate_left(16);
    v0[3] = v0[3] ^ v0[2];
    v0[0] = v0[0].wrapping_add(v0[3]);
    v0[3] = v0[3].rotate_left(21);
    v0[3] = v0[3] ^ v0[0];
    v0[2] = v0[2].wrapping_add(v0[1]);
    v0[1] = v0[1].rotate_left(17);
    v0[1] = v0[1] ^ v0[2];
    v0[2] = v0[2].rotate_left(32);
}

fn siphash24(data: &[u8], k0: u64, k1: u64) -> u64 {
    let mut v: [u64; 4] = [
        k0 ^ 0x736f6d6570736575u64,
        k1 ^ 0x646f72616e646f6du64,
        k0 ^ 0x6c7967656e657261u64,
        k1 ^ 0x7465646279746573u64,
    ];
    let n: usize = data.len();
    let mut off: usize = 0;
    while off + 8 <= n {
        let blk: [u8; 8] = [
            data[off], data[off + 1], data[off + 2], data[off + 3],
            data[off + 4], data[off + 5], data[off + 6], data[off + 7],
        ];
        let m: u64 = u64::from_le_bytes(blk);
        v[3] = v[3] ^ m;
        sipround(&mut v[0..4]);
        sipround(&mut v[0..4]);
        v[0] = v[0] ^ m;
        off += 8;
    }
    let last: u64 = (n as u64) << 56;
    v[3] = v[3] ^ last;
    sipround(&mut v[0..4]);
    sipround(&mut v[0..4]);
    v[0] = v[0] ^ last;
    v[2] = v[2] ^ 0xffu64;
    sipround(&mut v[0..4]);
    sipround(&mut v[0..4]);
    sipround(&mut v[0..4]);
    sipround(&mut v[0..4]);
    v[0] ^ v[1] ^ v[2] ^ v[3]
}

fn main() {
    let mut buf: [u8; 256] = [0; 256];
    for i in 0..256usize {
        buf[i] = ((i.wrapping_mul(29).wrapping_add(7)) & 0xffusize) as u8;
    }
    let mut acc: u64 = 0;
    for round in 0..10000u64 {
        acc = acc ^ siphash24(&buf[0..256], 0x0706050403020100u64.wrapping_add(round), 0x0f0e0d0c0b0a0908u64);
    }
    println!("{}", acc as u32);
}
