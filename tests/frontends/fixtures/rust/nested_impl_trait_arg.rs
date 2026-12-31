use std::ffi::OsString;

fn count_items(rawargs: impl IntoIterator<Item = impl Into<OsString>>) -> usize {
    let mut n = 0usize;
    for _x in rawargs {
        n += 1;
    }
    n
}

fn main() -> i32 {
    if count_items(["a", "b", "c"]) == 3 { 0 } else { 1 }
}
