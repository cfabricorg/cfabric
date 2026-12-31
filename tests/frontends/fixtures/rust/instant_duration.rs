use std::time::{Duration, Instant};

fn main() -> i32 {
    let t0 = Instant::now();
    let d = t0.elapsed();
    let d2 = t0.duration_since(t0);
    let step = Duration::from_secs(1);
    let later = t0.checked_add(step);
    let secs = d2.as_secs();
    let zero = d2.is_zero();
    let total = d.as_secs() + secs;
    let ok = match later {
        Some(_) => true,
        None => false,
    };
    if zero && ok && total >= 0 { 0 } else { 1 }
}
