fn main() -> i32 {
    let mut arr: [i32; 3] = [10, 20, 32];
    let s: &mut [i32] = &mut arr;
    s.swap(0, 2);
    let first: Option<i32> = s.first();
    let last: Option<i32> = s.last();
    println!("{}", first.unwrap() + last.unwrap());
    println!("{} {}", s.first().unwrap(), s.last().unwrap());
    0
}
