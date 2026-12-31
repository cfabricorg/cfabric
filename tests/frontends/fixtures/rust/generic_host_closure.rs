trait Read {
    fn read(&self) -> i32;
}

struct Error {
    code: i32,
}

impl Error {
    fn fix<F: FnOnce(i32) -> Error>(self, f: F) -> Error {
        if self.code == 0 { f(self.code) } else { self }
    }
}

struct De<R> {
    r: R,
}

impl<R: Read> De<R> {
    fn error(&self, code: i32) -> Error {
        Error { code: code }
    }

    fn fix_position(&self, err: Error) -> Error {
        err.fix(move |code| self.error(code))
    }
}

struct S;

impl Read for S {
    fn read(&self) -> i32 {
        1
    }
}

fn main() -> i32 {
    let d = De { r: S };
    let e = d.fix_position(Error { code: 0 });
    if e.code == 0 { 0 } else { 1 }
}
