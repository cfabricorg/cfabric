extern crate alloc;
extern crate core;

/// Heap-allocated single value (native-only; rejected under --verilog).
pub struct CfBox<T> {
    ptr: *mut T,
}

impl<T> CfBox<T> {
    pub fn new(val: T) -> CfBox<T> {
        let raw: *mut u8 = alloc::alloc::alloc_bytes(core::mem::size_of::<T>());
        let ptr: *mut T = raw as *mut T;
        unsafe {
            *ptr = val;
        }
        Self { ptr: ptr }
    }

    pub fn get(&self) -> T {
        unsafe {
            return *self.ptr;
        }
    }

    pub fn set(&mut self, val: T) {
        unsafe {
            *self.ptr = val;
        }
    }

    pub fn into_raw(&mut self) -> *mut T {
        let p: *mut T = self.ptr;
        self.ptr = 0 as *mut T;
        p
    }

    pub unsafe fn from_raw(ptr: *mut T) -> CfBox<T> {
        Self { ptr: ptr }
    }

    pub fn drop(&mut self) {
        alloc::alloc::dealloc_bytes(self.ptr as *mut u8);
    }
}

/// Growable contiguous heap vector (native-only; rejected under --verilog).
pub struct CfVec<T> {
    ptr: *mut T,
    len: usize,
    cap: usize,
}

impl<T> CfVec<T> {
    pub fn new() -> CfVec<T> {
        let cap: usize = 4;
        let raw: *mut u8 = alloc::alloc::alloc_bytes(cap * core::mem::size_of::<T>());
        Self { ptr: raw as *mut T, len: 0, cap: cap }
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn cap(&self) -> usize {
        self.cap
    }

    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    pub fn clear(&mut self) {
        self.len = 0;
    }

    pub fn push(&mut self, val: T) {
        if self.len == self.cap {
            let new_cap: usize = self.cap * 2;
            let raw: *mut u8 = alloc::alloc::realloc_bytes(
                self.ptr as *mut u8,
                new_cap * core::mem::size_of::<T>(),
            );
            self.ptr = raw as *mut T;
            self.cap = new_cap;
        }
        unsafe {
            let slot: *mut T = self.ptr.add(self.len);
            *slot = val;
        }
        self.len = self.len + 1;
    }

    pub fn pop(&mut self) -> Option<T> {
        if self.len == 0 {
            return None;
        }
        self.len = self.len - 1;
        unsafe {
            let slot: *mut T = self.ptr.add(self.len);
            return Some(*slot);
        }
    }

    pub fn get(&self, idx: usize) -> Option<T> {
        if idx >= self.len {
            return None;
        }
        unsafe {
            let slot: *mut T = self.ptr.add(idx);
            return Some(*slot);
        }
    }

    pub fn drop(&mut self) {
        alloc::alloc::dealloc_bytes(self.ptr as *mut u8);
    }
}

/// Growable UTF-8 byte buffer (native-only; rejected under --verilog).
pub struct CfString {
    ptr: *mut u8,
    len: usize,
    cap: usize,
}

impl CfString {
    pub fn new() -> CfString {
        let cap: usize = 16;
        let ptr: *mut u8 = alloc::alloc::alloc_bytes(cap);
        Self { ptr: ptr, len: 0, cap: cap }
    }

    pub fn len(&self) -> usize {
        self.len
    }

    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    pub fn clear(&mut self) {
        self.len = 0;
    }

    pub fn push_byte(&mut self, b: u8) {
        if self.len == self.cap {
            let new_cap: usize = self.cap * 2;
            self.ptr = alloc::alloc::realloc_bytes(self.ptr, new_cap);
            self.cap = new_cap;
        }
        unsafe {
            let slot: *mut u8 = self.ptr.add(self.len);
            *slot = b;
        }
        self.len = self.len + 1;
    }

    pub fn byte_at(&self, idx: usize) -> Option<u8> {
        if idx >= self.len {
            return None;
        }
        unsafe {
            let slot: *mut u8 = self.ptr.add(idx);
            return Some(*slot);
        }
    }

    pub fn drop(&mut self) {
        alloc::alloc::dealloc_bytes(self.ptr);
    }
}

/// Shared reference-counted heap value (native-only; rejected under --verilog).
pub struct CfRc<T> {
    count_ptr: *mut usize,
    val_ptr: *mut T,
}

impl<T> CfRc<T> {
    pub fn new(val: T) -> CfRc<T> {
        let c_raw: *mut u8 = alloc::alloc::alloc_bytes(core::mem::size_of::<usize>());
        let c_ptr: *mut usize = c_raw as *mut usize;
        let v_raw: *mut u8 = alloc::alloc::alloc_bytes(core::mem::size_of::<T>());
        let v_ptr: *mut T = v_raw as *mut T;
        unsafe {
            *c_ptr = 1;
            *v_ptr = val;
        }
        Self { count_ptr: c_ptr, val_ptr: v_ptr }
    }

    pub fn clone_rc(&self) -> CfRc<T> {
        unsafe {
            *self.count_ptr = *self.count_ptr + 1;
        }
        Self { count_ptr: self.count_ptr, val_ptr: self.val_ptr }
    }

    pub fn strong_count(&self) -> usize {
        unsafe {
            return *self.count_ptr;
        }
    }

    pub fn get(&self) -> T {
        unsafe {
            return *self.val_ptr;
        }
    }

    pub fn set(&self, val: T) {
        unsafe {
            *self.val_ptr = val;
        }
    }

    pub fn drop(&mut self) {
        unsafe {
            let next: usize = *self.count_ptr - 1;
            *self.count_ptr = next;
            if next == 0 {
                alloc::alloc::dealloc_bytes(self.val_ptr as *mut u8);
                alloc::alloc::dealloc_bytes(self.count_ptr as *mut u8);
            }
        }
    }
}

/// Runtime-checked interior-mutable cell (0 = free, >0 = shared borrows, -1 = exclusive).
pub struct CfRefCell<T> {
    state: i32,
    val: T,
}

impl<T> CfRefCell<T> {
    pub fn new(val: T) -> CfRefCell<T> {
        Self { state: 0, val: val }
    }

    pub fn borrow(&mut self) -> T {
        assert!(self.state >= 0, "RefCell already mutably borrowed");
        self.state = self.state + 1;
        self.val
    }

    pub fn release(&mut self) {
        assert!(self.state > 0, "RefCell not borrowed");
        self.state = self.state - 1;
    }

    pub fn borrow_mut_set(&mut self, val: T) {
        assert!(self.state == 0, "RefCell already borrowed");
        self.state = -1;
        self.val = val;
        self.state = 0;
    }

    pub fn borrow_count(&self) -> i32 {
        self.state
    }
}

/// Ordered u64->u64 hash map backed by CFabric's shared cfrt_omap_* CORE runtime.
pub struct CfHashMap {
    handle: *mut u8,
}

impl CfHashMap {
    pub fn new() -> CfHashMap {
        let h: *mut u8 = cfrt_omap_u64_create();
        Self { handle: h }
    }

    pub fn len(&self) -> usize {
        cfrt_omap_count(self.handle)
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    pub fn insert(&mut self, key: u64, val: u64) {
        let mut k: [u64; 1] = [key];
        let mut v: [u64; 1] = [val];
        cfrt_omap_set(
            self.handle,
            k.as_slice_mut().as_mut_ptr() as *mut u8,
            v.as_slice_mut().as_mut_ptr() as *mut u8,
        );
    }

    pub fn get(&self, key: u64) -> Option<u64> {
        let mut k: [u64; 1] = [key];
        let p: *mut u8 = cfrt_omap_get(
            self.handle,
            k.as_slice_mut().as_mut_ptr() as *mut u8,
        );
        if p == (0 as *mut u8) {
            return None;
        }
        unsafe {
            let vp: *mut u64 = p as *mut u64;
            return Some(*vp);
        }
    }

    pub fn drop(&mut self) {
        cfrt_omap_free(self.handle);
    }
}

/// Result of polling a suspendable future.
pub enum CfPoll<T> {
    Ready(T),
    Pending,
}

/// Minimal cooperative Future state-machine task (demonstrates Pending -> Ready suspension).
pub struct CfYieldTask {
    remaining: i32,
    acc: i32,
}

impl CfYieldTask {
    pub fn new(steps: i32) -> CfYieldTask {
        Self { remaining: steps, acc: 0 }
    }

    pub fn poll(&mut self) -> CfPoll<i32> {
        if self.remaining > 0 {
            self.acc = self.acc + self.remaining;
            self.remaining = self.remaining - 1;
            return CfPoll::<i32>::Pending;
        }
        CfPoll::<i32>::Ready(self.acc)
    }

    pub fn run_to_completion(&mut self) -> i32 {
        loop {
            match self.poll() {
                CfPoll::Ready(v) => return v,
                CfPoll::Pending => {}
            }
        }
    }
}

#[test]
fn test_cf_box_roundtrip() {
    let mut b: CfBox<i32> = CfBox::<i32>::new(10);
    assert_eq!(b.get(), 10);
    b.set(42);
    assert_eq!(b.get(), 42);
}

#[test]
fn test_cf_vec_push_grow_pop() {
    let mut v: CfVec<i32> = CfVec::<i32>::new();
    assert!(v.is_empty());
    v.push(1);
    v.push(2);
    v.push(3);
    v.push(4);
    v.push(5); // triggers realloc 4 -> 8
    assert_eq!(v.len(), 5);
    assert_eq!(v.cap(), 8);
    assert_eq!(v.get(0).unwrap(), 1);
    assert_eq!(v.get(4).unwrap(), 5);
    assert!(v.get(5).is_none());
    assert_eq!(v.pop().unwrap(), 5);
    assert_eq!(v.len(), 4);
    v.clear();
    assert!(v.is_empty());
    assert!(v.pop().is_none());
}

#[test]
fn test_cf_string_push_bytes() {
    let mut s = CfString::new();
    assert!(s.is_empty());
    s.push_byte(72); // 'H'
    s.push_byte(105); // 'i'
    assert_eq!(s.len(), 2);
    assert_eq!(s.byte_at(0).unwrap(), 72);
    assert_eq!(s.byte_at(1).unwrap(), 105);
    assert!(s.byte_at(2).is_none());
    s.clear();
    assert!(s.is_empty());
}

#[test]
fn test_cf_rc_refcount_and_sharing() {
    let r1: CfRc<i32> = CfRc::<i32>::new(10);
    assert_eq!(r1.strong_count(), 1);
    assert_eq!(r1.get(), 10);
    let r2: CfRc<i32> = r1.clone_rc();
    assert_eq!(r1.strong_count(), 2);
    assert_eq!(r2.strong_count(), 2);
    r2.set(99);
    assert_eq!(r1.get(), 99);
}

#[test]
fn test_cf_refcell_borrow_and_mutate() {
    let mut cell: CfRefCell<i32> = CfRefCell::<i32>::new(7);
    assert_eq!(cell.borrow_count(), 0);
    let v1: i32 = cell.borrow();
    assert_eq!(v1, 7);
    assert_eq!(cell.borrow_count(), 1);
    cell.release();
    assert_eq!(cell.borrow_count(), 0);
    cell.borrow_mut_set(42);
    assert_eq!(cell.borrow(), 42);
}

#[test]
#[should_panic]
fn test_cf_refcell_conflict_panics() {
    let mut cell: CfRefCell<i32> = CfRefCell::<i32>::new(1);
    let _v: i32 = cell.borrow();
    cell.borrow_mut_set(2);
}

#[test]
fn test_cf_hashmap_insert_update_get() {
    let mut m = CfHashMap::new();
    assert!(m.is_empty());
    m.insert(10, 100);
    m.insert(20, 200);
    m.insert(10, 150);
    assert_eq!(m.len(), 2);
    assert_eq!(m.get(10).unwrap(), 150);
    assert_eq!(m.get(20).unwrap(), 200);
    assert!(m.get(99).is_none());
}

#[test]
fn test_cf_poll_suspend_and_resume() {
    let mut task = CfYieldTask::new(4);
    let mut polls: i32 = 0;
    let mut done_val: i32 = -1;
    loop {
        polls = polls + 1;
        match task.poll() {
            CfPoll::Ready(v) => {
                done_val = v;
                break;
            }
            CfPoll::Pending => {}
        }
    }
    assert_eq!(polls, 5); // 4 Pending yields + 1 Ready
    assert_eq!(done_val, 10); // 4 + 3 + 2 + 1
}

#[test]
fn test_cf_box_raw_roundtrip() {
    let mut b: CfBox<i32> = CfBox::<i32>::new(123 as i32);
    let raw: *mut i32 = b.into_raw();
    let mut b2: CfBox<i32> = CfBox::<i32>::from_raw(raw);
    assert_eq!(b2.get(), 123);
    b2.set(456);
    assert_eq!(b2.get(), 456);
}
