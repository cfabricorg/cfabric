enum Steal<T> {
    Empty,
    Success(T),
    Retry,
}

impl<T> Steal<T> {
    fn success(self) -> Option<T> {
        match self {
            Steal::Success(x) => Some(x),
            _ => None,
        }
    }
}

fn main() -> i32 {
    let a = [Steal::Success(3), Steal::Empty, Steal::Retry];
    let r = a.into_iter().map(|s| s).find_map(|s| s.success());
    match r {
        Some(v) if v == 3 => 0,
        _ => 1,
    }
}
