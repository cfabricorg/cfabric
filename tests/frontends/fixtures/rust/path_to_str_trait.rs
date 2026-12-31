use std::path::Path;

trait ByteSlice {
    fn to_str(&self) -> Result<&str, ()>;
}

impl ByteSlice for [u8] {
    fn to_str(&self) -> Result<&str, ()> {
        Ok("")
    }
}

fn convert(path: &Path) -> Option<&str> {
    path.to_str()
}

fn main() {}
