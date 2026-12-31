use std::sync::Arc;
use std::cmp::Ordering;
struct Stealer<T> { x: i32, _p: std::marker::PhantomData<T> }
impl<T> Clone for Stealer<T> { fn clone(&self) -> Self { Stealer { x: self.x, _p: std::marker::PhantomData } } }
enum Message { A, B }
struct Stack { index: usize, stealers: Arc<[Stealer<Message>]> }
impl Stack {
  fn steal(&self) -> Option<Message> {
    let (left, right) = self.stealers.split_at(self.index);
    let right = &right[1..];
    right.iter().chain(left.iter()).map(|s| s.x).find_map(|s| Some(Message::A))
  }
}
fn main(){}
