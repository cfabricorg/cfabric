enum MaybeStaticStr<'a> {
    Static(&'static str),
    Borrowed(&'a str),
}

fn map_static(x: Option<&'static str>) -> Option<MaybeStaticStr<'static>> {
    x.map(MaybeStaticStr::Static)
}

fn main() -> i32 {
    match map_static(Some("hi")) {
        Some(MaybeStaticStr::Static(s)) => if s == "hi" { 0 } else { 1 },
        _ => 2,
    }
}
