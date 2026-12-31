use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
struct W { a: Arc<AtomicUsize> }
impl W {
  fn deactivate(&self) -> usize {
    self.a.fetch_sub(1, Ordering::Acquire) - 1
  }
}
fn main(){}
