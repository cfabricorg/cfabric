use std::path::{Path, PathBuf};

struct DirEntry {
    p: PathBuf,
}

impl DirEntry {
    fn path(&self) -> &Path {
        &self.p
    }
}

struct Error {
    p: PathBuf,
}

impl Error {
    fn with_path<P: AsRef<Path>>(self, path: P) -> Error {
        Error { p: path.as_ref().to_path_buf() }
    }
}

fn check(e: &DirEntry) -> Error {
    Error { p: PathBuf::from("x") }.with_path(e.path())
}

fn main() {
    let e = DirEntry { p: PathBuf::from("y") };
    let _ = check(&e);
}
