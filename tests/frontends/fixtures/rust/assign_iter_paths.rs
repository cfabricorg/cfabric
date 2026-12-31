use std::path::{Path, PathBuf};
struct W { paths: std::vec::IntoIter<PathBuf>, x: i32 }
impl W {
  fn visit(mut self) {
    let mut paths = Vec::new().into_iter();
    paths = self.paths;
    for path in paths {
      if path == Path::new("-") { self.x = 1; }
    }
  }
}
fn main(){}
