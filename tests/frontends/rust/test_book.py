#!/usr/bin/env python3
"""Book-derived regression tests for the Rust frontend.

These cases come from *The Rust Programming Language* (Rust 1.65 book) and are
grouped by chapter. Each case is explicitly marked as either a current
requirement (must pass) or a documented gap (xfail) that should be promoted
once the corresponding frontend issue is fixed.

Run:
    python3 tests/frontends/rust/test_book.py
    python3 tests/frontends/rust/test_book.py --filter ch04 -v
"""
import argparse
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")


class Case:
    def __init__(self, name, chapter, src, mode="run-pass",
                 expect_out=None, fail_contains=None, xfail=None):
        self.name = name
        self.chapter = chapter
        self.src = src
        self.mode = mode
        self.expect_out = expect_out
        self.fail_contains = fail_contains
        self.xfail = xfail


CASES = []


def case(name, chapter, src, **kw):
    CASES.append(Case(name, chapter, src, **kw))


# ---------------------------------------------------------------------------
# Chapter 3: Common Programming Concepts
# ---------------------------------------------------------------------------
case("ch03_control_flow", "Ch3", """
fn main() {
    let mut c = 0;
    for i in 0..5 { if i % 2 == 0 { c += i; } }
    let mut n = 0;
    while n < 3 { n += 1; }
    let v = loop { break n + 1; };
    assert_eq!(c, 6);
    assert_eq!(v, 4);
}
""")

case("ch03_if_expr_and_types", "Ch3", """
fn main() {
    let n = 3;
    let s = if n > 2 { "big" } else { "small" };
    assert_eq!(s, "big");
    let (a, mut b): (i32, i32) = (1, 2);
    b += a;
    assert_eq!(b, 3);
    let arr = [1, 2, 3, 4];
    assert_eq!(arr[2], 3);
}
""")

case("ch03_unicode_char", "Ch3", """
fn main() {
    let heart = '\\u{2764}';
    assert!(heart == '\\u{2764}');
    print!("ok");
}
""", expect_out="ok")

# ---------------------------------------------------------------------------
# Chapter 4: Understanding Ownership
# ---------------------------------------------------------------------------
case("ch04_move_copy_clone", "Ch4", """
fn main() {
    let s1 = String::from("hello");
    let s2 = s1.clone();
    assert_eq!(s1, s2);
    let x = 5;
    let y = x;
    assert_eq!(x, y);
}
""")

case("ch04_use_after_move_rejected", "Ch4", """
fn main() {
    let s = String::from("hello");
    let s2 = s;
    println!("{}", s);
}
""", mode="compile-fail", fail_contains="moved")

case("ch04_references_and_slices", "Ch4", """
fn first_word(s: &str) -> &str {
    let bytes = s.as_bytes();
    for (i, &item) in bytes.iter().enumerate() {
        if item == b' ' { return &s[0..i]; }
    }
    s
}
fn main() {
    let s = String::from("hello world");
    let w = first_word(&s);
    assert_eq!(w, "hello");
    let w2 = first_word("hi there");
    assert_eq!(w2, "hi");
}
""")

case("ch04_double_mut_borrow_rejected", "Ch4", """
fn main() {
    let mut s = String::from("hello");
    let r1 = &mut s;
    let r2 = &mut s;
    println!("{}, {}", r1, r2);
}
""", mode="compile-fail",
    xfail="borrow checker does not enforce multiple mutable borrows")

case("ch04_shared_then_mut_borrow_rejected", "Ch4", """
fn main() {
    let mut s = String::from("hello");
    let r1 = &s;
    let r2 = &mut s;
    println!("{}, {}", r1, r2);
}
""", mode="compile-fail",
    xfail="borrow checker does not enforce shared/mutable alias conflicts")

case("ch04_dangling_reference_rejected", "Ch4", """
fn dangle() -> &String {
    let s = String::from("hello");
    &s
}
fn main() { let _r = dangle(); }
""", mode="compile-fail",
    xfail="lifetime checking does not reject dangling reference returns")

# ---------------------------------------------------------------------------
# Chapter 5: Using Structs
# ---------------------------------------------------------------------------
case("ch05_structs_methods_update", "Ch5", """
#[derive(Debug, Clone, PartialEq)]
struct User { active: bool, username: String, sign_in_count: u64 }
struct Pair(i32, i32);
struct Unit;
impl User {
    fn new(name: &str) -> Self {
        Self { active: true, username: String::from(name), sign_in_count: 1 }
    }
    fn is_active(&self) -> bool { self.active }
    fn deactivate(&mut self) { self.active = false; }
}
fn main() {
    let mut u = User::new("bob");
    assert!(u.is_active());
    u.deactivate();
    assert!(!u.is_active());
    let u2 = User { username: String::from("alice"), ..u };
    assert_eq!(u2.sign_in_count, 1);
    let p = Pair(1, 2);
    assert_eq!(p.0 + p.1, 3);
    let _ = Unit;
    assert_eq!(u2.clone(), u2);
}
""")

# ---------------------------------------------------------------------------
# Chapter 6: Enums and Pattern Matching
# ---------------------------------------------------------------------------
case("ch06_enums_match_and_if_let", "Ch6", """
enum Coin { Penny, Nickel, Dime, Quarter(String) }
fn value(c: &Coin) -> i32 {
    match c {
        Coin::Penny => 1,
        Coin::Nickel => 5,
        Coin::Dime => 10,
        Coin::Quarter(state) => { assert_eq!(state, "Alabama"); 25 }
    }
}
fn main() {
    let c = Coin::Quarter(String::from("Alabama"));
    assert_eq!(value(&c), 25);
    let five = Some(5);
    if let Some(x) = five { assert_eq!(x, 5); }
    let mut count = 0;
    while count < 3 { count += 1; }
    assert_eq!(count, 3);
}
""")

case("ch06_non_exhaustive_match_rejected", "Ch6", """
enum E { A, B }
fn main() { let e = E::A; match e { E::A => {}, } }
""", mode="compile-fail")

case("ch06_match_guards_ranges_while_let", "Ch6", """
fn main() {
    let x = 7;
    let msg = match x {
        1 | 2 => "small",
        3..=9 if x % 2 == 1 => "odd mid",
        _ => "other",
    };
    assert_eq!(msg, "odd mid");
    let mut v = Some(9);
    while let Some(n) = v { assert_eq!(n, 9); v = None; }
}
""")

# ---------------------------------------------------------------------------
# Chapter 7: Managing Growing Projects
# ---------------------------------------------------------------------------
case("ch07_modules_use_and_visibility", "Ch7", """
mod front_of_house {
    pub mod hosting {
        pub fn add_to_waitlist() -> i32 { 1 }
    }
    pub fn eat_at_restaurant() -> i32 {
        crate::front_of_house::hosting::add_to_waitlist()
    }
}
use crate::front_of_house::hosting::add_to_waitlist as add;
fn main() {
    assert_eq!(add() + front_of_house::eat_at_restaurant(), 2);
}
""")

case("ch07_private_item_rejected", "Ch7", """
mod a { fn hidden() -> i32 { 1 } pub fn ok() -> i32 { hidden() } }
use a::hidden;
fn main() { let _ = hidden(); }
""", mode="compile-fail", fail_contains="private")

case("ch07_pub_use_reexport", "Ch7", """
mod front_of_house {
    pub mod hosting { pub fn add() -> i32 { 5 } }
}
pub use crate::front_of_house::hosting;
fn main() { assert_eq!(hosting::add(), 5); }
""")

case("ch07_block_scoped_use", "Ch7", """
mod a { pub fn f() -> i32 { 3 } }
fn main() {
    let x = { use crate::a::f; f() };
    assert_eq!(x, 3);
}
""")

case("ch07_glob_and_super_use", "Ch7", """
mod a { pub mod b { pub fn f() -> i32 { 4 } } pub fn g() -> i32 { super::top() } }
fn top() -> i32 { 1 }
use crate::a::b::*;
fn main() { assert_eq!(f() + a::g(), 5); }
""")

case("ch07_imported_tuple_variant_constructor", "Ch7", """
enum E { A(i32), B }
use crate::E::A;
fn main() { let x = A(1); match x { E::A(v) => print!("{}", v), _ => print!("b") } }
""", expect_out="1",
    xfail="imported tuple-variant constructors are not resolved as functions")

# ---------------------------------------------------------------------------
# Chapter 8: Common Collections
# ---------------------------------------------------------------------------
case("ch08_vec_basics", "Ch8", """
fn main() {
    let mut v: Vec<i32> = Vec::new();
    v.push(1);
    v.push(2);
    assert_eq!(v.get(0), Some(&1));
    assert_eq!(v.len(), 2);
    assert_eq!(v[1], 2);
}
""")

case("ch08_string_push_str_format_add", "Ch8", """
fn main() {
    let mut s = String::from("foo");
    s.push_str("bar");
    let s2 = format!("{}-{}", s, 42);
    assert_eq!(s2, "foobar-42");
    let joined = String::from("a") + &String::from("b");
    assert_eq!(joined, "ab");
}
""")

case("ch08_string_push_char", "Ch8", """
fn main() {
    let mut s = String::from("lo");
    s.push('l');
    print!("[{}]", s);
}
""", expect_out="[lol]")

case("ch08_string_chars_and_utf8_slicing", "Ch8", """
fn main() {
    let s = String::from("\\u{4f60}\\u{597d}");
    assert_eq!(s.len(), 6);
    assert_eq!(s.chars().count(), 2);
    let mut sum = 0i32;
    for c in s.chars() { sum += c as i32; }
    assert_eq!(sum, 0x4f60 + 0x597d);
    assert_eq!(&s[0..3], "\\u{4f60}");
}
""")

case("ch08_string_nul_slice", "Ch8", """
fn main() {
    let mut s = String::new();
    s.push('a');
    s.push('\\0');
    s.push('b');
    let slice = &s[..];
    assert_eq!(slice.len(), 3);
    assert_eq!(slice.as_bytes()[1], 0);
}
""")

case("ch08_hashmap_basic_get", "Ch8", """
use std::collections::HashMap;
fn main() {
    let mut scores = HashMap::new();
    scores.insert(String::from("Blue"), 10);
    let v = scores.get("Blue");
    assert_eq!(v, Some(&10));
}
""")

case("ch08_hashmap_multiple_keys", "Ch8", """
use std::collections::HashMap;
fn main() {
    let mut scores = HashMap::new();
    scores.insert(String::from("Blue"), 10);
    scores.insert(String::from("Yellow"), 50);
    assert_eq!(scores.len(), 2);
    assert_eq!(scores.get("Yellow"), Some(&50));
}
""")

case("ch08_hashmap_entry_api", "Ch8", """
use std::collections::HashMap;
fn main() {
    let text = "hello world wonderful world";
    let mut map = HashMap::new();
    for word in text.split_whitespace() {
        let count = map.entry(word).or_insert(0);
        *count += 1;
    }
    assert_eq!(map.get("world"), Some(&2));
}
""", xfail="HashMap::entry().or_insert() is unsupported")

case("ch08_hashmap_index_and_debug", "Ch8", """
use std::collections::HashMap;
fn main() {
    let mut map = HashMap::new();
    map.insert(String::from("Blue"), 10);
    assert_eq!(map["Blue"], 10);
    print!("{:?}", map);
}
""", xfail="HashMap indexing and Debug formatting are incomplete")

# ---------------------------------------------------------------------------
# Chapter 9: Error Handling
# ---------------------------------------------------------------------------
case("ch09_result_question_mark", "Ch9", """
fn parse_num(s: &str) -> Result<i32, std::num::ParseIntError> {
    let n: i32 = s.parse()?;
    Ok(n * 2)
}
fn main() {
    assert_eq!(parse_num("21").unwrap(), 42);
    assert!(parse_num("x").is_err());
}
""")

case("ch09_custom_error_question", "Ch9", """
use std::fmt;
#[derive(Debug)]
struct MyErr;
impl fmt::Display for MyErr {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result { write!(f, "myerr") }
}
fn f(fail: bool) -> Result<i32, MyErr> {
    if fail { return Err(MyErr); }
    Ok(7)
}
fn g(fail: bool) -> Result<i32, MyErr> { Ok(f(fail)? + 1) }
fn main() {
    assert_eq!(g(false).unwrap(), 8);
    assert!(g(true).is_err());
}
""")

case("ch09_option_question_and_match", "Ch9", """
fn half(x: Option<i32>) -> Option<i32> { Some(x? / 2) }
fn main() {
    assert_eq!(half(Some(8)), Some(4));
    assert_eq!(half(None), None);
}
""")

case("ch09_main_returns_result", "Ch9", """
fn main() -> Result<(), ()> { Ok(()) }
""")

case("ch09_main_returns_box_dyn_result", "Ch9", """
use std::error::Error;
fn main() -> Result<(), Box<dyn Error>> { Ok(()) }
""")

case("ch09_box_dyn_error_return", "Ch9", """
use std::error::Error;
fn run() -> Result<(), Box<dyn Error>> {
    let v: i32 = "notnum".parse()?;
    let _ = v;
    Ok(())
}
fn main() { assert!(run().is_err()); }
""", xfail="Error conversion via ? into Box<dyn Error> fails type/layout checking")

case("ch09_fs_read_to_string_error", "Ch9", """
use std::fs;
fn main() {
    let r = fs::read_to_string("/nonexistent/xyz");
    assert!(r.is_err());
}
""", xfail="std::fs::read_to_string returns Ok(\"\") instead of an error")

# ---------------------------------------------------------------------------
# Chapter 10: Generic Types, Traits, and Lifetimes
# ---------------------------------------------------------------------------
case("ch10_generics_traits_bounds", "Ch10", """
trait Summary {
    fn summarize(&self) -> String;
    fn extra(&self) -> i32 { 1 }
}
struct News { headline: String }
impl Summary for News {
    fn summarize(&self) -> String { self.headline.clone() }
}
fn notify<T: Summary>(item: &T) -> String { item.summarize() }
struct Pair<T> { x: T, y: T }
impl<T: PartialOrd + Copy> Pair<T> {
    fn larger(&self) -> T { if self.x >= self.y { self.x } else { self.y } }
}
fn main() {
    let n = News { headline: String::from("hi") };
    let p = Pair { x: 2, y: 5 };
    assert_eq!(notify(&n), "hi");
    assert_eq!(p.larger(), 5);
}
""")

case("ch10_associated_type_trait", "Ch10", """
trait Container { type Item; fn first(&self) -> Option<&Self::Item>; }
struct Buf { v: Vec<i32> }
impl Container for Buf {
    type Item = i32;
    fn first(&self) -> Option<&Self::Item> { self.v.first() }
}
fn main() { let b = Buf { v: vec![3] }; assert_eq!(b.first(), Some(&3)); }
""")

case("ch10_lifetime_struct_elision", "Ch10", """
struct Excerpt<'a> { part: &'a str }
impl<'a> Excerpt<'a> {
    fn new(s: &'a str) -> Excerpt<'a> { Excerpt { part: s } }
    fn part(&self) -> &str { self.part }
}
fn longest<'a>(x: &'a str, y: &'a str) -> &'a str {
    if x.len() >= y.len() { x } else { y }
}
fn main() {
    let s = String::from("hello");
    let e = Excerpt::new(&s);
    assert_eq!(e.part(), "hello");
    assert_eq!(longest("a", "bb"), "bb");
}
""")

case("ch10_dangling_lifetime_rejected", "Ch10", """
fn main() {
    let r;
    {
        let x = 5;
        r = &x;
    }
    println!("r: {}", r);
}
""", mode="compile-fail",
    xfail="lifetime checking does not reject references escaping their scope")

case("ch10_hrtb_and_generic_deref", "Ch10", """
use std::ops::Deref;
struct Wrapper<T> { value: T }
impl<T> Wrapper<T> { fn new(v: T) -> Self { Self { value: v } } }
impl<T> Deref for Wrapper<T> {
    type Target = T;
    fn deref(&self) -> &Self::Target { &self.value }
}
fn get<T: Deref<Target = U>, U>(x: &T) -> &U { x }
trait Parser { fn parse<'a>(&self, s: &'a str) -> &'a str; }
struct Echo;
impl Parser for Echo { fn parse<'a>(&self, s: &'a str) -> &'a str { s } }
fn use_parser<T: for<'a> Fn(&'a str) -> &'a str>(f: T, s: &str) -> &str { f(s) }
fn main() {
    let w = Wrapper::new(String::from("ok"));
    let s: &String = get(&w);
    assert_eq!(s, "ok");
    let e = Echo;
    let p: &dyn Parser = &e;
    assert_eq!(p.parse("hi"), "hi");
    assert_eq!(use_parser(|x| e.parse(x), "ok"), "ok");
}
""")

# ---------------------------------------------------------------------------
# Chapter 11: Writing Automated Tests
# ---------------------------------------------------------------------------
case("ch11_test_attributes", "Ch11", """
fn add(a: i32, b: i32) -> i32 { a + b }
#[cfg(test)]
mod tests {
    use super::*;
    #[test] fn it_works() { assert_eq!(add(2, 2), 4); }
}
fn main() {}
""")

# ---------------------------------------------------------------------------
# Chapter 12: I/O Project (language + std pieces)
# ---------------------------------------------------------------------------
case("ch12_env_args", "Ch12", """
use std::env;
fn main() {
    let args: Vec<String> = env::args().collect();
    assert!(!args.is_empty());
}
""")

case("ch12_process_exit_and_stderr", "Ch12", """
use std::process;
fn main() { eprintln!("err"); process::exit(0); }
""")

case("ch12_stdin_read_line", "Ch12", """
use std::io;
fn main() {
    let mut s = String::new();
    io::stdin().read_line(&mut s).unwrap();
    print!("[{}]", s.trim());
}
""", expect_out="[hello]",
    xfail="stdin read_line does not receive process input")

# ---------------------------------------------------------------------------
# Chapter 13: Iterators and Closures
# ---------------------------------------------------------------------------
case("ch13_closures_and_custom_iterator", "Ch13", """
fn apply<F: FnOnce() -> i32>(f: F) -> i32 { f() }
struct Counter { n: i32 }
impl Iterator for Counter {
    type Item = i32;
    fn next(&mut self) -> Option<Self::Item> {
        if self.n < 3 { self.n += 1; Some(self.n) } else { None }
    }
}
fn main() {
    let mut count = 0;
    let mut bump = || { count += 1; count };
    assert_eq!(bump(), 1);
    assert_eq!(bump(), 2);
    assert_eq!(apply(|| 9), 9);
    let v = vec![1, 2, 3, 4];
    let evens: Vec<i32> = v.iter().filter(|&&x| x % 2 == 0).map(|&x| x * 2).collect();
    assert_eq!(evens, vec![4, 8]);
    let sum: i32 = Counter { n: 0 }.map(|x| x * 10).sum();
    assert_eq!(sum, 60);
}
""")

case("ch13_return_impl_fn_capture", "Ch13", """
fn make_adder(n: i32) -> impl Fn(i32) -> i32 { move |x| x + n }
fn main() { let add5 = make_adder(5); print!("{}", add5(3)); }
""", expect_out="8",
    xfail="closures returned as impl Fn lose captured values")

case("ch13_iterator_adaptors_zip_chain_take", "Ch13", """
fn main() {
    let v = vec![1, 2, 3, 4];
    let s: i32 = v.iter().zip(v.iter().skip(1)).map(|(a, b)| a * b).sum();
    assert_eq!(s, 1*2 + 2*3 + 3*4);
    let c: Vec<i32> = v.iter().copied().chain([5].into_iter()).take(5).collect();
    assert_eq!(c, vec![1, 2, 3, 4, 5]);
}
""", xfail="zip/skip/chain/take iterator adaptor lowering is incomplete")

# ---------------------------------------------------------------------------
# Chapter 15: Smart Pointers
# ---------------------------------------------------------------------------
case("ch15_box_recursive_and_drop", "Ch15", """
enum List { Cons(i32, Box<List>), Nil }
impl List {
    fn sum(&self) -> i32 {
        match self {
            List::Cons(v, t) => v + t.sum(),
            List::Nil => 0,
        }
    }
}
struct D;
impl Drop for D { fn drop(&mut self) { print!("drop "); } }
fn main() {
    let l = List::Cons(1, Box::new(List::Cons(2, Box::new(List::Nil))));
    assert_eq!(l.sum(), 3);
    let _d = D;
}
""", expect_out="drop ")

case("ch15_rc_clone_basic", "Ch15", """
use std::rc::Rc;
fn main() {
    let a = Rc::new(String::from("hello"));
    let b = Rc::clone(&a);
    print!("{} {}", &*a, &*b);
}
""", expect_out="hello hello")

case("ch15_drop_raii_order", "Ch15", """
struct D(&'static str);
impl Drop for D { fn drop(&mut self) { print!("{} ", self.0); } }
fn main() {
    let _a = D("a");
    { let _b = D("b"); }
    print!("mid ");
}
""", expect_out="b mid a ")

case("ch15_rc_strong_count", "Ch15", """
use std::rc::Rc;
fn main() {
    let a = Rc::new(5);
    let b = Rc::clone(&a);
    let c = Rc::clone(&a);
    assert_eq!(Rc::strong_count(&a), 3);
}
""", xfail="Rc::strong_count always returns 0")

case("ch15_rc_recursive_enum", "Ch15", """
use std::rc::Rc;
enum List { Cons(i32, Rc<List>), Nil }
fn main() {
    let tail = Rc::new(List::Nil);
    let _a = Rc::new(List::Cons(5, Rc::clone(&tail)));
    print!("ok");
}
""", expect_out="ok",
    xfail="Rc<List> recursive enum definitions are rejected")

case("ch15_refcell_interior_mutation", "Ch15", """
use std::rc::Rc;
use std::cell::RefCell;
fn main() {
    let value = Rc::new(RefCell::new(5));
    let a = Rc::clone(&value);
    *a.borrow_mut() += 10;
    assert_eq!(*value.borrow(), 15);
}
""", xfail="RefCell borrow_mut lvalue assignment is rejected/loses value")

case("ch15_refcell_double_borrow_rejected", "Ch15", """
use std::cell::RefCell;
fn main() {
    let c = RefCell::new(5);
    let b1 = c.borrow_mut();
    let b2 = c.borrow_mut();
    assert_eq!(*b1 + *b2, 10);
}
""", mode="compile-fail")

case("ch15_weak_upgrade", "Ch15", """
use std::rc::{Rc, Weak};
fn main() {
    let strong = Rc::new(5);
    let weak: Weak<i32> = Rc::downgrade(&strong);
    assert_eq!(weak.upgrade().is_some(), true);
}
""", xfail="Weak::downgrade/upgrade/strong_count are not implemented")

case("ch15_custom_deref_compare", "Ch15", """
use std::ops::Deref;
struct MyBox<T>(T);
impl<T> MyBox<T> { fn new(x: T) -> MyBox<T> { MyBox(x) } }
impl<T> Deref for MyBox<T> {
    type Target = T;
    fn deref(&self) -> &T { &self.0 }
}
fn main() {
    let x = MyBox::new(String::from("hi"));
    assert_eq!(&*x, "hi");
}
""", xfail="custom Deref deref-expression lowering yields a raw pointer value")

# ---------------------------------------------------------------------------
# Chapter 16: Fearless Concurrency
# ---------------------------------------------------------------------------
case("ch16_thread_spawn_join", "Ch16", """
use std::thread;
fn main() {
    let handle = thread::spawn(|| 21 * 2);
    assert_eq!(handle.join().unwrap(), 42);
    let v = vec![1, 2, 3];
    let h2 = thread::spawn(move || v.len());
    assert_eq!(h2.join().unwrap(), 3);
}
""")

case("ch16_mpsc_channel", "Ch16", """
use std::sync::mpsc;
use std::thread;
fn main() {
    let (tx, rx) = mpsc::channel();
    thread::spawn(move || { tx.send(42).unwrap(); });
    let got = rx.recv().unwrap();
    assert_eq!(got, 42);
}
""", xfail="mpsc channel send/recv delivers wrong values")

case("ch16_mutex_arc", "Ch16", """
use std::sync::{Arc, Mutex};
use std::thread;
fn main() {
    let counter = Arc::new(Mutex::new(0));
    let c = Arc::clone(&counter);
    let h = thread::spawn(move || { *c.lock().unwrap() += 1; });
    h.join().unwrap();
    assert_eq!(*counter.lock().unwrap(), 1);
}
""", xfail="Arc<Mutex<_>> deref-assignment lowering fails")

case("ch16_send_rejects_rc", "Ch16", """
use std::rc::Rc;
use std::thread;
fn main() {
    let x = Rc::new(5);
    thread::spawn(move || { let _ = x; });
}
""", mode="compile-fail",
    xfail="Send/Sync enforcement is absent: Rc can be moved into a thread")

# ---------------------------------------------------------------------------
# Chapter 17: OOP Features
# ---------------------------------------------------------------------------
case("ch17_trait_object_dispatch", "Ch17", """
trait Draw { fn draw(&self) -> String; }
struct Button { width: u32 }
struct SelectBox { width: u32 }
impl Draw for Button { fn draw(&self) -> String { format!("button {}", self.width) } }
impl Draw for SelectBox { fn draw(&self) -> String { format!("select {}", self.width) } }
struct Screen { components: Vec<Box<dyn Draw>> }
impl Screen {
    fn run(&self) -> String {
        self.components.iter().map(|c| c.draw()).collect::<Vec<_>>().join(",")
    }
}
fn main() {
    let s = Screen { components: vec![Box::new(Button { width: 50 }), Box::new(SelectBox { width: 75 })] };
    assert_eq!(s.run(), "button 50,select 75");
}
""")

case("ch17_state_pattern_box_self", "Ch17", """
trait State {
    fn request_review(self: Box<Self>) -> Box<dyn State>;
    fn approve(self: Box<Self>) -> Box<dyn State> { self }
    fn content(&self) -> &str { "" }
}
struct Draft {}
impl State for Draft {
    fn request_review(self: Box<Self>) -> Box<dyn State> { Box::new(PendingReview {}) }
}
struct PendingReview {}
impl State for PendingReview {
    fn request_review(self: Box<Self>) -> Box<dyn State> { Box::new(Published {}) }
}
struct Published {}
impl State for Published {
    fn request_review(self: Box<Self>) -> Box<dyn State> { self }
    fn content(&self) -> &str { "done" }
}
struct Post { state: Option<Box<dyn State>> }
impl Post {
    fn new() -> Post { Post { state: Some(Box::new(Draft {})) } }
    fn request_review(&mut self) {
        if let Some(s) = self.state.take() { self.state = Some(s.request_review()); }
    }
    fn content(&self) -> &str { self.state.as_ref().unwrap().content() }
}
fn main() {
    let mut p = Post::new();
    assert_eq!(p.content(), "");
    p.request_review();
    p.request_review();
    assert_eq!(p.content(), "done");
}
""", xfail="Box<Self> -> Box<dyn Trait> coercion in trait defaults fails")

# ---------------------------------------------------------------------------
# Chapter 18: Patterns
# ---------------------------------------------------------------------------
case("ch18_struct_patterns_and_rest", "Ch18", """
struct Point { x: i32, y: i32, z: i32 }
enum Msg { Move { x: i32, y: i32 }, ChangeColor(i32, i32, i32) }
fn main() {
    let p = Point { x: 0, y: 7, z: 9 };
    let Point { x, .. } = p;
    assert_eq!(x, 0);
    let q = Point { x: 3, y: 7, z: 9 };
    match q {
        Point { x, y: 0, .. } => panic!("x axis"),
        Point { x: 0, y, .. } => panic!("y axis"),
        Point { x, y, .. } => assert_eq!((x, y), (3, 7)),
    }
    let msg = Msg::ChangeColor(1, 2, 3);
    match msg { Msg::ChangeColor(r, g, b) => assert_eq!(r + g + b, 6), _ => {} }
}
""")

case("ch18_if_let_chain_and_let_else", "Ch18", """
fn main() {
    let favorite_color: Option<&str> = None;
    let is_tuesday = false;
    let age: Result<u8, _> = "34".parse();
    if let Some(color) = favorite_color {
        print!("{}", color);
    } else if is_tuesday {
        print!("tue");
    } else if let Ok(age) = age {
        if age > 30 { print!("purple"); } else { print!("orange"); }
    } else {
        print!("blue");
    }
    let Some(v) = Some(4) else { return; };
    print!("{}", v);
}
""", expect_out="purple4")

case("ch18_range_or_guard_and_at_binding", "Ch18", """
struct Point { x: i32, id: i32 }
fn main() {
    let x = 7;
    let msg = match x { 1 | 2 => "small", 3..=9 if x % 2 == 1 => "odd mid", _ => "other" };
    assert_eq!(msg, "odd mid");
    let p = Point { x: 1, id: 5 };
    match p.id {
        id_variable @ 3..=7 => print!("Found an id in range: {}", id_variable),
        _ => print!("other"),
    }
}
""", expect_out="Found an id in range: 5")

case("ch18_tuple_rest_pattern", "Ch18", """
fn main() {
    let numbers = (2, 4, 8, 16, 32);
    match numbers {
        (first, .., last) => print!("{} {}", first, last),
    }
}
""", expect_out="2 32",
    xfail="tuple rest patterns in the middle are rejected")

case("ch18_slice_rest_pattern", "Ch18", """
fn main() {
    let arr = [1, 2, 3, 4];
    match arr { [first, .., last] => print!("{} {}", first, last), _ => print!("no") }
}
""", expect_out="1 4",
    xfail="slice rest patterns are rejected by the parser")

case("ch18_underscore_does_not_move", "Ch18", """
fn main() {
    let s = Some(String::from("Hello!"));
    if let Some(_) = s { print!("found "); }
    print!("{:?}", s);
}
""", expect_out='found Some("Hello!")')

# ---------------------------------------------------------------------------
# Chapter 19: Advanced Features
# ---------------------------------------------------------------------------
case("ch19_unsafe_raw_pointer", "Ch19", """
unsafe fn dangerous(p: *const i32) -> i32 { *p }
fn main() {
    let x = 42;
    let r = &x as *const i32;
    assert_eq!(unsafe { dangerous(r) }, 42);
}
""")

case("ch19_operator_overload_and_default_type_param", "Ch19", """
use std::ops::Add;
#[derive(Debug, Copy, Clone, PartialEq)]
struct Point { x: i32, y: i32 }
impl Add for Point {
    type Output = Point;
    fn add(self, other: Point) -> Point { Point { x: self.x + other.x, y: self.y + other.y } }
}
trait Addable<Rhs = Self> { fn plus(self, r: Rhs) -> Self; }
struct M;
impl Addable for M { fn plus(self, _: Self) -> Self { self } }
fn main() {
    let p = Point { x: 1, y: 2 } + Point { x: 3, y: 4 };
    assert_eq!(p, Point { x: 4, y: 6 });
    let _ = M.plus(M);
}
""")

case("ch19_macros_multi_arm_repetition", "Ch19", """
macro_rules! my_vec {
    () => { Vec::new() };
    ($($x:expr),+ $(,)?) => {{
        let mut v = Vec::new();
        $( v.push($x); )+
        v
    }};
}
macro_rules! make_fn {
    ($name:ident, $e:expr) => { fn $name() -> i32 { $e } };
}
make_fn!(answer, 42);
fn main() {
    let v = my_vec![1, 2, 3];
    assert_eq!(v, vec![1, 2, 3]);
    assert_eq!(answer(), 42);
}
""")

case("ch19_function_pointer_and_type_alias", "Ch19", """
type Num = i32;
fn add_one(x: i32) -> i32 { x + 1 }
fn do_twice(f: fn(i32) -> i32, x: i32) -> i32 { f(f(x)) }
fn main() {
    let f: fn(i32) -> i32 = add_one;
    let n: Num = do_twice(f, 5);
    assert_eq!(n, 7);
}
""")

case("ch19_trait_method_disambiguation", "Ch19", """
trait Pilot { fn fly(&self) -> &str; }
trait Wizard { fn fly(&self) -> &str; }
struct Human;
impl Pilot for Human { fn fly(&self) -> &str { "pilot" } }
impl Wizard for Human { fn fly(&self) -> &str { "wizard" } }
impl Human { fn fly(&self) -> &str { "human" } }
fn main() {
    let p = Human;
    print!("{} {} {}", Pilot::fly(&p), Wizard::fly(&p), p.fly());
}
""", expect_out="pilot wizard human",
    xfail="trait method disambiguation resolves all calls to Pilot::fly")

case("ch19_dst_box_slice_indexing", "Ch19", """
fn main() {
    let b: Box<[i32]> = Box::new([10, 20, 30]);
    assert_eq!(b.len(), 3);
    assert_eq!(b[0], 10);
    assert_eq!(b[1], 20);
    assert_eq!(b[2], 30);
}
""")

case("ch19_unsafe_trait_and_blanket_impl", "Ch19", """
trait OutlinePrint { fn outline(&self) -> String; }
trait Show { fn show(&self) -> i32; }
impl<T: OutlinePrint> Show for T { fn show(&self) -> i32 { self.outline().len() as i32 } }
struct S;
impl OutlinePrint for S { fn outline(&self) -> String { String::from("hi") } }
fn main() { assert_eq!(S.show(), 2); }
""")

# ---------------------------------------------------------------------------
# Appendices
# ---------------------------------------------------------------------------
case("appendix_derivable_traits", "AppC", """
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash, Default)]
struct S { x: i32 }
fn main() {
    let a = S::default();
    let b = S { x: 1 };
    assert_eq!(a, S { x: 0 });
    assert!(a < b);
    let _ = (a, a.clone(), format!("{:?}", b));
}
""")


# ---------------------------------------------------------------------------
# Runner
# ---------------------------------------------------------------------------
def run_one(case):
    with tempfile.NamedTemporaryFile(mode="w", suffix=".rs", delete=False) as f:
        f.write(case.src.strip() + "\n")
        path = f.name
    try:
        try:
            res = subprocess.run([CF, path], input="hello\n",
                                 capture_output=True, text=True, timeout=10)
            rc, out, err = res.returncode, res.stdout, res.stderr
        except subprocess.TimeoutExpired:
            rc, out, err = None, "", "TIMEOUT"
        if case.mode == "compile-fail":
            ok = rc is not None and rc != 0
            if ok and case.fail_contains and case.fail_contains not in err:
                ok = False
        else:
            ok = rc == 0
            if ok and case.expect_out is not None:
                ok = out == case.expect_out
        return ok, rc, out, err
    finally:
        os.unlink(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--filter", default="", help="substring filter on case name/chapter")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    selected = [c for c in CASES
                if args.filter in c.name or args.filter in c.chapter]
    passed = xfailed = failed = xpassed = 0
    failures = []
    for c in selected:
        ok, rc, out, err = run_one(c)
        if c.xfail:
            if not ok:
                xfailed += 1
                if args.verbose:
                    print(f"XFAIL {c.chapter:5s} {c.name} ({c.xfail})")
            else:
                xpassed += 1
                print(f"XPASS {c.chapter:5s} {c.name}: fixed? remove xfail marker")
                failures.append((c, "XPASS"))
        elif ok:
            passed += 1
            if args.verbose:
                print(f"PASS  {c.chapter:5s} {c.name}")
        else:
            failed += 1
            print(f"FAIL  {c.chapter:5s} {c.name} rc={rc}")
            msg = (err or out).strip().splitlines()[-3:]
            print("      " + " | ".join(msg)[:400])
            failures.append((c, "FAIL"))

    print(f"\nbook tests: {passed} passed, {xfailed} xfailed, "
          f"{failed} failed, {xpassed} xpassed (of {len(selected)})")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
