// Pure zero-crate Base64 encoder checksum benchmark.
// Exercises &[u8] slices, b"..." byte-string literals, and bitwise packing.

fn b64_encode_checksum(input: &[u8], table: &[u8]) -> u32 {
    let n: usize = input.len();
    let mut i: usize = 0;
    let mut h: u32 = 2166136261;
    while i < n {
        let b0: u32 = input[i] as u32;
        let b1: u32 = if i + 1 < n { input[i + 1] as u32 } else { 0 };
        let b2: u32 = if i + 2 < n { input[i + 2] as u32 } else { 0 };
        let triple: u32 = (b0 << 16) | (b1 << 8) | b2;

        let c0: u32 = table[((triple >> 18) & 63) as usize] as u32;
        let c1: u32 = table[((triple >> 12) & 63) as usize] as u32;
        let c2: u32 = if i + 1 < n { table[((triple >> 6) & 63) as usize] as u32 } else { 61 };
        let c3: u32 = if i + 2 < n { table[(triple & 63) as usize] as u32 } else { 61 };

        h = (h ^ c0) * 16777619;
        h = (h ^ c1) * 16777619;
        h = (h ^ c2) * 16777619;
        h = (h ^ c3) * 16777619;
        i += 3;
    }
    h
}

fn main() {
    let table: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let msg: &[u8] = b"CFabric Jenga Rust compiler compiles base64 cleanly with zero std!";
    let mut acc: u32 = 0;
    let mut r: u32 = 0;
    while r < 4000 {
        acc = acc + b64_encode_checksum(msg, table) + r;
        r += 1;
    }
    println!("{}", acc);
}
