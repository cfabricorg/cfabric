use std::rc::Rc;
use std::thread;
fn main() {
    let x = Rc::new(5);
    thread::spawn(move || { let _y = x; });
}
