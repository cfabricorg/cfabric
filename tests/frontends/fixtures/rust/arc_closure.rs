use std::cmp::Ordering;
use std::sync::Arc;
fn f(cmp: Arc<dyn Fn(&str, &str) -> Ordering>) -> Ordering {
    let cl = move |a: &str, b: &str| cmp(a, b);
    cl("x", "y")
}
fn main(){ let _ = f(Arc::new(|a: &str, b: &str| a.cmp(b))); }
