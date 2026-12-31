struct Pool<T, F = fn() -> T>(Vec<T>, F);

impl<T, F> Pool<T, F> {
    fn get(&self) -> usize {
        self.0.len()
    }
}

fn make() -> Vec<usize> {
    Vec::new()
}

struct Holder {
    pool: std::sync::Arc<Pool<Vec<usize>>>,
}

fn main() -> i32 {
    let h = Holder {
        pool: std::sync::Arc::new(Pool(vec![vec![1], vec![2], vec![3]], make as fn() -> Vec<usize>)),
    };
    if h.pool.get() == 3 {
        0
    } else {
        1
    }
}
