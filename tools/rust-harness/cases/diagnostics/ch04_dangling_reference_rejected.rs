fn dangle() -> &String {
    let s = String::from("hello");
    &s
}
fn main() { let _r = dangle(); }
