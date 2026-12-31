struct Item {
    x: i64,
}

impl Item {
    fn get(&self) -> i64 {
        self.x
    }
}

fn main() -> i32 {
    let v = vec![Item { x: 42 }];
    let mut it = v.into_iter().peekable();
    let n = it.peek().map(|p| p.get()).unwrap_or(0);
    if n == 42 { 0 } else { 1 }
}
