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
