use std::io;
fn g<R: io::Read>(r: &mut R) -> &mut dyn io::Read { r }
fn f(file: &mut std::fs::File) -> &mut dyn io::Read { g(file) }
fn main() {}
