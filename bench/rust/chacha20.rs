const BLOCKS: u32 = 250000;

fn rotl32(v: u32, n: u32) -> u32 {
    (v << n) | (v >> (32 - n))
}

struct Quarter {
    a: u32,
    b: u32,
    c: u32,
    d: u32,
}

impl Quarter {
    fn round(&mut self) {
        self.a += self.b;
        self.d = rotl32(self.d ^ self.a, 16);
        self.c += self.d;
        self.b = rotl32(self.b ^ self.c, 12);
        self.a += self.b;
        self.d = rotl32(self.d ^ self.a, 8);
        self.c += self.d;
        self.b = rotl32(self.b ^ self.c, 7);
    }
}

fn chacha_block(counter: u32) -> u32 {
    let mut s: [u32; 16] = [
        0x61707865, 0x3320646e, 0x79622d32, 0x6b206574,
        0x03020100, 0x07060504, 0x0b0a0908, 0x0f0e0d0c,
        0x13121110, 0x17161514, 0x1b1a1918, 0x1f1e1d1c,
        counter,    0x09000000, 0x4a000000, 0x00000000,
    ];
    let mut i: usize = 0;
    while i < 10 {
        let mut q = Quarter { a: s[0], b: s[4], c: s[8], d: s[12] };
        q.round();
        s[0] = q.a; s[4] = q.b; s[8] = q.c; s[12] = q.d;

        q = Quarter { a: s[1], b: s[5], c: s[9], d: s[13] };
        q.round();
        s[1] = q.a; s[5] = q.b; s[9] = q.c; s[13] = q.d;

        q = Quarter { a: s[2], b: s[6], c: s[10], d: s[14] };
        q.round();
        s[2] = q.a; s[6] = q.b; s[10] = q.c; s[14] = q.d;

        q = Quarter { a: s[3], b: s[7], c: s[11], d: s[15] };
        q.round();
        s[3] = q.a; s[7] = q.b; s[11] = q.c; s[15] = q.d;

        q = Quarter { a: s[0], b: s[5], c: s[10], d: s[15] };
        q.round();
        s[0] = q.a; s[5] = q.b; s[10] = q.c; s[15] = q.d;

        q = Quarter { a: s[1], b: s[6], c: s[11], d: s[12] };
        q.round();
        s[1] = q.a; s[6] = q.b; s[11] = q.c; s[12] = q.d;

        q = Quarter { a: s[2], b: s[7], c: s[8], d: s[13] };
        q.round();
        s[2] = q.a; s[7] = q.b; s[8] = q.c; s[13] = q.d;

        q = Quarter { a: s[3], b: s[4], c: s[9], d: s[14] };
        q.round();
        s[3] = q.a; s[4] = q.b; s[9] = q.c; s[14] = q.d;

        i += 1;
    }
    s[0] ^ s[5] ^ s[10] ^ s[15]
}

fn main() {
    let mut acc: u32 = 0;
    let mut c: u32 = 0;
    while c < BLOCKS {
        acc = acc ^ chacha_block(c);
        c += 1;
    }
    println!("{}", acc);
}
