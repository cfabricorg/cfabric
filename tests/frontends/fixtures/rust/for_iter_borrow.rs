fn dedent(s: &str) -> String {
    let mut prefix = "";
    let mut lines = s.lines();
    for line in &mut lines {
        let mut whitespace_idx = line.len();
        for (idx, ch) in line.char_indices() {
            if !ch.is_whitespace() {
                whitespace_idx = idx;
                break;
            }
        }
        if whitespace_idx < line.len() {
            prefix = &line[..whitespace_idx];
            break;
        }
    }
    for line in &mut lines {
        let mut whitespace_idx = line.len();
        for ((idx, a), b) in line.char_indices().zip(prefix.chars()) {
            if a != b {
                whitespace_idx = idx;
                break;
            }
        }
        if whitespace_idx < line.len() && whitespace_idx < prefix.len() {
            prefix = &line[..whitespace_idx];
        }
    }
    String::new()
}

fn main() -> i32 { let _ = dedent("a"); 0 }
