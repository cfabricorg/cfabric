pub const FNV_OFFSET: u64 = 0xcbf29ce484222325;
pub const FNV_PRIME: u64 = 0x100000001b3;
pub const ITERS: u32 = 2000;

pub trait Hasher {
    fn write_byte(&mut self, b: u8);
    fn finish(&self) -> u64;
}

pub struct Fnv1a {
    state: u64,
}

impl Fnv1a {
    pub fn new() -> Fnv1a {
        Fnv1a { state: FNV_OFFSET }
    }
}

impl Hasher for Fnv1a {
    fn write_byte(&mut self, b: u8) {
        self.state = self.state ^ (b as u64);
        self.state = self.state * FNV_PRIME;
    }
    fn finish(&self) -> u64 {
        self.state
    }
}

fn hash_slice(data: &[u8]) -> u64 {
    let mut h = Fnv1a::new();
    let mut i: usize = 0;
    while i < data.len() {
        h.write_byte(data[i]);
        i += 1;
    }
    h.finish()
}

fn main() {
    let buf: [u8; 16] = [
        99, 102, 97, 98, 114, 105, 99, 45,
        114, 117, 115, 116, 45, 102, 110, 118,
    ];
    let mut acc: u64 = 0;
    let mut r: u32 = 0;
    while r < ITERS {
        acc = acc ^ (hash_slice(&buf) + (r as u64));
        r += 1;
    }
    println!("{}", acc);
}
