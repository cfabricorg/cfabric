fn last_or_sum(xs: &[u8]) -> u8 {
    let mut acc = 0u8;
    if let Some(&last) = xs.last() {
        acc = last;
    }
    for b in xs.iter().rev().copied().skip(1) {
        acc = acc.wrapping_add(b);
    }
    acc
}

fn main() -> i32 {
    last_or_sum(&[1, 2, 3]) as i32
}
