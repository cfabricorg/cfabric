use std::collections::HashMap;

fn main() -> i32 {
    let mut map: HashMap<Vec<u8>, usize> = HashMap::new();
    map.insert(b"seed".to_vec(), 0usize);
    for i in 1..64usize {
        // Duplicate insert returns Some(old) and writes the Some tag
        // into the result frame that the next None result reuses.
        let dup = map.insert(b"seed".to_vec(), i);
        assert!(dup.is_some());
        let key = format!("k{i}");
        let r = map.insert(key.as_bytes().to_vec(), i);
        assert_eq!(None, r);
    }
    0
}
