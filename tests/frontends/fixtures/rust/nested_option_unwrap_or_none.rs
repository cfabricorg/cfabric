struct C {
    pre: Option<Option<i64>>,
}

impl C {
    fn get(&self) -> Option<&i64> {
        self.pre.as_ref().unwrap_or(&None).as_ref()
    }
}

fn main() -> i32 {
    let a = C { pre: None };
    let b = C { pre: Some(None) };
    let c = C { pre: Some(Some(42)) };
    if a.get().is_some() {
        return 1;
    }
    if b.get().is_some() {
        return 2;
    }
    match c.get() {
        Some(v) => {
            if *v == 42 { 0 } else { 3 }
        }
        None => 4,
    }
}
