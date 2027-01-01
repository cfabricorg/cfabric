struct Config { builder: Builder }
struct Builder;
impl Config { fn new() -> Config { Config { builder: Builder } } fn builder(&self) -> Builder { Builder } }
impl Builder { fn build(&self) -> Option<i32> { None } }
fn run_search_tests<F: FnMut(i32) -> Option<i32>>(_w: i32, mut f: F) { let _ = f(0); }
macro_rules! testconfig {
    ($name:ident, $collection:expr, $with:expr) => {
        fn $name() {
            run_search_tests($collection, |test| {
                let mut config = Config::new();
                $with(&mut config);
                let mut builder = config.builder();
                let searcher = match builder.build() {
                    Some(searcher) => searcher,
                    None => {
                        if cfg!(any(target_arch = "x86_64", target_arch = "aarch64")) {
                            panic!("failed to build packed searcher")
                        }
                        return None;
                    }
                };
                Some(searcher)
            });
        }
    };
}
testconfig!(works, 1, |_: &mut Config| {});
fn main() -> i32 { works(); 0 }
