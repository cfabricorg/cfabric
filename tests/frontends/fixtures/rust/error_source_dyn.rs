use std::error::Error;
use std::io;

fn f(err: io::Error) -> Option<&(dyn Error + 'static)> {
    err.source()
}

fn main() {}
