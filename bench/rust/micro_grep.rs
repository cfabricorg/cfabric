pub const ITERS: u32 = 2000;

pub fn count_matches(haystack: &[u8], needle: &[u8]) -> u32 {
    let hlen: usize = haystack.len();
    let nlen: usize = needle.len();
    if nlen == 0 || nlen > hlen {
        return 0;
    }
    let mut hits: u32 = 0;
    let mut i: usize = 0;
    while i + nlen <= hlen {
        let mut ok: bool = true;
        let mut j: usize = 0;
        while j < nlen {
            if haystack[i + j] != needle[j] {
                ok = false;
                break;
            }
            j += 1;
        }
        if ok {
            hits += 1;
        }
        i += 1;
    }
    hits
}

fn main() {
    let text: &[u8] = b"rust ripgrep rust compiler rust verilog rust cfabric rust jenga";
    let pat: &[u8] = b"rust";
    let mut total: u32 = 0;
    let mut r: u32 = 0;
    while r < ITERS {
        total += count_matches(text, pat);
        r += 1;
    }
    println!("{}", total);
}
