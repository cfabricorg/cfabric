struct Gen;
struct TestResult { status: i32 }
trait Arbitrary { fn arbitrary(&self, g: &mut Gen) -> i32; }
trait Testable { fn result(&self, g: &mut Gen) -> TestResult; }
impl Arbitrary for () { fn arbitrary(&self, _: &mut Gen) -> i32 { 0 } }
impl Testable for () { fn result(&self, _: &mut Gen) -> TestResult { TestResult { status: 1 } } }
impl<A: Testable, E> Testable for Result<A, E> {
    fn result(&self, g: &mut Gen) -> TestResult {
        match *self {
            Ok(ref r) => r.result(g),
            Err(_) => TestResult { status: 99 },
        }
    }
}
fn main() -> i32 {
    let x: &() = &();
    let mut g = Gen;
    println!("direct={}", x.result(&mut g).status);
    let r: Result<(), i32> = Ok(());
    println!("viaresult={}", r.result(&mut g).status);
    0
}
