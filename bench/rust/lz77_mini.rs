// Mini LZ77 sliding-window matcher exercising generic Opt<T>, match destructuring,
// slices (&[u8]), byte-string literals, and capturing closures. Zero std/crates.

enum Opt<T> {
    None,
    Some(T),
}

fn find_match(data: &[u8], pos: i32, window: i32) -> Opt<i32> {
    let n: i32 = data.len() as i32;
    if pos + 3 > n {
        return Opt::<i32>::None;
    }
    let start: i32 = if pos > window { pos - window } else { 0 };
    let mut j: i32 = start;
    while j < pos {
        if data[j as usize] == data[pos as usize]
            && data[(j + 1) as usize] == data[(pos + 1) as usize]
            && data[(j + 2) as usize] == data[(pos + 2) as usize]
        {
            return Opt::<i32>::Some(pos - j);
        }
        j += 1;
    }
    Opt::<i32>::None
}

fn encode_step(data: &[u8], pos: i32, window: i32) -> Opt<i32> {
    let m: Opt<i32> = find_match(data, pos, window);
    match m {
        Opt::<i32>::Some(d) => Opt::<i32>::Some(d),
        Opt::<i32>::None => Opt::<i32>::None,
    }
}

fn unwrap_or(o: Opt<i32>, d: i32) -> i32 {
    match o {
        Opt::<i32>::Some(v) => v,
        Opt::<i32>::None => d,
    }
}

fn main() {
    let data: &[u8] = b"abcabcabcdabcdabcabcabcdabcdabcabcabcd";
    let scale: i32 = 3;
    let weight = |x: i32| -> i32 { x * scale + 1 };
    let mut checksum: i32 = 0;
    let mut iter: i32 = 0;
    while iter < 5000 {
        let mut pos: i32 = 0;
        let n: i32 = data.len() as i32;
        while pos < n {
            let d: i32 = unwrap_or(encode_step(data, pos, 16), 0);
            if d > 0 {
                checksum += weight(d);
            } else {
                checksum += data[pos as usize] as i32;
            }
            pos += 1;
        }
        iter += 1;
    }
    println!("{}", checksum);
}
