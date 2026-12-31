use std::collections::HashMap;

fn main() -> i32 {
    let mut m: HashMap<Vec<u8>, usize> = HashMap::new();
    m.insert(b"no-config".to_vec(), 42usize);
    let name: &[u8] = b"no-config";
    if m.get(name).copied() == Some(42) { 0 } else { 1 }
}
