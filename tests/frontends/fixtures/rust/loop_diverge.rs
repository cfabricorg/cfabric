use std::ffi::OsStr;
use std::path::Path;
fn memrchr(n: u8, h: &[u8]) -> Option<usize> { let _ = (n,h); None }
#[inline]
fn parent_key(relative: &Path) -> Option<&OsStr> {
    #[cfg(unix)]
    {
        let bytes = relative.as_os_str().as_bytes();
        let slash = memrchr(b'/', bytes)?;
        let name = &bytes[slash + 1..];
        if name.is_empty() || name == b"." || name == b".." {
            return None;
        }
        let mut parent = &bytes[..slash];
        loop {
            match parent.last() {
                Some(b'/') => parent = &parent[..parent.len() - 1],
                Some(b'.') if parent.ends_with(b"/.") => {
                    parent = &parent[..parent.len() - 2];
                }
                _ => return Some(OsStr::from_bytes(parent)),
            }
        }
    }
    #[cfg(not(unix))]
    {
        None
    }
}
fn main(){ let _ = parent_key(Path::new("a/b")); }
