use std::cell::RefCell;
fn main() {
    let c = RefCell::new(5);
    let b1 = c.borrow_mut();
    let b2 = c.borrow_mut();
    assert_eq!(*b1 + *b2, 10);
}
