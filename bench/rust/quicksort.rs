// In-place quicksort over a &mut [i32] slice using sub-slicing and .swap().
// Compatible with both CFabric Rust and rustc.

fn partition(a: &mut [i32], lo: usize, hi: usize) -> usize {
    let pivot: i32 = a[hi];
    let mut i: usize = lo;
    let mut j: usize = lo;
    while j < hi {
        if a[j] <= pivot {
            a.swap(i, j);
            i += 1;
        }
        j += 1;
    }
    a.swap(i, hi);
    i
}

fn quicksort(a: &mut [i32]) {
    let n: usize = a.len();
    if n <= 1 {
        return;
    }
    let p: usize = partition(a, 0, n - 1);
    if p > 1 {
        quicksort(&mut a[0..p]);
    }
    if p + 1 < n {
        quicksort(&mut a[p + 1..n]);
    }
}

fn checksum(a: &[i32]) -> u32 {
    let mut h: u32 = 2166136261u32;
    for i in 0..a.len() {
        h = (h ^ (a[i] as u32)).wrapping_mul(16777619u32);
    }
    h
}

fn main() {
    let mut data: [i32; 256] = [0; 256];
    let mut acc: u32 = 0;
    for round in 0..500u32 {
        let mut x: u32 = 0x12345678u32.wrapping_add(round.wrapping_mul(2654435761u32));
        for i in 0..256usize {
            x = x.wrapping_mul(1664525u32).wrapping_add(1013904223u32);
            data[i] = (x & 0x7fffu32) as i32;
        }
        quicksort(&mut data[0..256]);
        acc = acc.wrapping_add(checksum(&data[0..256]));
    }
    println!("{}", acc);
}
