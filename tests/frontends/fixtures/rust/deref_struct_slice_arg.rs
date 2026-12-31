struct Word {
    text: String,
}

impl Word {
    fn new(text: &str) -> Word {
        Word { text: String::from(text) }
    }
}

impl core::ops::Deref for Word {
    type Target = str;

    fn deref(&self) -> &str {
        &self.text
    }
}

fn width(s: &str) -> usize {
    s.len()
}

fn apply<F: Fn(Word) -> usize>(f: F) -> usize {
    f(Word::new("hello"))
}

fn main() -> i32 {
    let n = apply(|word| width(&word));
    if n == 5 { 0 } else { 1 }
}
