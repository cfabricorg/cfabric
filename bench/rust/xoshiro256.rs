// xoshiro256** PRNG exercising u64 rotate_left, wrapping_mul, and &mut [u64].
// Compatible with both CFabric Rust and rustc.

fn next_u64(s: &mut [u64]) -> u64 {
    let result: u64 = s[1].wrapping_mul(5u64).rotate_left(7).wrapping_mul(9u64);
    let t: u64 = s[1] << 17;
    s[2] = s[2] ^ s[0];
    s[3] = s[3] ^ s[1];
    s[1] = s[1] ^ s[2];
    s[0] = s[0] ^ s[3];
    s[2] = s[2] ^ t;
    s[3] = s[3].rotate_left(45);
    result
}

fn main() {
    let mut state: [u64; 4] = [
        0x123456789abcdef0u64,
        0x0fedcba987654321u64,
        0xdeadbeefcafebabeu64,
        0x0123456789abcdefu64,
    ];
    let mut acc: u64 = 0;
    for _i in 0..1000000u64 {
        acc = acc ^ next_u64(&mut state[0..4]);
    }
    println!("{}", acc as u32);
}
