// Little/big-endian binary packet codec exercising u32::from_le_bytes,
// swap_bytes, Option<T>, ?, match guards, and saturating arithmetic.
// Compatible with both CFabric Rust and rustc.

fn decode_frame(buf: &[u8], off: usize) -> Option<u32> {
    if off + 8 > buf.len() {
        return Option::<u32>::None;
    }
    let b0: [u8; 4] = [buf[off], buf[off + 1], buf[off + 2], buf[off + 3]];
    let b1: [u8; 4] = [buf[off + 4], buf[off + 5], buf[off + 6], buf[off + 7]];
    let hdr: u32 = u32::from_le_bytes(b0);
    let val: u32 = u32::from_be_bytes(b1);
    let tag: u32 = hdr & 0xffu32;
    let out: u32 = match tag {
        _ if tag == 0x5au32 => val.swap_bytes(),
        _ if tag < 128u32 => val.wrapping_add(hdr),
        _ => val ^ hdr,
    };
    Option::<u32>::Some(out)
}

fn process_stream(buf: &[u8], count: usize) -> Option<u32> {
    let mut acc: u32 = 0;
    for i in 0..count {
        let v: u32 = decode_frame(buf, i * 8)?;
        acc = acc.wrapping_add(v.rotate_left(7));
    }
    Option::<u32>::Some(acc)
}

fn main() {
    let mut buf: [u8; 512] = [0; 512];
    for i in 0..512usize {
        buf[i] = ((i.wrapping_mul(37).wrapping_add(13)) & 0xffusize) as u8;
    }
    let mut total: u32 = 0;
    for _round in 0..20000u32 {
        let s: Option<u32> = process_stream(&buf[0..512], 64);
        total = total.wrapping_add(s.unwrap_or(0));
    }
    println!("{}", total);
}
