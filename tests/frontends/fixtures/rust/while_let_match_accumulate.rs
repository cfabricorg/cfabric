fn parse(args: &[&str]) -> Result<i64, i64> {
    let mut total = 0i64;
    let mut it = args.iter();
    while let Some(a) = it.next() {
        match *a {
            "ok" => {
                total += 1;
            }
            _ => {
                return Err(7);
            }
        }
    }
    Ok(total)
}

fn main() -> i32 {
    match parse(&["ok", "ok"]) {
        Ok(2) => 0,
        _ => 1,
    }
}
