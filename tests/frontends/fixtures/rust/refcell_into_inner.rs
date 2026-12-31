use std::cell::RefCell;
struct CounterWriter<W> { w: W }
impl<W> CounterWriter<W> {
    fn new(w: W) -> CounterWriter<W> { CounterWriter { w: w } }
    fn into_inner(self) -> W { self.w }
}
struct Summary<W> { wtr: RefCell<CounterWriter<W>> }
impl<W> Summary<W> {
    fn new(w: W) -> Summary<W> {
        Summary { wtr: RefCell::new(CounterWriter::new(w)) }
    }
    fn into_inner(self) -> W {
        self.wtr.into_inner().into_inner()
    }
}
fn f() -> i32 {
    let s = Summary::new(3i32);
    s.into_inner()
}
fn main() {}
