trait to_str { fn to_string_(&self) -> String; }
impl to_str for isize { fn to_string_(&self) -> String { self.to_string() } }
trait map<T> {
    fn map<U, F>(&self, f: F) -> Vec<U> where F: FnMut(&T) -> U;
}
impl<T> map<T> for Vec<T> {
    fn map<U, F>(&self, mut f: F) -> Vec<U> where F: FnMut(&T) -> U {
        let mut r = Vec::new();
        for i in self { r.push(f(i)); }
        r
    }
}
fn bar(x: Vec<isize>) -> Vec<String> { x.map(|e| e.to_string_()) }
fn main() -> i32 {
    let r = bar(vec!(4, 5));
    println!("{} {}", r[0], r[1]);
    0
}
