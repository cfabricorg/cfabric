// Quick Sort (in-place Hoare partition + median-of-3 pivot) — Rust port of
// examples/c/sort_quick.c: same 100,000-element random, presorted and
// heavy-duplicate cases and same hashes.

fn median3(a: i32, b: i32, c: i32) -> i32 {
    if a < b {
        if b < c { return b; }
        return if a < c { c } else { a };
    } else {
        if a < c { return a; }
        return if b < c { c } else { b };
    }
}

fn quicksort_i32(a: &mut [i32], lo: usize, hi: usize) {
    let mut lo = lo;
    let mut hi = hi;
    while hi - lo > 16 {
        let mid = lo + ((hi - lo) >> 1);
        let pivot = median3(a[lo], a[mid], a[hi - 1]);

        let mut i = lo;
        let mut j = hi - 1;
        loop {
            while a[i] < pivot { i += 1; }
            while a[j] > pivot { j -= 1; }
            if i >= j { break; }
            let t = a[i];
            a[i] = a[j];
            a[j] = t;
            i += 1;
            j -= 1;
        }

        // Recurse on smaller half, loop on larger half -> guaranteed O(log n) stack
        let split = j + 1;
        if split - lo < hi - split {
            quicksort_i32(a, lo, split);
            lo = split;
        } else {
            quicksort_i32(a, split, hi);
            hi = split;
        }
    }

    // Insertion sort finish for small partitions (<= 16 elements)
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
}

fn verify_sorted(a: &[i32], n: usize, expected_xor: u32, out_hash: &mut u64) -> i32 {
    let mut ok: i32 = 1;
    let mut x: u32 = a[0] as u32;
    let mut h: u64 = (a[0] as u32) as u64;
    let mut i: usize = 1;
    while i < n {
        if a[i - 1] > a[i] { ok = 0; }
        x ^= a[i] as u32;
        h = h.wrapping_mul(31u64).wrapping_add((a[i] as u32) as u64);
        i += 1;
    }
    *out_hash = h;
    if x == expected_xor { ok } else { 0 }
}

fn main() {
    let n: usize = 100000;
    let mut a: Vec<i32> = vec![0i32; n];

    // --- 1. Pseudo-random distribution ---
    let mut rng: u32 = 0x12345678u32;
    let mut xor_r: u32 = 0;
    let mut i: usize = 0;
    while i < n {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        a[i] = rng as i32;
        xor_r ^= a[i] as u32;
        i += 1;
    }
    quicksort_i32(&mut a, 0, n);
    let mut h_rand: u64 = 0;
    let ok_rand = verify_sorted(&a, n, xor_r, &mut h_rand);
    println!("Quick Sort Random     (N={}): ok={} min={} max={} hash={}",
             n, ok_rand, a[0], a[n - 1], h_rand);

    // --- 2. Already-sorted input (adversarial for naive pivot) ---
    let mut xor_s: u32 = 0;
    i = 0;
    while i < n {
        a[i] = (i as i32) - 50000;
        xor_s ^= a[i] as u32;
        i += 1;
    }
    quicksort_i32(&mut a, 0, n);
    let mut h_sorted: u64 = 0;
    let ok_sorted = verify_sorted(&a, n, xor_s, &mut h_sorted);
    println!("Quick Sort Presorted  (N={}): ok={} hash={}",
             n, ok_sorted, h_sorted);

    // --- 3. Heavy duplicates (16 distinct keys; adversarial for Lomuto partition) ---
    rng = 0xCAFEBABEu32;
    let mut xor_d: u32 = 0;
    i = 0;
    while i < n {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        a[i] = (rng & 15u32) as i32;
        xor_d ^= a[i] as u32;
        i += 1;
    }
    quicksort_i32(&mut a, 0, n);
    let mut h_dup: u64 = 0;
    let ok_dup = verify_sorted(&a, n, xor_d, &mut h_dup);
    println!("Quick Sort Duplicates (N={}): ok={} hash={}",
             n, ok_dup, h_dup);
}
