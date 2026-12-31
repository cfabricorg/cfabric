fn sum_dyn(it: &mut dyn Iterator<Item = i32>) -> i32 {
    let mut s = 0;
    for v in it {
        s += v;
    }
    s
}

fn main() -> i32 {
    let mut v = vec![1, 2, 3, 4];
    let s = sum_dyn(&mut v.into_iter());
    let mut v2 = vec![1, 2, 3, 4];
    let last = v2.into_iter().last();
    let lv = match last {
        Some(x) => x,
        None => 0,
    };
    if s == 10 && lv == 4 { 0 } else { 1 }
}
