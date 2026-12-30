struct StateID(u32);
impl StateID {
    const SIZE: usize = 4;
    fn from_ne_bytes_unchecked(_bytes: [u8; 4]) -> StateID { StateID(0) }
}

struct StartTable<T> { table: T }
impl<T: AsRef<[u8]>> StartTable<T> {
    fn f(&self) -> StateID {
        let start = 0;
        let end = start + StateID::SIZE;
        let bytes = self.table.as_ref()[start..end].try_into().unwrap();
        StateID::from_ne_bytes_unchecked(bytes)
    }
}

fn go(t: &StartTable<&[u8]>) -> StateID { t.f() }
fn main() -> i32 { 0 }
