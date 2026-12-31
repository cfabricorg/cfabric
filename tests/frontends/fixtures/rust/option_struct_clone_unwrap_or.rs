#[derive(Clone, Debug)]
pub struct LookMatcher {
    lineterm: u8,
}

#[derive(Clone, Debug)]
pub enum WhichCaptures {
    All,
    None,
}

#[derive(Clone, Default)]
pub struct Config {
    utf8: Option<bool>,
    reverse: Option<bool>,
    nfa_size_limit: Option<Option<usize>>,
    shrink: Option<bool>,
    which_captures: Option<WhichCaptures>,
    look_matcher: Option<LookMatcher>,
}

impl Default for LookMatcher {
    fn default() -> LookMatcher {
        LookMatcher { lineterm: b'\n' }
    }
}

impl Config {
    fn get_look_matcher(&self) -> LookMatcher {
        self.look_matcher.clone().unwrap_or(LookMatcher::default())
    }
}

fn main() -> i32 {
    let mut c = Config::default();
    c.look_matcher = Some(LookMatcher { lineterm: 7 });
    let m = c.get_look_matcher();
    let d = Config::default().get_look_matcher();
    if m.lineterm == 7 && d.lineterm == b'\n' { 0 } else { 1 }
}
