struct Haystack;
struct Walker;
struct HB;
impl HB {
    fn build_from_result(&self, result: i32) -> Option<Haystack> {
        if result > 0 { Some(Haystack) } else { None }
    }
}
fn build(hb: HB, xs: Vec<i32>) -> Vec<Haystack> {
    xs.into_iter()
        .filter_map(|result| hb.build_from_result(result))
        .collect()
}
fn main() {}
