struct Holder {
    path: PathBuf,
}

fn main() -> i32 {
    let h = Holder { path: "a/b.rs".into() };
    let s: String = "xy".into();
    if h.path.to_string_lossy() == "a/b.rs" && s == "xy" {
        0
    } else {
        1
    }
}
