use std::collections::HashSet;
fn f() {
    let mut seen: HashSet<String> = HashSet::new();
    let mut patterns: Vec<String> = Vec::new();
    let mut add = |pat: String| {
        if !seen.contains(&pat) {
            seen.insert(pat.clone());
            patterns.push(pat);
        }
    };
    add(String::from("a"));
}
fn main() {}
