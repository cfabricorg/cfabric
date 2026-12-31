use std::io;
enum S { B(io::BufWriter<io::Stdout>), A(io::Stdout) }
fn f() -> S {
    let w = io::BufWriter::new(io::stdout());
    S::B(w)
}
fn main(){}
