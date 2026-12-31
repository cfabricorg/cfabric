enum E {
    A,
}

struct MyErr;

impl std::str::FromStr for E {
    type Err = MyErr;
    fn from_str(s: &str) -> Result<E, MyErr> {
        let _ = s;
        Ok(E::A)
    }
}

fn f(s: &str) -> Result<E, MyErr> {
    let x: E = s.parse()?;
    Ok(x)
}

fn main() {}
