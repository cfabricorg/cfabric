#[hw]
fn sum_squares(n: i64) -> i64 {
    let mut acc: i64 = 0;
    for i in 1..n {
        acc += i * i;
    }
    return acc;
}

fn main() -> i32 {
    let r: i64 = sum_squares(11);
    println!("{}", r);
    return 0;
}
