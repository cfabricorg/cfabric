struct LookSet {
    bits: u32,
}

impl LookSet {
    fn len(self) -> usize {
        usize::try_from(self.bits.count_ones()).unwrap()
    }

    fn is_empty(self) -> bool {
        self.len() == 0
    }
}

fn main() -> i32 {
    let empty = LookSet { bits: 0 };
    let some = LookSet { bits: 0b101 };
    if empty.is_empty() && some.len() == 2 { 0 } else { 1 }
}
