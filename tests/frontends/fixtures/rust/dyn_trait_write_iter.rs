trait Writer { fn write(&mut self, b: &[u8]) -> Result<usize, ()>; }
struct S;
impl Writer for S {
    fn write(&mut self, b: &[u8]) -> Result<usize, ()> { Ok(b.len()) }
}
fn foo(a: &mut Writer) {
    let r: Result<usize, ()> = a.write(&[1, 2, 3]);
    println!("{}", r.unwrap());
}
fn main() -> i32 {
    let mut s = S;
    foo(&mut s);
    let b: Box<Iterator<Item=i32>> = Box::new(vec![1, 2, 3].into_iter());
    let mut sum = 0;
    for x in b { sum += x; }
    println!("{}", sum);
    0
}
