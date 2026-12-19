//! Fixed-buffer encoders used by the cfpkg demo workspace.

#[cfg(feature = "base64")]
pub fn base64_encoded_len(input_len: usize) -> usize {
    ((input_len + 2) / 3) * 4
}

#[cfg(feature = "base64")]
pub fn base64_encode(input: &[u8], out: &mut [u8]) -> usize {
    let table: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let n: usize = input.len();
    let mut i: usize = 0;
    let mut o: usize = 0;
    while i < n {
        let b0: u32 = input[i] as u32;
        let b1: u32 = if i + 1 < n { input[i + 1] as u32 } else { 0 };
        let b2: u32 = if i + 2 < n { input[i + 2] as u32 } else { 0 };
        let triple: u32 = (b0 << 16) | (b1 << 8) | b2;
        out[o] = table[((triple >> 18) & 63) as usize];
        o += 1;
        out[o] = table[((triple >> 12) & 63) as usize];
        o += 1;
        out[o] = if i + 1 < n {
            table[((triple >> 6) & 63) as usize]
        } else {
            b'='
        };
        o += 1;
        out[o] = if i + 2 < n {
            table[(triple & 63) as usize]
        } else {
            b'='
        };
        o += 1;
        i += 3;
    }
    o
}

#[cfg(feature = "lz77")]
pub fn find_match(data: &[u8], pos: usize, window: usize) -> Option<usize> {
    if pos + 3 > data.len() {
        return Option::<usize>::None;
    }
    let start: usize = if pos > window { pos - window } else { 0 };
    let mut j: usize = start;
    while j < pos {
        if data[j] == data[pos]
            && data[j + 1] == data[pos + 1]
            && data[j + 2] == data[pos + 2]
        {
            return Option::<usize>::Some(pos - j);
        }
        j += 1;
    }
    Option::<usize>::None
}

#[cfg(feature = "lz77")]
pub fn lz77_match_sum(data: &[u8]) -> i32 {
    let n: i32 = data.len() as i32;
    let mut total: i32 = 0;
    let mut pos: i32 = 0;
    while pos < n {
        let found: usize = match find_match(data, pos as usize, 16) {
            Option::<usize>::Some(distance) => distance,
            Option::<usize>::None => 0,
        };
        total += found as i32;
        pos += 1;
    }
    total
}

#[cfg(all(test, feature = "base64"))]
#[test]
fn base64_vector() {
    let input: &[u8] = b"123456789";
    let mut out: [u8; 16] = [0; 16];
    let n: usize = base64_encode(input, &mut out);
    assert_eq!(n, 12);
    assert_eq!(out[0], b'M');
    assert_eq!(out[1], b'T');
    assert_eq!(out[2], b'I');
    assert_eq!(out[3], b'z');
    assert_eq!(out[4], b'N');
    assert_eq!(out[5], b'D');
    assert_eq!(out[6], b'U');
    assert_eq!(out[7], b'2');
    assert_eq!(out[8], b'N');
    assert_eq!(out[9], b'z');
    assert_eq!(out[10], b'g');
    assert_eq!(out[11], b'5');
}

#[cfg(all(test, feature = "lz77"))]
#[test]
fn lz77_vectors() {
    let data: &[u8] = b"abcabcabcdabcdabcabcabcdabcdabcabcabcd";
    assert_eq!(lz77_match_sum(data), 345);
    assert_eq!(find_match(data, 3, 16).unwrap(), 3);
    assert!(find_match(data, 1, 16).is_none());
}
