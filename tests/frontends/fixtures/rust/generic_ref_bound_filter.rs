trait SeqAccess {
    fn next(&mut self) -> i32;
}

struct Counter {
    n: i32,
}

impl SeqAccess for Counter {
    fn next(&mut self) -> i32 {
        self.n += 1;
        self.n
    }
}

impl<A: SeqAccess> SeqAccess for &mut A {
    fn next(&mut self) -> i32 {
        (*self).next() + 10
    }
}

fn take_ref(c: &mut Counter) -> i32 {
    c.next()
}

fn take_byte(b: &mut u8) -> i32 {
    *b as i32
}

fn main() -> i32 {
    let mut c = Counter { n: 0 };
    let mut b = 5u8;
    let x = take_ref(&mut c);
    let y = take_byte(&mut b);
    let mut c2 = Counter { n: 0 };
    let mut r = &mut c2;
    let z = r.next();
    if x == 1 && y == 5 && z == 11 { 0 } else { 1 }
}
