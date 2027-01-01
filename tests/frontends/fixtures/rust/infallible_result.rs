struct Gen;
struct TestResult { status: i32 }
trait Testable: 'static { fn result(&self, g: &mut Gen) -> TestResult; }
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
    let mut g = Gen;
    let x: &() = &();
    println!("direct={}", x.result(&mut g).status);
    let r: Result<(), std::convert::Infallible> = Ok(());
    println!("viaresult={}", r.result(&mut g).status);
    0
}
