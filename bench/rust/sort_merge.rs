// Merge Sort (top-down O(n log n) stable sort) — Rust port of
// examples/c/sort_merge.c: 100,000 pseudo-random i32 values plus the
// 4,096-record stability check, same output.

#[derive(Clone, Copy)]
struct Record {
    key: i32,
    orig_idx: i32,
}

fn merge_i32(a: &mut [i32], tmp: &mut [i32], lo: usize, mid: usize, hi: usize) {
    let mut i = lo;
    let mut j = mid;
    let mut k = lo;
    while i < mid && j < hi {
        if a[i] <= a[j] {
            tmp[k] = a[i];
            i += 1;
        } else {
            tmp[k] = a[j];
            j += 1;
        }
        k += 1;
    }
    while i < mid {
        tmp[k] = a[i];
        i += 1;
        k += 1;
    }
    while j < hi {
        tmp[k] = a[j];
        j += 1;
        k += 1;
    }
    let mut p = lo;
    while p < hi {
        a[p] = tmp[p];
        p += 1;
    }
}

fn mergesort_i32_rec(a: &mut [i32], tmp: &mut [i32], lo: usize, hi: usize) {
    if hi - lo <= 16 {
        let mut i = lo + 1;
        while i < hi {
            let v = a[i];
            let mut j = i;
            while j > lo && a[j - 1] > v {
                a[j] = a[j - 1];
                j -= 1;
            }
            a[j] = v;
            i += 1;
        }
        return;
    }
    let mid = lo + ((hi - lo) >> 1);
    mergesort_i32_rec(a, tmp, lo, mid);
    mergesort_i32_rec(a, tmp, mid, hi);
    if a[mid - 1] <= a[mid] { return; } // already ordered
    merge_i32(a, tmp, lo, mid, hi);
}

fn merge_records(a: &mut [Record], tmp: &mut [Record], lo: usize, mid: usize, hi: usize) {
    let mut i = lo;
    let mut j = mid;
    let mut k = lo;
    while i < mid && j < hi {
        // <= preserves left-before-right order for equal keys (stability!)
        if a[i].key <= a[j].key {
            tmp[k].key = a[i].key;
            tmp[k].orig_idx = a[i].orig_idx;
            k += 1;
            i += 1;
        } else {
            tmp[k].key = a[j].key;
            tmp[k].orig_idx = a[j].orig_idx;
            k += 1;
            j += 1;
        }
    }
    while i < mid {
        tmp[k].key = a[i].key;
        tmp[k].orig_idx = a[i].orig_idx;
        k += 1;
        i += 1;
    }
    while j < hi {
        tmp[k].key = a[j].key;
        tmp[k].orig_idx = a[j].orig_idx;
        k += 1;
        j += 1;
    }
    let mut p = lo;
    while p < hi {
        a[p].key = tmp[p].key;
        a[p].orig_idx = tmp[p].orig_idx;
        p += 1;
    }
}

fn mergesort_records(a: &mut [Record], tmp: &mut [Record], lo: usize, hi: usize) {
    if hi - lo <= 1 { return; }
    let mid = lo + ((hi - lo) >> 1);
    mergesort_records(a, tmp, lo, mid);
    mergesort_records(a, tmp, mid, hi);
    merge_records(a, tmp, lo, mid, hi);
}

fn main() {
    // --- 1. Performance test: 100,000 pseudo-random int32 values ---
    let n: usize = 100000;
    let mut a: Vec<i32> = vec![0i32; n];
    let mut tmp: Vec<i32> = vec![0i32; n];

    let mut rng: u32 = 0x12345678u32;
    let mut xor_before: u32 = 0;
    let mut i: usize = 0;
    while i < n {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        let v = rng as i32;
        a[i] = v;
        xor_before ^= v as u32;
        i += 1;
    }

    mergesort_i32_rec(&mut a, &mut tmp, 0, n);

    let mut sorted: i32 = 1;
    let mut xor_after: u32 = a[0] as u32;
    let mut hash: u64 = (a[0] as u32) as u64;
    i = 1;
    while i < n {
        if a[i - 1] > a[i] { sorted = 0; }
        xor_after ^= a[i] as u32;
        hash = hash.wrapping_mul(31u64).wrapping_add((a[i] as u32) as u64);
        i += 1;
    }
    let permutation_ok: i32 = if xor_before == xor_after { 1 } else { 0 };
    println!("Merge Sort (N={}): sorted={} permutation_ok={} min={} max={} hash={}",
             n, sorted, permutation_ok, a[0], a[n - 1], hash);

    // --- 2. Stability test: 4,096 records with only 32 distinct keys ---
    let m: usize = 4096;
    let mut rec: Vec<Record> = vec![Record { key: 0, orig_idx: 0 }; m];
    let mut rtmp: Vec<Record> = vec![Record { key: 0, orig_idx: 0 }; m];
    rng = 0xDEADBEEFu32;
    i = 0;
    while i < m {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        rec[i].key = (rng & 31u32) as i32;
        rec[i].orig_idx = i as i32;
        i += 1;
    }

    mergesort_records(&mut rec, &mut rtmp, 0, m);

    let mut stable: i32 = 1;
    i = 1;
    while i < m {
        if rec[i - 1].key > rec[i].key { stable = 0; }
        if rec[i - 1].key == rec[i].key && rec[i - 1].orig_idx >= rec[i].orig_idx {
            stable = 0;
        }
        i += 1;
    }
    println!("Merge Sort Stability (M={}, 32 keys): stable={}", m, stable);
}
