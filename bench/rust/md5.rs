// Pure zero-crate MD5-like 64-round compression checksum benchmark.
// Exercises u32 rotate-left, [u32; 16] message arrays, and 4 round functions.

fn rotl32(x: u32, n: u32) -> u32 {
    (x << n) | (x >> (32 - n))
}

fn md5_block(seed: u32) -> u32 {
    let mut m: [u32; 16] = [0; 16];
    let mut i: usize = 0;
    while i < 16 {
        m[i] = seed ^ ((i as u32) * 0x04030201);
        i += 1;
    }

    let k: [u32; 64] = [
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
        0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
        0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
        0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
        0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
        0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
        0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
    ];

    let mut a: u32 = 0x67452301;
    let mut b: u32 = 0xefcdab89;
    let mut c: u32 = 0x98badcfe;
    let mut d: u32 = 0x10325476;

    let mut r: usize = 0;
    while r < 64 {
        let mut f: u32 = 0;
        let mut g: usize = 0;
        let mut s: u32 = 0;
        if r < 16 {
            f = (b & c) | ((!b) & d);
            g = r;
            let rem: usize = r & 3;
            s = if rem == 0 { 7 } else if rem == 1 { 12 } else if rem == 2 { 17 } else { 22 };
        } else if r < 32 {
            f = (d & b) | ((!d) & c);
            g = (5 * r + 1) & 15;
            let rem: usize = r & 3;
            s = if rem == 0 { 5 } else if rem == 1 { 9 } else if rem == 2 { 14 } else { 20 };
        } else if r < 48 {
            f = b ^ c ^ d;
            g = (3 * r + 5) & 15;
            let rem: usize = r & 3;
            s = if rem == 0 { 4 } else if rem == 1 { 11 } else if rem == 2 { 16 } else { 23 };
        } else {
            f = c ^ (b | (!d));
            g = (7 * r) & 15;
            let rem: usize = r & 3;
            s = if rem == 0 { 6 } else if rem == 1 { 10 } else if rem == 2 { 15 } else { 21 };
        }
        let temp: u32 = d;
        d = c;
        c = b;
        b = b + rotl32(a + f + k[r] + m[g], s);
        a = temp;
        r += 1;
    }

    (0x67452301 + a) ^ (0xefcdab89 + b) ^ (0x98badcfe + c) ^ (0x10325476 + d)
}

fn main() {
    let mut acc: u32 = 0;
    let mut iter: u32 = 0;
    while iter < 15000 {
        acc ^= md5_block(iter + acc);
        iter += 1;
    }
    println!("{}", acc);
}
