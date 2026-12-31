use std::io::Write;

fn main() -> i32 {
    let pcre2_version = String::from("PCRE2 10.45 is available");
    let mut out = String::new();
    writeln!(out, "\n{pcre2_version}").unwrap();
    let _ = writeln!(std::io::stdout(), "got:{pcre2_version}:end");
    if out.contains("{pcre2_version}") { 1 } else { 0 }
}
