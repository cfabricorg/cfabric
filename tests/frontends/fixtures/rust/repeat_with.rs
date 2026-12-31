struct Worker<T> { x: std::marker::PhantomData<T> }
impl<T> Worker<T> {
    fn new_lifo() -> Worker<T> { Worker { x: std::marker::PhantomData } }
}
fn f(threads: usize) -> Vec<Worker<i32>> {
    std::iter::repeat_with(Worker::new_lifo).take(threads).collect()
}
fn main(){}
