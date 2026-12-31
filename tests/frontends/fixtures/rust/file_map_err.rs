use std::fs::File;
use std::io;
use std::path::Path;
trait Sink { type Error; fn error_io(e: io::Error) -> Self::Error; }
struct Searcher;
impl Searcher {
    fn search<P: AsRef<Path>, S: Sink>(&mut self, path: P) -> Result<(), S::Error> {
        let path = path.as_ref();
        let file = File::open(path).map_err(S::Error::error_io)?;
        let _ = file;
        Ok(())
    }
}
struct MySink;
impl Sink for MySink {
    type Error = io::Error;
    fn error_io(e: io::Error) -> io::Error { e }
}
fn main() {
    let mut s = Searcher;
    let _ = s.search::<&Path, MySink>(Path::new("x"));
}
