struct Item {
    s: String,
}

fn touch<T>(_x: T) {}

fn main() -> i32 {
    let mut items: Vec<Item> = Vec::new();
    items.push(Item { s: String::from("x") });
    let n = items
        .iter()
        .map(|it| {
            touch(it);
            it.s.len()
        })
        .count();
    if n == 1 { 0 } else { 1 }
}
