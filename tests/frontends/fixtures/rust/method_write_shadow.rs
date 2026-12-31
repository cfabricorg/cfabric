struct Lock {
    value: i32,
}

impl Lock {
    fn write(&mut self) -> i32 {
        self.value += 1;
        self.value
    }
}

fn get_lock(l: &mut Lock) -> &mut Lock {
    l
}

fn main() -> i32 {
    let mut l = Lock { value: 4 };
    let x = get_lock(&mut l).write();
    if x == 5 { 0 } else { 1 }
}
