enum PR<T> {
    Sp,
    Ok(T),
    Err(i64),
}

impl<T> PR<T> {
    fn and_then<U>(self, mut then: impl FnMut(T) -> PR<U>) -> PR<U> {
        match self {
            PR::Sp => PR::Sp,
            PR::Ok(t) => then(t),
            PR::Err(e) => PR::Err(e),
        }
    }
}

fn parse_low() -> PR<i64> {
    PR::Ok(41)
}

fn dummy1() -> PR<i64> {
    let f = |x: i64| PR::Ok(x + 1);
    f(1)
}

fn dummy2() -> PR<i64> {
    let g = |x: i64| PR::Ok(x + 2);
    g(1)
}

fn parse() -> PR<i64> {
    parse_low().and_then(|x| PR::Ok(x + 1))
}

fn main() -> i32 {
    let _ = dummy1();
    let _ = dummy2();
    match parse() {
        PR::Ok(v) => if v == 42 { 0 } else { 1 },
        _ => 2,
    }
}
