use std::fmt;

struct MyError(u32);

impl fmt::Display for MyError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "myerror {}", self.0)
    }
}

enum CommandErrorKind {
    Io(MyError),
    Other,
}

struct CommandError {
    kind: CommandErrorKind,
}

impl fmt::Display for CommandError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self.kind {
            CommandErrorKind::Io(ref e) => e.fmt(f),
            CommandErrorKind::Other => write!(f, "other"),
        }
    }
}

fn main() -> i32 {
    let err = CommandError {
        kind: CommandErrorKind::Io(MyError(42)),
    };
    let s = format!("{err}");
    if s == "myerror 42" { 0 } else { 1 }
}
