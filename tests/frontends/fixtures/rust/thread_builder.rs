fn main() -> i32 {
    use std::thread;
    let run = || { println!("ran"); 42 };
    let v = thread::Builder::new().stack_size(16 << 10).spawn(run).unwrap().join().unwrap();
    println!("v={}", v);
    0
}
