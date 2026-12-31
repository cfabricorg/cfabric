fn decode(r: Result<Option<u8>, i32>) -> Option<Result<u8, i32>> {
    match r {
        Ok(None) => None,
        Ok(Some(v)) => Some(Ok(v)),
        Err(e) => Some(Err(e)),
    }
}

fn main() -> i32 {
    let a = decode(Ok(None));
    let b = decode(Ok(Some(7)));
    let c = decode(Err(3));
    let ok = match a {
        None => true,
        Some(_) => false,
    };
    let bv = match b {
        Some(Ok(v)) if v == 7 => true,
        _ => false,
    };
    let cv = match c {
        Some(Err(e)) if e == 3 => true,
        _ => false,
    };
    if ok && bv && cv { 0 } else { 1 }
}
