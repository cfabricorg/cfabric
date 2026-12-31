enum Message { A, B }
enum Steal<T> { Empty, Success(T), Retry }
impl<T> Steal<T> {
  fn success(self) -> Option<T> {
    match self {
      Steal::Success(res) => Some(res),
      _ => None,
    }
  }
}
fn f(v: Vec<Steal<Message>>) -> Option<Message> {
  v.into_iter().map(|s| s).find_map(|s| s.success())
}
fn main(){}
