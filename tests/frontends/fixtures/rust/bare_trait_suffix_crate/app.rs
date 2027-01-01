mod glob;
pub struct Error { pub value: i32 }
impl Error {
    pub fn get(&self) -> i32 { self.value }
}
fn read(r: Result<i32, Error>) -> i32 {
    match r {
        Ok(v) => v,
        Err(e) => e.get(),
    }
}
fn main() -> i32 {
    println!("{}", read(glob::make()));
    0
}
