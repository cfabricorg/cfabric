use std::ops::{Index, IndexMut};

#[derive(Clone, Copy)]
struct SmallIndex(u32);

impl SmallIndex {
    fn as_usize(&self) -> usize {
        self.0 as usize
    }
}

#[derive(Clone, Copy)]
struct StateID(SmallIndex);

impl StateID {
    fn as_usize(&self) -> usize {
        self.0.as_usize()
    }
    fn new(v: usize) -> StateID {
        StateID(SmallIndex(v as u32))
    }
}

impl<T> Index<StateID> for [T] {
    type Output = T;
    fn index(&self, index: StateID) -> &T {
        &self[index.as_usize()]
    }
}

impl<T> IndexMut<StateID> for [T] {
    fn index_mut(&mut self, index: StateID) -> &mut T {
        &mut self[index.as_usize()]
    }
}

impl<T> Index<StateID> for Vec<T> {
    type Output = T;
    fn index(&self, index: StateID) -> &T {
        &self[index.as_usize()]
    }
}

impl<T> IndexMut<StateID> for Vec<T> {
    fn index_mut(&mut self, index: StateID) -> &mut T {
        &mut self[index.as_usize()]
    }
}

struct B {
    states: Vec<i64>,
}

impl B {
    fn add(&mut self, v: i64) -> StateID {
        let id = StateID::new(self.states.len());
        self.states.push(v);
        id
    }
    fn patch(&mut self, from: StateID, to: i64) {
        self.states[from] = to;
    }
}

fn main() -> i32 {
    let mut b = B { states: vec![] };
    let a = b.add(10);
    let c = b.add(20);
    b.patch(a, 99);
    if b.states[c] == 20 && b.states[a] == 99 { 0 } else { 1 }
}
