trait Flag {
    fn update(&self, a: &mut Low);
}

struct Low {
    a: bool,
    b: bool,
}

struct F1;
struct F2;

impl Flag for F1 {
    fn update(&self, a: &mut Low) {
        a.a = true;
    }
}

impl Flag for F2 {
    fn update(&self, a: &mut Low) {
        a.b = true;
    }
}

fn apply(f: &dyn Flag, low: &mut Low) {
    f.update(low);
}

fn main() -> i32 {
    let mut low = Low { a: false, b: false };
    apply(&F1, &mut low);
    apply(&F2, &mut low);
    if low.a && low.b { 0 } else { 1 }
}
