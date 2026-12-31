enum FileTypeDef {
    A,
}

enum Selection<T> {
    Select(String, T),
    Negate(String, T),
}

impl<T> Selection<T> {
    fn map<U, F: FnOnce(T) -> U>(self, f: F) -> Selection<U> {
        match self {
            Selection::Select(name, inner) => Selection::Select(name, f(inner)),
            Selection::Negate(name, inner) => Selection::Negate(name, f(inner)),
        }
    }
}

enum Wrap<T> {
    Hold(String, T),
    Empty,
}

impl<T> Wrap<T> {
    fn map<U, F: FnOnce(T) -> U>(self, f: F) -> Wrap<U> {
        match self {
            Wrap::Hold(name, inner) => Wrap::Hold(name, f(inner)),
            Wrap::Empty => Wrap::Empty,
        }
    }
}

struct Types {
    selections: Vec<Selection<FileTypeDef>>,
    xs: Vec<Wrap<i32>>,
}

fn build() -> Types {
    let mut selections = vec![];
    let selection: Selection<()> = Selection::Select(String::new(), ());
    selections.push(selection.map(|_| FileTypeDef::A));
    let mut xs = vec![];
    xs.push(Wrap::Hold(String::new(), 1i64).map(|_| 2i32));
    Types { selections: selections, xs: xs }
}

fn main() {}
