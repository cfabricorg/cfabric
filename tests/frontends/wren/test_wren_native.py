#!/usr/bin/env python3
"""Native dynamic Wren slice tests, including differential checks vs hosted VM."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")


def run(args, cwd=None, env=None):
    e = os.environ.copy()
    if env:
        e.update(env)
    return subprocess.run(args, cwd=cwd, env=e, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True)


DIFF_CASES = [
    ("classes_reference_semantics", "3\n13\ncounter\n3.5\ninstance of Empty\nEmpty\n", r"""
class Counter {
  construct new(start) {
    _n = start
  }
  add(x) {
    _n = _n + x
  }
  value { _n }
  toString { "counter" }
}
var c = Counter.new(1)
c.add(2)
System.print(c.value)
var d = c
d.add(10)
System.print(c.value)
System.print(d)
System.print(7 / 2)
class Empty {
  construct new() {}
}
System.print(Empty.new())
System.print(Empty)
"""),
    ("globals_statics_overloads", "55\n15\n12\n10\nSelfTest\n", r"""
var offset = 10
class Math {
  static fib(n) {
    if (n < 2) return n
    return fib(n - 1) + fib(n - 2)
  }
  static add(a) {
    return a + 10
  }
  static add(a, b) {
    return a + b
  }
}
System.print(Math.fib(10))
System.print(Math.add(5))
System.print(Math.add(5, 7))
System.print(offset)
class SelfTest {
  static who { this }
}
System.print(SelfTest.who)
"""),
    ("dynamic_class_values_and_ic", "3\nA\n6\nB\n6\nB\n", r"""
class A {
  construct new(v) { _v = v }
  v { _v }
  show { "A" }
}
class B {
  construct new(v) { _v = v * 2 }
  v { _v }
  show { "B" }
}
var cls = A
var x = cls.new(3)
var i = 0
while (i < 3) {
  System.print(x.v)
  System.print(x.show)
  if (i == 0) {
    x = B.new(3)
  }
  i = i + 1
}
"""),
    ("chained_calls_and_fields", "10\n5\n", r"""
class Point {
  construct new(x, y) {
    _x = x
    _y = y
  }
  x { _x }
  y { _y }
  scale(k) {
    _x = _x * k
    _y = _y * k
    return this
  }
  sum { _x + _y }
}
var p = Point.new(2, 3).scale(2)
System.print(p.x + p.y)
System.print(Point.new(1, 4).sum)
"""),
    ("lists_maps_iteration", '[1, 2, 3]\n2\n20\n4\n28\n[[1, 2, 9], [3]]\n1\nnull\n3\ntrue\n0\n0\n', r"""
var xs = [1, 2, 3]
System.print(xs)
System.print(xs[1])
xs[1] = 20
System.print(xs[1])
xs.add(4)
System.print(xs.count)
var sum = 0
for (x in xs) {
  sum = sum + x
}
System.print(sum)
var nested = [[1, 2], [3]]
nested[0].add(9)
System.print(nested)
var m = {"a": 1, "b": 2}
System.print(m["a"])
System.print(m["missing"])
m["c"] = 3
m["a"] = 10
System.print(m.count)
System.print(m.containsKey("b"))
var empty = []
var em = {}
System.print(empty.count)
System.print(em.count)
"""),
    ("maps_rehash_and_key_types", '400\n159200\n301\n995\ntrue\nfalse\nnull\n8\none\nstr-one\nyes\nno\nnil\nempty\nzero\ntrue\n', r"""
var big = {}
for (i in 0..199) {
  big[i] = i * 3
  big["k%(i)"] = i * 5
}
var check = 0
for (i in 0..199) {
  check = check + big[i] + big["k%(i)"]
}
for (i in 0..199) {
  if (i % 2 == 0) big[i] = big[i] + 1
}
System.print(big.count)
System.print(check)
System.print(big[100])
System.print(big["k199"])
System.print(big.containsKey(199))
System.print(big.containsKey(200))
System.print(big["missing"])

var mixed = {}
mixed[1] = "one"
mixed["1"] = "str-one"
mixed[true] = "yes"
mixed[false] = "no"
mixed[null] = "nil"
mixed[""] = "empty"
mixed[0] = "zero"
mixed[-0] = "negzero"
System.print(mixed.count)
System.print(mixed[1])
System.print(mixed["1"])
System.print(mixed[true])
System.print(mixed[false])
System.print(mixed[null])
System.print(mixed[""])
System.print(mixed[0])
System.print(mixed.containsKey(-0))
"""),
    ("inheritance_operators_setters", '2\n7\n7\n10\n-5\nfalse\n4\n8\nbase-sub\nhello\nhi bob!\n1\n9\n', r"""
class Box {
  construct new(v) { _v = v }
  v { _v }
  v=(x) {
    _v = x
    return _v
  }
  +(o) { Box.new(_v + o.v) }
}

var b = Box.new(2)
System.print(b.v)
System.print(b.v = 7)
System.print(b.v)
var c = Box.new(3)
var d = b + c
System.print(d.v)

class Neg {
  construct new(x) { _v = x }
  v { _v }
  - { Neg.new(-_v) }
  ! { _v == 0 }
}
var n = Neg.new(5)
System.print((-n).v)
System.print(!n)

class Base {
  construct new(x) { _x = x }
  construct new() { _x = 1 }
  x { _x }
  foo { "base" }
  greet { "hello" }
  louder(name) { "hi " + name }
  static make { Base.new(9) }
}
class Sub is Base {
  construct new(x) {
    super(x)
    _y = x * 2
  }
  y { _y }
  foo { super.foo + "-sub" }
  greet { super.greet }
  louder(name) { super.louder(name) + "!" }
}
var s = Sub.new(4)
System.print(s.x)
System.print(s.y)
System.print(s.foo)
System.print(s.greet)
System.print(s.louder("bob"))
var p = Base.new()
System.print(p.x)
System.print(Base.make.x)
"""),
    ("string_interpolation", 'hello item:7!\nsum=7, raw=item:7, plain=instance of Plain\nnested inner:1 done\nescaped %(\nbool=true null=null str=x\ncalc ab end\n4 and 16\n', r"""
class P {
  construct new(name, n) {
    _name = name
    _n = n
  }
  toString { "%(_name):%(_n)" }
}
class Plain {
  construct new() {}
}
var p = P.new("item", 7)
System.print("hello %(p)!")
System.print("sum=%(1 + 2 * 3), raw=%(p), plain=%(Plain.new())")
System.print("nested %("%(P.new("inner", 1))") done")
System.print("escaped \%(")
System.print("bool=%(true) null=%(null) str=%("x")")
System.print("calc %( "a" + "b" ) end")
var x = 4
System.print("%(x) and %(x * x)")
"""),
    ("primitive_builtins", "5\n2\n3\n3\n-2\n-1\ntrue\n123\n5\ntrue\ntrue\ntrue\ntrue\n", r"""
System.print((-5).abs)
System.print(2.7.floor)
System.print(2.1.ceil)
System.print(2.6.round)
System.print((-2.7).truncate)
System.print((-3).sign)
System.print(4.isInteger)
System.print(123.toString)
System.print("hello".count)
System.print("hello".contains("ell"))
System.print("hello".startsWith("he"))
System.print("hello".endsWith("lo"))
System.print(true.toString)
"""),
    ("numeric_guard_fallback", "7\ntext\n5\nab\ntrue\n", r"""
class Mixed {
  static id(x) {
    return x
  }
  static add(a, b) {
    return a + b
  }
}
System.print(Mixed.id(7))
System.print(Mixed.id("text"))
System.print(Mixed.add(2, 3))
System.print(Mixed.add("a", "b"))
System.print(Mixed.id(true))
"""),
    ("argument_order", "a\nb\nc\nabc\n", r"""
class Trace {
  construct new() {
    _s = ""
  }
  mark(x) {
    _s = _s + x
    return x
  }
  s { _s }
  static take(a, b, c) {
    System.print(a)
    System.print(b)
    System.print(c)
  }
}
var t = Trace.new()
Trace.take(t.mark("a"), t.mark("b"), t.mark("c"))
System.print(t.s)
"""),
    ('closures_upvalues', '720\n113\n3\n3\n0\n100\n200\n8\n12\n12\n36\n', r"""
var fact = null
fact = Fn.new {|n|
  if (n < 2) return 1
  return n * fact.call(n - 1)
}
System.print(fact.call(6))

var make = Fn.new {|a|
  var b = a * 2
  return Fn.new {|c|
    return Fn.new {|d| a + b + c + d }
  }
}
var mid = make.call(1)
var inner = mid.call(10)
System.print(inner.call(100))

var pair = Fn.new {
  var n = 0
  var inc = Fn.new {
    n = n + 1
    return n
  }
  var get = Fn.new { n }
  inc.call()
  inc.call()
  return [inc, get]
}
var ps = pair.call()
System.print(ps[0].call())
System.print(ps[1].call())

var fs = []
var i = 0
while (i < 3) {
  var captured = i
  fs.add(Fn.new { captured * 100 })
  i = i + 1
}
System.print(fs[0].call())
System.print(fs[1].call())
System.print(fs[2].call())

class Holder {
  construct new() { _fns = [] }
  add(x) { _fns.add(Fn.new { x + 1 }) }
  sum() {
    var t = 0
    for (f in _fns) {
      t = t + f.call()
    }
    return t
  }
  withBlock(fn) { fn.call(3) }
  blockCall(x) { this.withBlock {|y| y * x } }
}
var h = Holder.new()
h.add(1)
h.add(5)
System.print(h.sum())
System.print(h.blockCall(4))

class Counter2 {
  construct new() { _n = 10 }
  maker { Fn.new { _n = _n + 1 } }
  n { _n }
}
var cnt = Counter2.new()
var bump = cnt.maker
bump.call()
bump.call()
System.print(cnt.n)

var ab = Fn.new {|a, b, c, d, e, f, g, h| a + b + c + d + e + f + g + h }
System.print(ab.call(1,2,3,4,5,6,7,8))
"""),
    ('closures_recursion_static_shared', '120\n17\n19\n3\n3\n', r"""
var makeFact = Fn.new {
  var f = null
  f = Fn.new {|n|
    if (n < 2) return 1
    return n * f.call(n - 1)
  }
  return f
}
var mf = makeFact.call()
System.print(mf.call(5))

class Util {
  static make(n) { Fn.new {|x| x + n } }
  static run(f, x) { f.call(x) }
}
var u = Util.make(10)
System.print(u.call(7))
System.print(Util.run(u, 9))

var shared = null
var makeTwo = Fn.new {
  var x = 0
  shared = Fn.new {
    x = x + 1
    return x
  }
  return Fn.new { x }
}
var reader = makeTwo.call()
shared.call()
shared.call()
System.print(shared.call())
System.print(reader.call())
"""),
    ('closure_blocks_and_interpolation', '110\n5\nmsg v: 9\n5\n12\n14\n', r"""
class Calc {
  construct new(base) { _base = base }
  applyWith(x, fn) { fn.call(x) + _base }
  twice(fn) { fn.call(fn.call(3)) }
  base { _base }
}
var c = Calc.new(100)
System.print(c.applyWith(5) {|x| x * 2 })
System.print(c.twice {|x| x + 1 })
var text = "v"
var mk = Fn.new {|x| "msg %(text): %(x)" }
System.print(mk.call(9))
var inc = Fn.new {|x|
  x = x + 1
  return x
}
System.print(inc.call(4))
var outer = Fn.new {|start|
  var n = start
  return Fn.new {
    n = n + 2
    return n
  }
}
var step = outer.call(10)
System.print(step.call())
System.print(step.call())
"""),
    ("fibers_yield_resume_nested", 'false\nstart 5\n10\nfalse\nafter 7\n9\ntrue\n4\n10\ninner-y\nouter-y\ninner-done\nouter-done\ntrue\ninstance of Fiber\n', r"""
var f = Fiber.new {|x|
  System.print("start %(x)")
  var y = Fiber.yield(x * 2)
  System.print("after %(y)")
  return 9
}
System.print(f.isDone)
System.print(f.call(5))
System.print(f.isDone)
System.print(f.call(7))
System.print(f.isDone)
var g = Fiber.new {|x| x + 1 }
System.print(g.call(3))
var h = Fiber.new { 10 }
System.print(h.call())
var nested = Fiber.new {
  var inner = Fiber.new {
    Fiber.yield("inner-y")
    return "inner-done"
  }
  System.print(inner.call())
  Fiber.yield("outer-y")
  System.print(inner.call())
  return "outer-done"
}
System.print(nested.call())
System.print(nested.call())
System.print(nested.isDone)
System.print(nested)
"""),
    ("fibers_stored_and_gc", '120\ntrue\ninstance of Fiber\n', r"""
var fs = []
for (i in 1..20) {
  fs.add(Fiber.new {|x|
    var a = "a%(x)"
    Fiber.yield(a)
    return a + "b"
  })
}
var total = 0
for (i in 0..19) {
  var f = fs[i]
  var s = f.call(i)
  total = total + s.count
  var t = f.call()
  total = total + t.count
}
System.print(total)
System.print(fs[5].isDone)
System.print(fs[5].toString)
"""),
    ("fibers_try_transfer_errors", 'f start\ny1\nfalse\nnull\nf got 9\n123\ntrue\n123\nw start\nto-main\nw got resume\n7\ng start\nString does not implement \'nope\'.\nString does not implement \'nope\'.\n', r"""
var f = Fiber.new {
  System.print("f start")
  var v = Fiber.yield("y1")
  System.print("f got " + v.toString)
  Fiber.abort(123)
}
System.print(f.try())
System.print(f.isDone)
System.print(f.error)
System.print(f.try(9))
System.print(f.isDone)
System.print(f.error)
var main = Fiber.current
var w = Fiber.new {
  System.print("w start")
  var got = main.transfer("to-main")
  System.print("w got " + got.toString)
  return 7
}
System.print(w.transfer())
System.print(w.call("resume"))
var g = Fiber.new {
  System.print("g start")
  "s".nope
}
System.print(g.try())
System.print(g.error)
"""),
    ("list_plus_multiply_gc", '[1, 2, 3, a, b, c]\n[1, 2, 3, 1, 2, 3, 1, 2, 3]\n[1, 2, 3, 4]\n[1, 2, 3]\n', r"""
System.print([1, 2, 3] + "abc")
System.print([1, 2, 3] * 3)
System.print([1, 2] + [3, 4])
var xs = [1, 2, 3]
var y = xs * 2
System.print(xs)
"""),
    ("is_type_tests", '[true, true, true, true, true, true]\n[true, true, true, true, false]\n[true, false, true, true, true, true, true, true, false, true]\n[true, true, false, false, false, false, false]\n[true, true, true, true, true, false, false]\n[true, true, true, true]\n[true, true, true, true, true, true, true]\n[true, true, false, Num]\n[true, true, yes]\n[true, false, true, false]\n', r"""
class A { construct new() {} }
class B is A { construct new() {} }
class C is B { construct new() {} }
class D { construct new() {} }
var a = A.new()
var b = B.new()
var c = C.new()
var d = D.new()
System.print([1 is Num, 1.5 is Num, "x" is String, true is Bool, null is Null, null is Object])
System.print([1 is Object, "x" is Object, true is Object, a is Object, null is Num])
System.print([a is A, a is B, b is A, b is B, b is Object, c is A, c is B, c is C, d is A, d is D])
System.print([A is Class, A is Object, A is A, B is A, C is A, C is B, A is B])
System.print([[1] is List, {} is Map, [1] is Sequence, {} is Sequence, "x" is Sequence, 1 is Sequence, 1 is Range])
var f = Fn.new {|x| x + 1}
var fb = Fiber.new { 1 }
System.print([f is Fn, f is Object, fb is Fiber, fb is Object])
System.print([System is Class, Class is Class, Object is Class, Num is Class, Num is Object, Fn is Class, Fiber is Class])
var cls = Num
var sc = String
System.print([1 is cls, "x" is sc, 1 is sc, Num])
System.print([1 is Num == true, 1 is Num && "a" is String, 1 is Num ? "yes" : "no"])
class Check {
  construct new() {}
  static isNum(x) { x is Num }
  isA(x) { x is A }
}
var chk = Check.new()
System.print([Check.isNum(7), Check.isNum("7"), chk.isA(b), chk.isA(7)])
"""),
    ("ranges_first_class", '[1..4, 1...4, 4..1, 4...1]\n[1, 4, 1, 4, true, false, 1, 4]\n[4, 3, 4, 3, 3]\n[true, true, false, false, true, false, false, false, true, true, false]\n[true, true, true, false, true, false]\n[true, range 1..4 1...4]\n[true, false, false, true]\n[10, 20, 2]\n18.5\n35\n', r"""
var r = 1..4
var e = 4..1
var x = 1...4
var d = 4...1
System.print([r, x, e, d])
System.print([r.from, r.to, r.min, r.max, r.isInclusive, x.isInclusive, e.min, e.max])
System.print([r.count, x.count, e.count, d.count, (1.5...4.5).count])
System.print([r.contains(1), r.contains(4), r.contains(5), r.contains(2.5), e.contains(2), e.contains(2.5), x.contains(4), d.contains(1), d.contains(2), (1.5..3.5).contains(2.5), (1.5..3.5).contains(2)])
System.print([r is Range, r is Sequence, r is Object, 1 is Range, Range is Class, Range is Sequence])
var rc = Range
System.print([r is rc, "range %(r) %(x)"])
System.print([r == 1..4, r == e, x == 1..3, r != x])
var m = {}
m[r] = 10
m[1...4] = 20
System.print([m[1..4], m[x], m.count])
var total = 0
for (i in 3..1) total = total + i
for (i in 3...1) total = total + i
for (i in 1.5..3.5) total = total + i
System.print(total)
var sum = 0
for (v in r) sum = sum + v
for (v in e) sum = sum + v
for (v in x) sum = sum + v
for (v in d) sum = sum + v
System.print(sum)
"""),
    ("subscript_methods", '5\n10\n9\n56\n7\n5\n6\n9\n8\n15\n20\n10\n7\n', r"""
class Box {
  construct new(xs) { _xs = xs }
  [i] { _xs[i] }
  [i]=(v) {
    _xs[i] = v
    return v + 1
  }
  [i, j] { _xs[i] * 10 + _xs[j] }
  [i, j]=(v) {
    _xs[i] = v
    _xs[j] = v + 1
    return v + 2
  }
}
class Scale {
  construct new() {}
  static [i] { i * 2 }
  static [i]=(v) { v * 3 }
}
class Base {
  construct new() { _xs = [7, 8, 9] }
  [i] { _xs[i] }
}
class Sub is Base {
  construct new() { super() }
}
var b = Box.new([4, 5, 6])
System.print(b[1])
System.print(b[0] = 9)
System.print(b[0])
System.print(b[1, 2])
System.print(b[0, 2] = 5)
System.print(b[0])
System.print(b[2])
var s = Sub.new()
System.print(s[2])
System.print(Scale[4])
System.print(Scale[4] = 5)
var xs = [1, 2, 3]
xs[1] = 20
System.print(xs[1])
var m = {"k": 3}
m["k"] = 10
System.print(m["k"])
var loop = Box.new([0, 1, 2])
var i = 0
while (i < 6) {
  loop[1] = loop[1] + 1
  i = i + 1
}
System.print(loop[1])
"""),
    ("bitwise_operators", '[1, 7, 4, 16, 16]\n[4294967295, 4294967290, 0, 0, 4294967295]\n[1, 1, 1]\n[1, 4, 3]\n[2147483648, 1, 2, 4294967295]\n[1, 0, 0, 1]\n[11, 8, 2, 4294967291]\n[3, 15, 5, 28, 3]\n[11, 12, 13, 14, 15, 42]\n', r"""
System.print([5 & 3, 5 | 2, 5 ^ 1, 1 << 4, 256 >> 4])
System.print([~0, ~5, -1 & 255, -1 >> 1, ~-0.5])
System.print([4294967295 & 1, 4294967296 & 1, 2147483648 >> 31])
System.print([5.9 & 3.2, 1.9 << 2.9, 7.9 >> 1.1])
System.print([1 << 31, 1 << 32, 1 << 33, 4294967295 >> 32])
System.print([1e20 & 1, (-1e20) & 1, (0/0) & 1, (1/0) & 1])
System.print([5 & 3 | 8 ^ 2, 1 << 2 + 1, 8 >> 1 + 1, ~5 + 1])
var a = 7
System.print([a & 3, a | 8, a ^ 2, a << 2, a >> 1])
class Bits {
  construct new() {}
  &(o) { o + 1 }
  |(o) { o + 2 }
  ^(o) { o + 3 }
  <<(o) { o + 4 }
  >>(o) { o + 5 }
  ~ { 42 }
}
var b = Bits.new()
System.print([b & 10, b | 10, b ^ 10, b << 10, b >> 10, ~b])
"""),
    ("static_fields_lexical_scopes", 'null\n0\n[2, 3, 4, 4]\n[a, b]\n[0, 0]\n10\n11\n[11, 5]\n[12, 5]\n', r"""
class Counter {
  construct new(name) {
    _name = name
    if (__count == null) __count = 0
    __count = __count + 1
  }
  name { _name }
  static count { __count }
  static reset() { __count = 0 }
  next() {
    __count = __count + 1
    return __count
  }
  static reader { Fn.new { __count } }
}
System.print(Counter.count)
Counter.reset()
System.print(Counter.count)
var a = Counter.new("a")
var b = Counter.new("b")
System.print([Counter.count, a.next(), b.next(), Counter.count])
System.print([a.name, b.name])
var read = Counter.reader
Counter.reset()
System.print([Counter.count, read.call()])
class Base {
  construct new() {}
  static show { __x }
  static set(v) { __x = v }
  bump() { __x = __x + 1 }
}
class Sub is Base {
  construct new() { super() }
  static show { __x }
  static set(v) { __x = v }
}
Base.set(10)
System.print(Base.show)
var base = Base.new()
base.bump()
System.print(Base.show)
Sub.set(5)
System.print([Base.show, Sub.show])
var sub = Sub.new()
sub.bump()
System.print([Base.show, Sub.show])
"""),
    ("collection_methods_and_lazy_sequences", '1 2 3 null\n\ninstance of MapSequence\ntrue\ntrue\nm1 m2 m3 3\nm1 m2 m3 [null, null, null]\nm1 m2 m3 3\nm1 m2 m3 [null, null, null]\ninstance of WhereSequence\ntrue\nw1 w2 w3 []\nw1 w2 w3 []\nw1 w2 w3 0\n6\n11\n5\n9\ntrue\nfalse\n2\n1-2-3\n123\n[1, 2]\n[]\n[1, 2, 3]\n[3]\n[]\n1\n-1\ntrue\ntrue\nfalse\n[1, 2]\n[3, 6]\n[2]\n[4, 6]\n[20, 30]\n[a]\n[1]\n5\n1\n[1, null, 2]\nnull\n[0, {}]\n4\n[1, 2, 3, 4]\n[5, 6]\n[1, 2, 3, 4, 5, 6]\n9\n[1, 9, 2, 3, 4, 5, 6]\n9\n[1, 2, 3, 4, 5, 6]\n4\n[1, 2, 3, 5, 6]\n4\nnull\n[3, 2, 1, 5, 6]\n[3, 2, 1, 5, 6, 7, 8]\n[3, 2, 1, 5, 6, 3, 2, 1, 5, 6]\n[1, 2, 3, 4, 5]\n[5, 4, 3, 2, 1]\n[1, 1, 2, 2]\n[0, []]\n[2, 4, 6, 8]\n[3, 4]\n10\n1,2,3,4\n123\nN1-N2\n[1, 2, 3]\n{a: 1}\n', r"""
var xs = [1, 2, 3]
System.print(xs.each {|x| System.write("%(x) ")})
System.print()
var mapped = xs.map {|x|
  System.write("m%(x) ")
  x * 2
}
System.print(mapped)
System.print(mapped is MapSequence)
System.print(mapped is Sequence)
System.print(mapped.count)
System.print(mapped.toList)
System.print(mapped.count)
System.print(mapped.toList)
var filtered = xs.where {|x|
  System.write("w%(x) ")
  x > 1
}
System.print(filtered)
System.print(filtered is WhereSequence)
System.print(filtered.toList)
System.print(filtered.toList)
System.print(filtered.count)
System.print(xs.reduce {|a, b| a * b})
System.print(xs.reduce(5) {|a, b| a + b})
System.print([5].reduce {|a, b| a + b})
System.print([].reduce(9) {|a, b| a + b})
System.print([1, 2, 3].any {|x| x == 2})
System.print([1, 2, 3].all {|x| x < 3})
System.print([1, 2, 3].count {|x| x % 2 == 1})
System.print([1, 2, 3].join("-"))
System.print([1, 2, 3].join())
System.print([1, 2, 3].take(2).toList)
System.print([1, 2, 3].take(0).toList)
System.print([1, 2, 3].take(10).toList)
System.print([1, 2, 3].skip(2).toList)
System.print([1, 2, 3].skip(10).toList)
System.print([1, 2, 3].indexOf(2))
System.print([1, 2, 3].indexOf(9))
System.print([1, 2, 3].contains(3))
System.print([].isEmpty)
System.print([1].isEmpty)
System.print([1, 2, 3].map {|x| x}.take(2).toList)
System.print([1, 2, 3].take(2).map {|x| x * 3}.toList)
System.print([1, 2, 3].skip(1).take(1).toList)
System.print([1, 2, 3].map {|x| x * 2}.where {|x| x > 2}.toList)
System.print([1, 2, 3].where {|x| x > 1}.map {|x| x * 10}.toList)
var m = {"a": 1}
System.print(m.keys.toList)
System.print(m.values.toList)
var m2 = {"a": 1}
m2["b"] = 2
var total = 0
for (e in m2) {
  total = total + e.key.count + e.value
}
System.print(total)
System.print(m2.remove("a"))
System.print([m2.count, m2["a"], m2["b"]])
System.print(m2.remove("z"))
m2["c"] = 3
m2.clear()
System.print([m2.count, m2])
var l = [1, 2, 3]
System.print(l.add(4))
System.print(l)
System.print(l.addAll([5, 6]))
System.print(l)
System.print(l.insert(1, 9))
System.print(l)
System.print(l.removeAt(1))
System.print(l)
System.print(l.remove(4))
System.print(l)
System.print(l.indexOf(6))
System.print(l.swap(0, 2))
System.print(l)
System.print(l + [7, 8])
System.print(l * 2)
System.print([5, 1, 4, 2, 3].sort())
System.print([5, 1, 4, 2, 3].sort {|a, b| a > b})
System.print([1, 2, 1, 2].sort {|a, b| a < b})
l.clear()
System.print([l.count, l])
System.print((1..4).map {|x| x * 2}.toList)
System.print((1..4).where {|x| x > 2}.toList)
System.print((1..4).reduce {|a, b| a + b})
System.print((1..4).join(","))
var it = [1, 2, 3].iterate(null)
while (it is Num) {
  System.write([1, 2, 3].iteratorValue(it))
  it = [1, 2, 3].iterate(it)
}
System.print()
class Named {
  construct new(v) { _v = v }
  toString { "N%(_v)" }
}
System.print([Named.new(1), Named.new(2)].join("-"))
System.print([1, 2, 3].toString)
System.print({"a": 1}.toString)
"""),
    ("control_flow_and_values", "12\n10\nabcd\ntrue\nnull\nxy\ntrue\nyes\n5\n", r"""
var total = 0
for (i in 1..5) {
  if (i == 3) continue
  total = total + i
}
System.print(total)
var n = 0
var j = 1
while (j <= 4) {
  n = n + j
  j = j + 1
  if (j == 5) break
}
System.print(n)
System.print("ab" + "cd")
System.print("ab" == "ab")
System.print(null)
System.write("x")
System.write("y")
System.print()
System.print(true && !false)
System.print(1 < 2 ? "yes" : "no")
var z = 2
z = z * 3
z = z - 1
System.print(z)
"""),
    ("strings_and_slicing", '[15, false, true]\n,\n[1, [128]]\n[ello, ell, ! 😀, Hello, Wörld! 😀, Hello, Wörld! 😀, dlröW ,olleH]\ntrue\ntrue\ntrue\ntrue\n19\n15\n[72, 101, 108, 108, 111, 44, 32, 87, 195, 182, 114, 108, 100, 33, 32, 240, 159, 152, 128]\n[72, 101, 108, 108, 111, 44, 32, 87, 246, 114, 108, 100, 33, 32, 128512]\n[128, -1, 72, 108]\n[2, 11, -1, -1, 0]\n[true, false, true, true, true]\ninstance of StringByteSequence\ninstance of StringCodePointSequence\n[73, 102, 109, 109]\n[5, [a, b, , c, ]]\n[1, [abc]]\n[a+b+c, xyxyxy, abc]\n[hi, hi, hixx, xxhi]\n[abc, abcéé, ééabc]\n[, , abc]\n[ababab, , ]\né😀\nA\n[1, [169], [-1]]\né\n[true, true, 15]\ne-o-,- \n[HH, ee, ll]\nHello, Wörld! 😀\n15\n15\nHello, Wörld! 😀\n[0, 1, [97], [97]]\n[1, 1, [195, 169], [233]]\n[2, 1, [169], [-1]]\n[3, 1, [226, 130, 172], [8364]]\n[4, 1, [130], [-1]]\n[5, 1, [172], [-1]]\n[6, 1, [240, 159, 152, 128], [128512]]\n[7, 1, [159], [-1]]\n[8, 1, [152], [-1]]\n[9, 1, [128], [-1]]\n[10, 1, [98], [98]]\n[é€😀, é€, 😀b, €éa, ]\n[97, 233, -1, 8364, -1]\n[98, 234, 8365, 128513, 99]\n', r"""var s = "Hello, Wörld! 😀"
System.print([s.count, s.isEmpty, "".isEmpty])
System.print(s[5])
System.print([s[-1].count, s[-1].bytes.toList])
System.print([s[1..4], s[1...4], s[-6..-1], s[0..-1], s[0...-1], s[12..0]])
System.print(s.bytes is Sequence)
System.print(s.bytes is StringByteSequence)
System.print(s.codePoints is Sequence)
System.print(s.codePoints is StringCodePointSequence)
System.print(s.bytes.count)
System.print(s.codePoints.count)
System.print(s.bytes.toList)
System.print(s.codePoints.toList)
System.print([s.bytes[-1], s.codePoints[-2], s.bytes[0], s.codePoints[2]])
System.print([s.indexOf("l"), s.indexOf("l", 4), s.indexOf("l", -5), s.indexOf("zzz"), s.indexOf("")])
System.print([s.contains("Wörld"), s.contains("nope"), s.contains(""), s.startsWith("Hello"), s.endsWith("😀")])
System.print(s.bytes.toString)
System.print(s.codePoints.toString)
System.print(s.bytes.map {|x| x + 1}.take(4).toList)
var parts = "a,b,,c,".split(",")
System.print([parts.count, parts])
System.print(["".split(",").count, "abc".split("x")])
System.print(["a--b--c".replace("--", "+"), "aaa".replace("a", "xy"), "abc".replace("z", "x")])
System.print(["  hi \t\n".trim(), "xxhixx".trim("x"), "xxhixx".trimStart("x"), "xxhixx".trimEnd("x")])
System.print(["ééabcéé".trim("é"), "ééabcéé".trimStart("é"), "ééabcéé".trimEnd("é")])
System.print(["xxx".trim("x"), "".trim(), "abc".trim("")])
System.print(["ab" * 3, "ab" * 0, "" * 5])
System.print(String.fromCodePoint(233) + String.fromCodePoint(128512))
System.print(String.fromByte(65))
var inv = String.fromByte(169)
System.print([inv.count, inv.bytes.toList, inv.codePoints.toList])
System.print(String.fromByte(195) + String.fromByte(169))
System.print([s.all {|c| c != "" }, s.any {|c| c == "W"}, s.count {|c| c.count == 1}])
System.print(s.where {|c| c != "l"}.take(5).skip(1).join("-"))
System.print(s.map {|c| c + c}.take(3).toList)
System.print(s.reduce("") {|a, c| a + c})
System.print(s.toList.count)
var chars = []
s.each {|c| chars.add(c)}
System.print(chars.count)
System.print(chars.join(""))
var cs = "aé€😀b"
for (i in 0..10) {
  var r = cs[i]
  System.print([i, r.count, r.bytes.toList, r.codePoints.toList])
}
System.print([cs[1..6], cs[1...6], cs[-5..-1], cs[3..0], cs[0...0]])
var cps = cs.codePoints
var out = []
for (i in 0...cps.count) out.add(cps[i])
System.print(out)
System.print(cps.map {|c| c + 1}.toList)
"""),
    ("list_slicing_and_negative_indices", '[[2, 3, 4], [2, 3], [4, 5], [4, 3, 2], [1, 2, 3, 4, 5], [1, 2, 3, 4]]\n[[], [], [], [5], [], [4, 3]]\n[[], [], [], [1], [1], []]\n[[1, 2, 3, 4, 5, 9], [1, 2, 3, 4, 5]]\n[1, 2, 3, 4, 42]\n[1, 2, 3, 4, 42, 99]\n[1, 2, 3, 4, 99]\n[99, 2, 3, 4, 1]\n[1, 99, [1], [4, 1]]\n[[1, 4, 3, 2, 99], [99, 2, 3, 4]]\n[[], [x, x, x]]\n[[1, 2, 3], [1, 2, 3]]\n[0, 0]\n[2, 3, 4, 5]\n[2, 3]\n[4, 5]\n[2, 3]\n[5, 4, 3, 2, 1]\n[2, 1]\n', r"""var xs = [1,2,3,4,5]
System.print([xs[1..3], xs[1...3], xs[-2..-1], xs[3..1], xs[0..-1], xs[0...-1]])
System.print([xs[2...2], xs[5..-1], xs[5...5], xs[4..-1], xs[1...1], xs[3...1]])
System.print([xs[0...0], [][0..-1], [][0...0], [1][0..-1], [1][0...1], [1][0...0]])
var copy = xs[0..-1]
copy.add(9)
System.print([copy, xs])
xs[-1] = 42
System.print(xs)
xs.insert(-1, 99)
System.print(xs)
xs.removeAt(-2)
System.print(xs)
xs.swap(-1, 0)
System.print(xs)
System.print([xs[-1], xs[-6 + 1], xs[4..-1], xs[3..-1]])
System.print([xs[-1..0], xs[0...-1]])
System.print([List.new(), List.filled(3, "x")].toString)
var filled = List.filled(2, [1, 2])
filled[0].add(3)
System.print(filled)
System.print([Map.new().count, List.new().count])
System.print([1,2,3][1..2] + [4,5])
System.print([[1,2,3], [4,5]][0][1..2])
System.print([[1,2,3], [4,5]][-1][0..-1])
var m = {"a": [1,2,3], "b": [4,5]}
System.print(m["a"][1...3])
var ys = [5,1,4,2,3]
System.print(ys.sort {|a, b| a > b})
System.print(ys[-2..-1])
"""),
    ("numeric_top_level_loops", '55\n15\n10\n14\n7.5\n25\n60\n20\n5\n0\n6\n35\n15\n27\n7\n58\n1000500\n', r"""var acc = 0
for (i in 1..10) acc = acc + i
System.print(acc)
var down = 0
for (i in 5..1) down = down + i
System.print(down)
var ex = 0
for (i in 1...5) ex = ex + i
System.print(ex)
var exd = 0
for (i in 5...1) exd = exd + i
System.print(exd)
var frac = 0
for (i in 1.5..3.5) frac = frac + i
System.print(frac)
var acc2 = 0
for (i in 1..10) {
  if (i == 3) continue
  if (i > 7) break
  acc2 = acc2 + i
}
System.print(acc2)
var nested = 0
for (i in 1..4) {
  var sum = 0
  for (j in 1..3) {
    sum = sum + i * j
  }
  nested = nested + sum
}
System.print(nested)
var wh = 0
for (i in 1..5) {
  var j = 0
  while (j < i) {
    wh = wh + j
    j = j + 1
  }
}
System.print(wh)
var tern = 0
for (i in 1..10) tern = tern + (i % 2 == 0 ? i : -i)
System.print(tern)
var negmod = 0
for (i in -5..5) negmod = negmod + (i % 3)
System.print(negmod)
var x = "start"
for (i in 1..3) { x = i * 2 }
System.print(x)
class M {
  static f(v) { v * 2 + 1 }
  static sumDown(n) {
    var s = 0
    for (i in n...0) s = s + i
    return s
  }
}
var m = 0
for (i in 1..5) m = m + M.f(i)
System.print(m)
System.print(M.sumDown(5))
var ro = 7
var rsum = 0
for (i in 1..3) rsum = rsum + ro + i
System.print(rsum)
System.print(ro)
var big = 0
var big2 = 0
for (i in 1..2000) {
  big = (big + i * 3) % 97
  big2 = big2 + i / 2
}
System.print(big)
System.print(big2)
"""),
    ("optional_random_module", "0.12640381112581\n767\n13\n1078460430\ntrue\n"
     "[11, 3, 16, 15, 13]\n"
     "[20, 8, 3, 16, 10, 4, 19, 15, 1, 12, 11, 9, 6, 17, 18, 5, 2, 7, 14, 13]\n"
     "8\ntrue\ntrue\ntrue\n313\n0.13348395953759\n", r"""
import "random" for Random
var r = Random.new([1, 2, 3, 4, 5, 6, 7, 8])
System.print(r.float())
System.print(r.int(1000))
System.print(r.int(10, 20))
System.print(r.int())
System.print(r is Random)
var r2 = Random.new(1..16)
var xs = []
for (i in 1..20) xs.add(i)
System.print(r2.sample(xs, 5))
r2.shuffle(xs)
System.print(xs)
System.print(r2.sample(xs))
var a = Random.new(12345)
var b = Random.new(12345)
System.print(a.int(1000) == b.int(1000))
System.print(a.float() == b.float())
var c = Random.new(999)
System.print(c.seed_(42) == c)
var r3 = Random.new([5, 6, 7])
System.print(r3.int(1000))
System.print(r3.float())
"""),
    ("static_super",
     "Foo\n", r"""
class Foo {
  static name { super }
}
System.print(Foo.name)
"""),
    ("nested_classes",
     "outer getter\ninner getter\ninner field\nouter field\nlocal captured\n", r"""
class Outer {
  construct new() {}
  getter { "outer getter" }
  method {
    System.print(getter)
    _field = "outer field"
    class Inner {
      construct new() {}
      getter { "inner getter" }
      method {
        _field = "inner field"
        System.print(getter)
        System.print(_field)
      }
    }
    Inner.new().method
    System.print(_field)
  }
  instance { method }
}
Outer.new().instance
class Wrapper {
  construct new() {}
  make {
    var captured = "captured"
    class Local {
      construct new() {}
      value { "local" }
    }
    return Fn.new { Local.new().value + " " + captured }
  }
}
System.print(Wrapper.new().make.call())
"""),
    ("truthiness",
     "false\nnull\ntrue\n0\nempty\ntrue\n0\nstring\n", r"""
if (false) System.print("bad") else System.print("false")
if (null) System.print("bad") else System.print("null")
if (true) System.print(true)
if (0) System.print(0)
if ("") System.print("empty")
while (false) {
  System.print("bad")
  break
}
while (null) {
  System.print("bad")
  break
}
while (true) {
  System.print("true")
  break
}
while (0) {
  System.print(0)
  break
}
while ("") {
  System.print("string")
  break
}
"""),
    ("class_attributes",
     "true\n1\nnull\n[one, 2]\n2\n[null]\n[two]\n2\n[null]\n[5]\ntrue\n", r"""
#name = ignored
class Plain {}
System.print(Plain.attributes == null)
#!key
#!dup = one
#!dup = 2
#!group(a, b=two)
class C {}
var a = C.attributes.self
System.print(a[null]["key"].count)
System.print(a[null]["key"][0])
System.print(a[null]["dup"])
System.print(a["group"].count)
System.print(a["group"]["a"])
System.print(a["group"]["b"])
class M {
  #!top
  get { 1 }
  #!x = 5
  static go(a, b) {}
}
var ma = M.attributes.methods
System.print(ma.count)
System.print(ma["get"][null]["top"])
System.print(ma["static go(_,_)"][null]["x"])
System.print(ma["get()"] == null)
"""),
    ("strings_literals_and_is_operator",
     "custom x\nA😃\n0\n18\n255\nraw \\] string\n"
     "  line one\n  line two\n", r'''
class Foo {
  construct new() {}
  is(other) { "custom " + other }
}
System.print(Foo.new() is "x")
System.print("\u0041\U0001F603")
var bytes = "\x00\x12\xff".bytes
System.print(bytes[0])
System.print(bytes[1])
System.print(bytes[2])
System.print("""raw \] string""")
var multi = """
  line one
  line two
"""
System.print(multi)
'''),
    ("language_conformance_slice",
     "null\n1\n2\n6\nCounter!\nok\nfalse\nfallback\ntruthy\nfalse\n"
     "value\n20100\nShown\n70\n70\n", r"""#!/usr/bin/env wren
class Counter {
  construct new(v) { _v = v }
  value { _v }
  next {
    _v = _v + 1
    return _v
  }
  bump(n) {
    _v = _v + n
    return _v
  }
  static label { "Counter" }
  static shout { label + "!" }
}
class Iter {
  construct new(value) { _value = value }
  iterate(it) { _value }
  iteratorValue(it) { "value" }
}
var unset
System.print(unset)
var c = Counter.new(1)
System.print(c.value)
System.print(c.next)
System.print(c.bump(4))
System.print(Counter.shout)
System.gc()
System.print(1 && "ok")
System.print(false && "bad")
System.print(null || "fallback")
System.print(0 ? "truthy" : "falsey")
System.print(!0)
var seen = ""
for (v in Iter.new(true)) {
  seen = v
  break
}
System.print(seen)
var total = 0
for (i in 1..200) {
  total = total + i
}
System.print(total)
class Show {
  static toString { "Shown" }
}
System.print(Show)
var big = []
var m = {}
var i = 0
while (i < 70) {
  big.add(i)
  m["k" + i.toString] = i
  i = i + 1
}
System.print(big.count)
System.print(m.count)
"""),
]


def main():
    with tempfile.TemporaryDirectory() as tmp:
        for name, expected, source in DIFF_CASES:
            src = os.path.join(tmp, name + ".wren")
            with open(src, "w") as f:
                f.write(source)
            rh = run([CFABRIC, "--lang=wrenvm", src])
            if rh.returncode != 0 or rh.stdout != expected:
                print(f"FAIL hosted oracle {name}: rc={rh.returncode} "
                      f"out={rh.stdout!r} err={rh.stderr!r}")
                return 1
            rn = run([CFABRIC, "--lang=wren-native", src])
            if rn.returncode != 0 or rn.stdout != expected:
                print(f"FAIL native {name}: rc={rn.returncode} "
                      f"out={rn.stdout!r} err={rn.stderr!r}")
                return 1
            rg = run([CFABRIC, "--lang=wren-native", src],
                     env={"CF_WREN_NATIVE_GC_STRESS": "1"})
            if rg.returncode != 0 or rg.stdout != expected:
                print(f"FAIL native-gc-stress {name}: rc={rg.returncode} "
                      f"out={rg.stdout!r} err={rg.stderr!r}")
                return 1
            print(f"PASS {name} (native == hosted VM; GC stress)")
        # One case compiled to a real standalone native executable.
        first = os.path.join(tmp, DIFF_CASES[0][0] + ".wren")
        exe = os.path.join(tmp, "native_exe")
        r = run([CFABRIC, "--lang=wren-native", "-o", exe, first],
                 env={"PATH": "/nonexistent"})
        if r.returncode != 0:
            print(f"FAIL native executable compile: {r.stderr}")
            return 1
        r = run([exe])
        if r.stdout != DIFF_CASES[0][1]:
            print(f"FAIL native executable output: {r.stdout!r}")
            return 1
        print("PASS native executable (-o)")

        # Very large list and map literals are emitted safely beyond old fixed
        # codegen stack arrays and run under GC stress.
        lit_items = ",".join(str(i) for i in range(200))
        lit_map = ",".join('"k%d":%d' % (i, i) for i in range(70))
        lit_src = ("var xs = [" + lit_items + "]\n"
                   "var m = {" + lit_map + "}\n"
                   "System.print(xs.count)\n"
                   "System.print(xs[127])\n"
                   "System.print(m.count)\n"
                   "System.print(m[\"k69\"])\n")
        lit_path = os.path.join(tmp, "large_literals.wren")
        with open(lit_path, "w") as f:
            f.write(lit_src)
        rl = run([CFABRIC, "--lang=wren-native", lit_path],
                 env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        if rl.returncode != 0 or rl.stdout != "200\n127\n70\n69\n":
            print(f"FAIL large literals: rc={rl.returncode} "
                  f"out={rl.stdout!r} err={rl.stderr!r}")
            return 1
        print("PASS large list/map literals (GC stress)")

        random_src = os.path.join(tmp, "optional_random_module.wren")
        random_exe = os.path.join(tmp, "random_exe")
        r = run([CFABRIC, "--lang=wren-native", "-o", random_exe, random_src],
                 env={"PATH": "/nonexistent"})
        if r.returncode != 0:
            print(f"FAIL random executable compile: {r.stderr}")
            return 1
        r = run([random_exe])
        expected_random = dict((n, e) for n, e, _ in DIFF_CASES)["optional_random_module"]
        if r.stdout != expected_random:
            print(f"FAIL random executable output: {r.stdout!r}")
            return 1
        print("PASS optional random executable (-o; no source tree at runtime)")

        # Allocation-heavy loop: nested getters, field replacement and string
        # concatenation must survive collect-on-every-allocation without
        # exhausting roots or growing the heap indefinitely.
        gc_src = r"""
class Node {
  construct new(v) {
    _v = v
  }
  v { _v }
  toString { "n" }
}
class Holder {
  construct new(x) {
    _x = x
  }
  set(x) {
    _x = x
  }
  get { _x }
}
var h = Holder.new(Node.new(0))
var i = 0
var total = 0
while (i < 2000) {
  var n = Node.new(i)
  h.set(n)
  var s = "a" + "b"
  total = total + h.get.v
  i = i + 1
}
System.print(total)
System.print(h.get.v)
System.print(h.get)
"""
        gc_src_path = os.path.join(tmp, "gc_alloc.wren")
        with open(gc_src_path, "w") as f:
            f.write(gc_src)
        gc_expected = "1999000\n1999\nn\n"
        rg = run([CFABRIC, "--lang=wren-native", gc_src_path],
                 env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        if rg.returncode != 0 or rg.stdout != gc_expected:
            print(f"FAIL allocation/GC stress: rc={rg.returncode} "
                  f"out={rg.stdout!r} err={rg.stderr!r}")
            return 1
        print("PASS allocation loop under GC stress")

        # Closure/cell allocation and retention across collections under GC stress.
        gc_fn_src = r"""
var keep = []
var total = 0
for (i in 1..300) {
  var f = Fn.new {|x| x + i }
  keep.add(f)
  total = total + f.call(1)
}
for (i in 0..299) {
  total = total + keep[i].call(i)
}
System.print(keep.count)
System.print(keep[0].call(10))
System.print(keep[299].call(0))
System.print(total)
"""
        gc_fn_path = os.path.join(tmp, "gc_closures.wren")
        with open(gc_fn_path, "w") as f:
            f.write(gc_fn_src)
        gc_fn_expected = "300\n11\n300\n135450\n"
        rg = run([CFABRIC, "--lang=wren-native", gc_fn_path],
                 env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        if rg.returncode != 0 or rg.stdout != gc_fn_expected:
            print(f"FAIL closure/GC stress: rc={rg.returncode} "
                  f"out={rg.stdout!r} err={rg.stderr!r}")
            return 1
        print("PASS closure loop under GC stress")

        # Numeric instance methods/getters and compact bytecode deopt: exercise
        # the C fast path, natural guard failure and the forced-deopt bytecode
        # path under GC stress and in a standalone -o executable.
        deopt_src = r"""
class Acc {
  construct new(v) { _v = v }
  v { _v }
  v=(n) {
    _v = n
    return _v
  }
  add(n) { _v = _v + n }
  bump { _v = _v + 1 }
  twice { _v * 2 }
  static id(v) { v }
  static add2(a, b) { a + b }
  static fib(n) {
    if (n < 2) return n
    return fib(n - 1) + fib(n - 2)
  }
  static bits(a, b) {
    var x = (a & b) + (a | b)
    var y = (a ^ b) + (a << 2) + (b >> 1)
    return x + y + (~a)
  }
  static loops(n) {
    var s = 0
    for (i in 1..n) {
      if (i == 3) continue
      if (i == 6) break
      s = s + i
    }
    var j = 0
    while (j < n) {
      j = j + 1
      if (j == 2) continue
      s = s + j
    }
    return s > 20 ? s : s + 100
  }
}
class SubAcc is Acc {
  construct new(v) { super(v) }
}
class Clo {
  construct new(v, w) {
    _v = v
    _w = w
  }
  w { _w }
  make(start) {
    var n = start
    return Fn.new {|k|
      n = n + k
      _w = _w + 1
      if (_v == k) return 100
      return n + _w
    }
  }
  makeCell(tag) {
    var cell = tag
    return Fn.new {|k|
      _w = _w + 1
      if (cell == k) return 100
      return _w
    }
  }
  makeInc(start) {
    var c = start
    return Fn.new {|k|
      c = c + k
      _w = _w + c
      return c + _w
    }
  }
  makeLoop(start) {
    var c = start
    return Fn.new {|k|
      var s = 0
      for (i in 1..k) {
        s = s + i
        c = c + i
        if (i == 2) {
          if (_v == i) s = s + 100
        }
      }
      return s + c + _w
    }
  }
}
class Mid {
  construct new(a, b) {
    _a = a
    _b = b
  }
  a { _a }
  b { _b }
  calc(n) {
    _a = _a + n
    var t = n * 2
    var same = (t == _b)
    if (same) return 1
    return 2
  }
  chain(x) {
    _a = _a + 1
    return Mid.helper(x, _b)
  }
  pick(n) {
    _a = _a + 1
    var t = n * 3
    return (_b == t) ? 100 : 200
  }
  spin(k) {
    var s = 0
    var i = 0
    while (i < k) {
      s = s + i
      i = i + 1
      if (i == 2) {
        if (i == _b) s = s + 1
      }
    }
    return s
  }
  total(k) {
    var s = 0
    var eq = 0
    for (i in 1..k) {
      s = s + i
      if (i == 1) {
        if (i == _b) eq = 1
      }
    }
    return s + eq
  }
  static helper(a, b) {
    return a
  }
}
var a = Acc.new(4)
System.print(a.v)
System.print(a.add(2))
a.bump
System.print(a.v)
System.print(a.v = 9)
System.print(a.v)
System.print(a.twice)
System.print(Acc.id(7))
System.print(Acc.id("text"))
System.print(Acc.add2("a", "b"))
System.print(Acc.add2(3, 4))
System.print(Acc.fib(10))
System.print(Acc.bits(6, 3))
System.print(Acc.bits(7, 1))
System.print(Acc.loops(10))
var sa = SubAcc.new(5)
System.print(sa.v)
sa.add(1)
System.print(sa.v)
var strAcc = Acc.new("x")
System.print(strAcc.v)
strAcc.v = "y"
System.print(strAcc.v)
var m1 = Mid.new(5, 10)
System.print(m1.calc(3))
System.print(m1.a)
var m2 = Mid.new(5, "no")
System.print(m2.calc(3))
System.print(m2.a)
System.print(Mid.new(5, "no").chain(7))
var mp = Mid.new(3, "no")
System.print(mp.pick(4))
System.print(mp.a)
var ms = Mid.new(0, "no")
System.print(ms.spin(4))
System.print(Mid.new(0, 2).total(5))
System.print(Mid.new(0, "no").total(5))
var mf = Fiber.new {
  var fb = Mid.new(2, "no")
  Fiber.yield(fb.total(4))
  return fb.calc(1)
}
System.print(mf.call())
System.print(mf.call())
var c1 = Clo.new(3, 10)
var cf1 = c1.make(1)
System.print(cf1.call(2))
System.print(cf1.call(1))
var c2 = Clo.new("x", 10)
var cf2 = c2.make(1)
System.print(cf2.call(2))
System.print(cf2.call(1))
var c3 = Clo.new(0, 10)
var cf3 = c3.makeCell("x")
System.print(cf3.call(2))
System.print(cf3.call(3))
var c4 = Clo.new(0, 5)
var cf4 = c4.makeInc(2)
System.print(cf4.call(3))
System.print(cf4.call(1))
var c5 = Clo.new("x", 10)
var cf5 = c5.makeLoop(1)
System.print(cf5.call(4))
System.print(cf5.call(2))
System.print(c5.w)
var c6 = Clo.new(2, 10)
var cf6 = c6.makeLoop(1)
System.print(cf6.call(4))
var cfib = Fiber.new {
  var inner = Fn.new {|x| x + 1 }
  Fiber.yield(inner.call(4))
  return inner.call(5)
}
System.print(cfib.call())
System.print(cfib.call())
"""
        deopt_path = os.path.join(tmp, "deopt_acc.wren")
        with open(deopt_path, "w") as f:
            f.write(deopt_src)
        rv = run([CFABRIC, "--lang=wrenvm", deopt_path])
        if rv.returncode != 0:
            print(f"FAIL deopt oracle: rc={rv.returncode} err={rv.stderr!r}")
            return 1
        expected_deopt = rv.stdout
        rn = run([CFABRIC, "--lang=wren-native", deopt_path])
        if rn.returncode != 0 or rn.stdout != expected_deopt:
            print(f"FAIL numeric instance/deopt: rc={rn.returncode} "
                  f"out={rn.stdout!r} err={rn.stderr!r}")
            return 1
        rg = run([CFABRIC, "--lang=wren-native", deopt_path],
                 env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        if rg.returncode != 0 or rg.stdout != expected_deopt:
            print(f"FAIL numeric instance/deopt GC stress: rc={rg.returncode} "
                  f"out={rg.stdout!r} err={rg.stderr!r}")
            return 1
        rf = run([CFABRIC, "--lang=wren-native", deopt_path],
                 env={"CF_WREN_NATIVE_FORCE_DEOPT": "1",
                      "CF_WREN_NATIVE_GC_STRESS": "1"})
        if rf.returncode != 0 or rf.stdout != expected_deopt:
            print(f"FAIL forced bytecode deopt: rc={rf.returncode} "
                  f"out={rf.stdout!r} err={rf.stderr!r}")
            return 1
        deopt_exe = os.path.join(tmp, "deopt_acc_exe")
        rc = run([CFABRIC, "--lang=wren-native", "-o", deopt_exe, deopt_path],
                 env={"PATH": "/nonexistent"})
        if rc.returncode != 0:
            print(f"FAIL deopt standalone compile: rc={rc.returncode} "
                  f"err={rc.stderr!r}")
            return 1
        rexe = run([deopt_exe], env={"PATH": "/nonexistent",
                                     "CF_WREN_NATIVE_FORCE_DEOPT": "1",
                                     "CF_WREN_NATIVE_GC_STRESS": "1"})
        if rexe.returncode != 0 or rexe.stdout != expected_deopt:
            print(f"FAIL deopt standalone run: rc={rexe.returncode} "
                  f"out={rexe.stdout!r} err={rexe.stderr!r}")
            return 1
        print("PASS numeric instance paths and compact bytecode deopt (forced + GC stress + -o)")

        # Megamorphic call-site dispatch across eight classes and two method
        # shapes, repeated enough to exercise the polymorphic cache fallback.
        mega_src = r"""
class M0 {
  construct new(v) { _v = v }
  v { _v }
  add(n) { _v + n }
}
class M1 {
  construct new(v) { _v = v }
  v { _v }
  add(n) { _v + n }
}
class M2 {
  construct new(v) { _v = v }
  v { _v }
  add(n) { _v + n }
}
class M3 {
  construct new(v) { _v = v }
  v { _v }
  add(n) { _v + n }
}
class M4 {
  construct new(v) { _v = v }
  v { _v }
  add(n) { _v + n }
}
class M5 {
  construct new(v) { _v = v }
  v { _v }
  add(n) { _v + n }
}
class M6 {
  construct new(v) { _v = v }
  v { _v }
  add(n) { _v + n }
}
class M7 {
  construct new(v) { _v = v }
  v { _v }
  add(n) { _v + n }
}
var objs = [M0.new(1), M1.new(2), M2.new(3), M3.new(4),
            M4.new(5), M5.new(6), M6.new(7), M7.new(8)]
var total = 0
var i = 0
while (i < 200) {
  var o = objs[i % 8]
  total = total + o.v + o.add(i % 7)
  i = i + 1
}
System.print(total)
"""
        mega_path = os.path.join(tmp, "mega_dispatch.wren")
        with open(mega_path, "w") as f:
            f.write(mega_src)
        rv = run([CFABRIC, "--lang=wrenvm", mega_path])
        rn = run([CFABRIC, "--lang=wren-native", mega_path])
        if (rv.returncode != 0 or rn.returncode != 0 or
                rn.stdout != rv.stdout):
            print(f"FAIL megamorphic dispatch: vm={rv.stdout!r} "
                  f"native={rn.stdout!r} err={rn.stderr!r}")
            return 1
        rg = run([CFABRIC, "--lang=wren-native", mega_path],
                 env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        if rg.returncode != 0 or rg.stdout != rv.stdout:
            print(f"FAIL megamorphic dispatch GC stress: rc={rg.returncode} "
                  f"out={rg.stdout!r} err={rg.stderr!r}")
            return 1
        print("PASS megamorphic dispatch (8 classes; GC stress)")

        # Runtime errors use exit 70, like Wren runtime failures.
        runtime_errors = [
            ('System.print(1 + "x")\n', "Right operand must be a number."),
            ("class A { f() {} }\nvar a = 1\na.nope()\n", "does not implement 'nope()'"),
            ("var f = Fn.new {|x| x}\nf.call()\n", "Function expects more arguments."),
            ("var f = Fiber.new { 1 }\nSystem.print(f.call())\nf.call()\n", "finished fiber"),
            ("var x = 1\nvar y = 2\nSystem.print(x is y)\n",
             "Right operand must be a class"),
            ('System.print(1.."x")\n', "Right hand side of range must be a number"),
            ("var x = \"a\"\nSystem.print(x..2)\n",
             "Left hand side of range must be a number"),
            ('System.print(1 & "x")\n', "Right operand must be a number"),
            ('Fiber.abort("boom")\n', "boom"),
            ("Fiber.abort(123)\n", "[error object]"),
            ('System.print("abc"[5])\n', "Subscript out of bounds"),
            ("System.print([1, 2][-3])\n", "Subscript out of bounds"),
            ("System.print([1, 2][0..5])\n", "Range end out of bounds"),
            ('System.print("a".split(""))\n', "Delimiter must be a non-empty string"),
            ('System.print("a".trim(1))\n', "Characters must be a string"),
            ('System.print("a" * -1)\n', "Count must be a non-negative integer"),
            ("System.print(String.fromCodePoint(-1))\n", "Code point cannot be negative"),
            ('System.print("a".indexOf(1))\n', "Argument must be a string"),
            ("System.print([1, 2, 3][1.5])\n", "Subscript must be an integer"),
            ("System.print([1, 2, 3][1.5..2])\n", "Range start must be an integer"),
            ('System.print("abc"[-4..1])\n', "Range start out of bounds"),
            ('import "random" for Random\nRandom.new([])\n',
             "Sequence cannot be empty"),
            ('import "random" for Random\nRandom.new([1, "x"])\n',
             "Sequence elements must all be numbers"),
            ('import "random" for Random\nRandom.new(true)\n',
             "Seed must be a number or a sequence of numbers"),
            ('import "random" for Random\nRandom.new(1).sample([])\n',
             "Not enough elements to sample"),
            ("class Sub is Range {}\n",
             "Class 'Sub' cannot inherit from built-in class 'Range'."),
            ("class Foo is 123 {}\n",
             "Class 'Foo' cannot inherit from a non-class object."),
            ("class Foo {\n  construct new() {}\n}\nFoo.new().nope(1)\n",
             "Foo does not implement 'nope(_)'."),
            ("class Foo {}\nFoo.bar\n",
             "Foo metaclass does not implement 'bar'."),
            ("var x = 1.e\n", "Num does not implement 'e'."),
            ("class Foo {\n  foreign nope\n}\n",
             "Could not find foreign method 'nope' for class Foo in module"),
            ("class Foo {\n  method() { _x = 1 }\n}\nforeign class Bar is Foo {}\n",
             "Foreign class 'Bar' may not inherit from a class with fields."),
            ("class Base {}\nclass Derived is Base {\n  construct new() {}\n"
             "  foo { super.nope(1) }\n}\nDerived.new().foo\n",
             "Base does not implement 'nope(_)'."),
        ]
        for source, needle in runtime_errors:
            src = os.path.join(tmp, "rt.wren")
            with open(src, "w") as f:
                f.write(source)
            r = run([CFABRIC, "--lang=wren-native", src])
            if r.returncode != 70 or needle not in r.stderr:
                print(f"FAIL runtime error: rc={r.returncode} err={r.stderr!r}")
                return 1
        # Upstream Wren semantics: yielding from the root fiber stops cleanly.
        yield_src = os.path.join(tmp, "yield_main.wren")
        with open(yield_src, "w") as f:
            f.write("Fiber.yield(1)\nSystem.print(\"unreachable\")\n")
        ry = run([CFABRIC, "--lang=wren-native", yield_src])
        if ry.returncode != 0 or ry.stdout != "" or ry.stderr != "":
            print(f"FAIL yield from main: rc={ry.returncode} out={ry.stdout!r} err={ry.stderr!r}")
            return 1
        # Runtime diagnostics use Wren's message line and stack-trace format.
        fmt_src = os.path.join(tmp, "runtime_format.wren")
        with open(fmt_src, "w") as f:
            f.write("class Foo {\n  construct new() {}\n}\n"
                    "Foo.new().missing(1)\n")
        rf = run([CFABRIC, "--lang=wren-native", fmt_src])
        if (rf.returncode != 70 or
                not rf.stderr.startswith("Foo does not implement 'missing(_)'.\n") or
                "runtime_format line 4] in" not in rf.stderr):
            print(f"FAIL runtime error format: rc={rf.returncode} err={rf.stderr!r}")
            return 1
        inherited_src = (
            "class Foo {\n  construct new() {\n" +
            "".join("    _f%d = %d\n" % (i, i) for i in range(1, 129)) +
            "  }\n}\nclass Bar is Foo {\n  construct new() {\n    super()\n" +
            "".join("    _g%d = %d\n" % (i, i) for i in range(1, 129)) +
            "  }\n}\nvar b = Bar.new()\n")
        inh_path = os.path.join(tmp, "inherited_fields.wren")
        with open(inh_path, "w") as f:
            f.write(inherited_src)
        ri = run([CFABRIC, "--lang=wren-native", inh_path])
        if (ri.returncode != 70 or
                "Class 'Bar' may not have more than 255 fields, including inherited ones."
                not in ri.stderr):
            print(f"FAIL inherited field limit: rc={ri.returncode} err={ri.stderr!r}")
            return 1
        print("PASS runtime errors (exit 70)")

        diagnostics = [
            ("unknown_superclass", "class A is Missing {}", "unknown superclass"),
            ("import_syntax", "import\n", "a module string"),
            ("foreign_method", "class A { foreign f() {} }", "foreign"),
            ("static_field_outside", "System.print(__x)", "outside of a class"),
            ("unknown", "System.print(nope)", "unknown variable"),
            ("static_field", "class A { static f() { _x = 1 } }", "static methods"),
            ("this_top", "System.print(this)", "only available inside"),
            ("property_set_missing", "class A {\n  construct new() { _x = 1 }\n  x { _x }\n}\nvar a = A.new()\na.x = 2\n", "does not implement 'x=(_)'"),
            ("duplicate_method", "class A {\n  f() {}\n  f() {}\n}\n", "duplicate method signature"),
            ("field_as_var", "var _x = 1\n", "cannot be used as variables"),
            ("duplicate_param_local", "class A {\n  f(a) {\n    var a = 1\n  }\n}\n", "already declared"),
            ("function_param_local", "Fn.new {|a|\n  var a = 1\n}\n", "already declared"),
            ("number_too_large", "var x = " + "9" * 309 + "\n", "too large"),
            ("hex_too_large", "var x = 0x" + "f" * 20 + "\n", "too large"),
            ("unterminated_block_comment", "var x = 1 /* /*\n*/\n",
             "unterminated block comment"),
            ("global_self_reference", "var a = a == null\n",
             "referenced before this definition"),
            ("forward_local_name", "if (false) {\n  System.print(a)\n}\nvar a = 123\n",
             "referenced before this definition"),
            ("foreign_class_field",
             "foreign class Foo {\n  bar {\n    System.print(_bar)\n    _bar = 1\n  }\n}\n",
             "foreign class"),
            ("map_key_precedence", 'var m = {\n  1 + 2: "bad"\n}\n', "':'"),
            ("conditional_nested_then", "1 ? 2 ? 3 : 4 : 5\n",
             "':' in conditional"),
            ("too_many_locals",
             "{\n" + "".join("  var a%d = %d\n" % (i, i)
                               for i in range(1, 257)) + "}\n",
             "more than 255"),
            ("too_many_parameters",
             "class Foo {\n  method(a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p,q) { 1 }\n}\n",
             "more than 16 parameters"),
            ("method_name_too_long",
             "class Foo {\n  " + "m" * 65 + " { 1 }\n}\n",
             "longer than 64"),
            ("interpolation_too_deep",
             'System.print("0 %("1 %("2 %("3 %("4 %("5 %("6 %("7 %("8 %(9)")")")")")")")")")' + "\n",
             "Interpolation may only nest 8"),
            ("too_many_fields",
             "class Foo {\n  construct new() {\n" +
             "".join("    _f%d = %d\n" % (i, i) for i in range(1, 257)) +
             "  }\n}\n",
             "A class can only have 255 fields."),
            ("call_name_too_long",
             "if (false) {\n  0." + "m" * 65 + "\n}\n",
             "longer than 64"),
            ("subscript_too_many_arguments",
             "var list = []\nlist[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17]\n",
             "more than 16 parameters"),
            ("subscript_setter_too_many_arguments",
             "var list = []\nlist[1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16] = 17\n",
             "more than 16 parameters"),
            ("semicolon_separator", 'var a = "ok"; System.print(a)\n',
             "expected an expression"),
            ("foreign_after_static",
             "class Foo {\n  static foreign method\n}\n", "must precede"),
            ("constructor_static",
             "class Foo {\n  static construct new() {}\n  construct static new() {}\n}\n",
             "constructor"),
            ("duplicate_method_errors",
             "class A {\n  f() {}\n  f() {}\n  static g() {}\n  static g() {}\n}\n",
             "duplicate method signature"),
            ("invalid_attribute_expression",
             "class A {\n  f() {\n    return #bad 1\n  }\n}\n",
             "expected an expression"),
            ("invalid_attribute_scope",
             "class A {\n  f() {\n    #bad\n    var a = 1\n  }\n}\n",
             "expected an expression"),
            ("invalid_attribute_toplevel",
             "#bad\nvar a = 1\n",
             "Attributes can only specified"),
            ("nested_break_in_method",
             "var done = false\nwhile (!done) {\n  class Foo {\n    method {\n"
             "      break\n    }\n  }\n  done = true\n}\n",
             "outside a loop"),
            ("nested_static_field",
             "class Outer {\n  foo {\n    class Inner {\n      static bar {\n"
             "        _field = 1\n      }\n    }\n  }\n}\n",
             "static methods"),
        ]
        for name, source, needle in diagnostics:
            src = os.path.join(tmp, name + ".wren")
            with open(src, "w") as f:
                f.write(source)
            r = run([CFABRIC, "--lang=wren-native", src])
            expected_rc = 70 if name == "property_set_missing" else 65
            if r.returncode != expected_rc or needle not in r.stderr:
                print(f"FAIL diagnostic {name}: rc={r.returncode} err={r.stderr!r}")
                return 1
        # Native compile diagnostics follow Wren's exit code and line format so
        # upstream diagnostics can be compared directly.
        diag_src = os.path.join(tmp, "diag_format.wren")
        with open(diag_src, "w") as f:
            f.write("System.print(nope)\n")
        rd = run([CFABRIC, "--lang=wren-native", diag_src])
        if (rd.returncode != 65 or "diag_format.wren line 1] Error" not in rd.stderr):
            print(f"FAIL diagnostic format: rc={rd.returncode} err={rd.stderr!r}")
            return 1
        multi_src = os.path.join(tmp, "multidiag.wren")
        with open(multi_src, "w") as f:
            f.write("var fn = Fn.new {\n  System.print(Foo)\n  System.print(Bar)\n}\n")
        rm = run([CFABRIC, "--lang=wren-native", multi_src])
        if (rm.returncode != 65 or "multidiag.wren line 2] Error" not in rm.stderr or
                "multidiag.wren line 3] Error" not in rm.stderr):
            print(f"FAIL multi diagnostic: rc={rm.returncode} err={rm.stderr!r}")
            return 1
        for label, source, lines in (
            ("duplicate_methods",
             "class A {\n  f() {}\n  f() {}\n  static g() {}\n  static g() {}\n}\n",
             (3, 5)),
            ("static_constructors",
             "class Foo {\n  static construct new() {}\n  construct static new() {}\n}\n",
             (2, 3)),
            ("empty_subscript_call",
             "var list = [1, 2]\nlist[]\n\"cascade\"\n",
             (2, 3)),
            ("super_top_level",
             "super.foo\nsuper\nsuper.foo(\"bar\")\nsuper(\"foo\")\n",
             (1, 2, 3, 4)),
            ("long_names",
             "var " + "i" * 65 + " = 1\nclass " + "c" * 65 + " {}\n",
             (1, 2)),
        ):
            msrc = os.path.join(tmp, label + ".wren")
            with open(msrc, "w") as f:
                f.write(source)
            rm = run([CFABRIC, "--lang=wren-native", msrc])
            if rm.returncode != 65 or any(
                    f"{label}.wren line {ln}] Error" not in rm.stderr for ln in lines):
                print(f"FAIL {label} multi diagnostic: rc={rm.returncode} "
                      f"err={rm.stderr!r}")
                return 1
        print("PASS compile diagnostics")

        # Disjoint block scopes may reuse local slots even with more than 255
        # total declarations in a module body.
        many_src = "{\n" + "".join("  var a%d = %d\n" % (i, i)
                                    for i in range(1, 256)) + "  System.print(a255)\n}\n"
        many_src += "{\n" + "".join("  var b%d = %d\n" % (i, i)
                                     for i in range(1, 256)) + "  System.print(b255)\n}\n"
        many_path = os.path.join(tmp, "many_locals.wren")
        with open(many_path, "w") as f:
            f.write(many_src)
        rm = run([CFABRIC, "--lang=wren-native", many_path])
        if rm.returncode != 0 or rm.stdout != "255\n255\n":
            print(f"FAIL reused local slots: rc={rm.returncode} "
                  f"out={rm.stdout!r} err={rm.stderr!r}")
            return 1
        print("PASS disjoint local scopes")

        # Large numeric global initializers and side-effect-free literal
        # statements stay compact enough for the native backend.
        many_vars = "".join("var g%d = %d\n" % (i, i) for i in range(1, 1201))
        many_vars += "System.print(g1200)\n"
        mv_path = os.path.join(tmp, "many_numeric_globals.wren")
        with open(mv_path, "w") as f:
            f.write(many_vars)
        rv = run([CFABRIC, "--lang=wren-native", mv_path])
        if rv.returncode != 0 or rv.stdout != "1200\n":
            print(f"FAIL many numeric globals: rc={rv.returncode} "
                  f"out={rv.stdout!r} err={rv.stderr!r}")
            return 1
        many_lits = "var f = Fn.new {\n" + "".join(
            "%d\n" % i for i in range(1, 2001)) + "  System.print(77)\n}\n"
        many_lits += "f.call()\n"
        ml_path = os.path.join(tmp, "many_literals.wren")
        with open(ml_path, "w") as f:
            f.write(many_lits)
        rl = run([CFABRIC, "--lang=wren-native", ml_path])
        if rl.returncode != 0 or rl.stdout != "77\n":
            print(f"FAIL many literal statements: rc={rl.returncode} "
                  f"out={rl.stdout!r} err={rl.stderr!r}")
            return 1
        print("PASS large constant/global layout")

        # Native profile is hosted-native only; HLS/Verilog belongs to MicroWren.
        src = os.path.join(tmp, "one.wren")
        with open(src, "w") as f:
            f.write("System.print(1)\n")
        r = run([CFABRIC, "--lang=wren-native", "--verilog", "--tb", "-o",
                 os.path.join(tmp, "one.v"), src])
        if r.returncode == 0 or "emits hosted native code only" not in r.stderr:
            print(f"FAIL verilog rejection: rc={r.returncode} err={r.stderr!r}")
            return 1
        print("PASS non-native output modes rejected")

        # Compile-time modules: relative/bare imports, aliases, imported vars,
        # imported inheritance, side-effect-once dependencies and diagnostics.
        mod_files = {
            "util.wren": """var hidden = 10
class Helper {
  static cube(n) { n * n * n }
  static add(n) { n + 5 }
}
""",
            "base.wren": """class Base {
  construct new(v) { _v = v }
  v { _v }
  label { "base" }
}
""",
            "child.wren": """import "./base" for Base
class Child is Base {
  construct new(v) { super(v * 2) }
  label { super.label + "-child" }
}
""",
            "a.wren": """class Helper {
  static tag { "A" }
}
""",
            "b.wren": """class Helper {
  static tag { "B" }
}
""",
            "shared.wren": """System.print("shared-init")
var sharedValue = 7
""",
            "left.wren": """import "./shared" for sharedValue
System.print("left-init")
var leftValue = sharedValue + 1
""",
            "right.wren": """import "./shared"
System.print("right-init")
""",
            "main.wren": """import "./util" for Helper as U
import "util" for Helper
import "./child" for Child
import "./base" for Base as B
import "./left" for leftValue
import "./right"
import "./a" for Helper as AH
import "./b" for Helper as BH
System.print(U.cube(3))
System.print(Helper.cube(4))
System.print(Helper.add(5))
var c = Child.new(3)
System.print(c.v)
System.print(c.label)
var base = B.new(9)
System.print(base.v)
System.print(leftValue)
System.print(AH.tag)
System.print(BH.tag)
""",
        }
        for fname, body in mod_files.items():
            with open(os.path.join(tmp, fname), "w") as f:
                f.write(body)
        main_mod = os.path.join(tmp, "main.wren")
        rv = run([CFABRIC, "--lang=wrenvm", main_mod])
        if rv.returncode != 0:
            print(f"FAIL module hosted oracle: rc={rv.returncode} err={rv.stderr!r}")
            return 1
        expected_mod = ("shared-init\nleft-init\nright-init\n27\n64\n10\n"
                        "6\nbase-child\n9\n8\nA\nB\n")
        if rv.stdout != expected_mod:
            print(f"FAIL module oracle output: {rv.stdout!r}")
            return 1
        rn = run([CFABRIC, "--lang=wren-native", main_mod])
        if rn.returncode != 0 or rn.stdout != expected_mod:
            print(f"FAIL module imports: rc={rn.returncode} "
                  f"out={rn.stdout!r} err={rn.stderr!r}")
            return 1
        rg = run([CFABRIC, "--lang=wren-native", main_mod],
                 env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        if rg.returncode != 0 or rg.stdout != expected_mod:
            print(f"FAIL module imports GC stress: rc={rg.returncode} "
                  f"out={rg.stdout!r} err={rg.stderr!r}")
            return 1
        mod_exe = os.path.join(tmp, "main_mod_exe")
        rn = run([CFABRIC, "--lang=wren-native", "-o", mod_exe, main_mod],
                  env={"PATH": "/nonexistent"})
        if rn.returncode != 0:
            print(f"FAIL module executable compile: {rn.stderr}")
            return 1
        rn = run([mod_exe])
        if rn.stdout != expected_mod:
            print(f"FAIL module executable output: {rn.stdout!r}")
            return 1
        print("PASS module imports (native == hosted VM; GC stress; -o)")

        # Top-level return ends module initialization early and discards value.
        early_files = {
            "early_return.wren": """System.print("early")
return 42
System.print("unreachable")
""",
            "early_main.wren": """import "./early_return"
System.print("after")
""",
        }
        for fname, body in early_files.items():
            with open(os.path.join(tmp, fname), "w") as f:
                f.write(body)
        early_main = os.path.join(tmp, "early_main.wren")
        re_h = run([CFABRIC, "--lang=wrenvm", early_main])
        re_n = run([CFABRIC, "--lang=wren-native", early_main],
                   env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        if (re_h.returncode != 0 or re_h.stdout != "early\nafter\n" or
                re_n.returncode != 0 or re_n.stdout != "early\nafter\n"):
            print(f"FAIL module top-level return: host={re_h.stdout!r} "
                  f"native={re_n.stdout!r} err={re_n.stderr!r}")
            return 1
        print("PASS module top-level return")

        # Imports inside blocks create scoped local bindings while still
        # initializing the imported module once at runtime.
        block_files = {
            "block_mod.wren": """var BlockValue = "from block module"
System.print("block-module-ran")
""",
            "block_main.wren": """var BlockValue = "outer"
if (true) {
  import "./block_mod" for BlockValue
  System.print(BlockValue)
}
System.print(BlockValue)
""",
        }
        for fname, body in block_files.items():
            with open(os.path.join(tmp, fname), "w") as f:
                f.write(body)
        block_main = os.path.join(tmp, "block_main.wren")
        rb_h = run([CFABRIC, "--lang=wrenvm", block_main])
        rb_n = run([CFABRIC, "--lang=wren-native", block_main],
                   env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        block_expected = "block-module-ran\nfrom block module\nouter\n"
        if (rb_h.returncode != 0 or rb_h.stdout != block_expected or
                rb_n.returncode != 0 or rb_n.stdout != block_expected):
            print(f"FAIL block import: host={rb_h.stdout!r} "
                  f"native={rb_n.stdout!r} err={rb_n.stderr!r}")
            return 1
        print("PASS block-scoped import")

        # Runtime module semantics: statement-order initialization, imported
        # value copies, repeated imports, and cyclic modules with null snapshots
        # and classes defined at their statement point.
        sem_files = {
            "sem_mut.wren": """var x = 1
var getX = Fn.new { x }
var setX = Fn.new {|v| x = v }
System.print("mut init %(x)")
""",
            "sem_order_a.wren": """System.print("a1")
var AVar = 1
var getAVar = Fn.new { AVar }
import "./sem_order_b" for BVar, B
System.print("a2 %(BVar)")
class A {
  static b { B }
}
System.print("a3 %(A.b)")
""",
            "sem_order_b.wren": """System.print("b1")
var BVar = 2
import "./sem_order_a" for AVar, A
System.print("b2 %(AVar) %(A)")
class B {
  static a { A }
}
System.print("b3 %(B.a)")
""",
            "sem_cycle_main.wren": """System.print("main1")
import "./sem_order_a" for A, AVar, getAVar
System.print("main2 %(AVar) %(A)")
System.print(getAVar.call())
AVar = 99
System.print("main3 %(AVar) %(getAVar.call())")
import "./sem_order_b" for BVar, B
System.print("main4 %(BVar) %(B)")
import "./sem_order_a" for AVar as AV2
System.print("main5 %(AV2)")
""",
            "sem_mut_main.wren": """import "./sem_mut" for x, getX, setX
System.print(x)
System.print(getX.call())
x = 99
System.print("main x=%(x) src=%(getX.call())")
setX.call(7)
System.print("main x=%(x) src=%(getX.call())")
""",
        }
        for fname, body in sem_files.items():
            with open(os.path.join(tmp, fname), "w") as f:
                f.write(body)
        sem_expected = {
            "sem_cycle_main.wren": (
                "main1\na1\nb1\nb2 1 null\nb3 null\na2 2\na3 B\n"
                "main2 1 A\n1\nmain3 99 1\nmain4 2 B\nmain5 1\n"),
            "sem_mut_main.wren": (
                "mut init 1\n1\n1\nmain x=99 src=1\nmain x=99 src=7\n"),
        }
        for fname, expected in sem_expected.items():
            main_sem = os.path.join(tmp, fname)
            rv = run([CFABRIC, "--lang=wrenvm", main_sem])
            if rv.returncode != 0 or rv.stdout != expected:
                print(f"FAIL module semantics oracle {fname}: "
                      f"rc={rv.returncode} out={rv.stdout!r} err={rv.stderr!r}")
                return 1
            rn = run([CFABRIC, "--lang=wren-native", main_sem])
            if rn.returncode != 0 or rn.stdout != expected:
                print(f"FAIL module semantics native {fname}: "
                      f"rc={rn.returncode} out={rn.stdout!r} err={rn.stderr!r}")
                return 1
            rg = run([CFABRIC, "--lang=wren-native", main_sem],
                     env={"CF_WREN_NATIVE_GC_STRESS": "1"})
            if rg.returncode != 0 or rg.stdout != expected:
                print(f"FAIL module semantics GC stress {fname}: "
                      f"rc={rg.returncode} out={rg.stdout!r} err={rg.stderr!r}")
                return 1
        print("PASS runtime module semantics (copies, cycles, order; GC stress)")

        missing = os.path.join(tmp, "missing_import.wren")
        with open(missing, "w") as f:
            f.write('import "./does_not_exist" for X\nSystem.print(X)\n')
        r = run([CFABRIC, "--lang=wren-native", missing])
        if r.returncode != 70 or "Could not load module" not in r.stderr:
            print(f"FAIL missing module diagnostic: rc={r.returncode} err={r.stderr!r}")
            return 1
        miss_name = os.path.join(tmp, "missing_name.wren")
        with open(miss_name, "w") as f:
            f.write('import "./util" for Nope\nSystem.print(Nope)\n')
        rv = run([CFABRIC, "--lang=wrenvm", miss_name])
        rn = run([CFABRIC, "--lang=wren-native", miss_name])
        if (rv.returncode != 70 or rn.returncode != 70 or
                "Could not find a variable named 'Nope'" not in rn.stderr):
            print(f"FAIL missing imported name: vm={rv.returncode} "
                  f"native={rn.returncode} err={rn.stderr!r}")
            return 1
        with open(os.path.join(tmp, "bad_mod.wren"), "w") as f:
            f.write("undefined\n")
        bad_main = os.path.join(tmp, "bad_mod_main.wren")
        with open(bad_main, "w") as f:
            f.write('System.print("before")\nimport "./bad_mod" for Module\n')
        rb = run([CFABRIC, "--lang=wren-native", bad_main])
        if (rb.returncode != 70 or rb.stdout != "before\n" or
                "Could not compile module" not in rb.stderr):
            print(f"FAIL module compile failure runtime: rc={rb.returncode} "
                  f"out={rb.stdout!r} err={rb.stderr!r}")
            return 1
        dup = os.path.join(tmp, "dup_import.wren")
        with open(dup, "w") as f:
            f.write('import "./util" for Helper\nimport "./a" for Helper\n')
        r = run([CFABRIC, "--lang=wren-native", dup])
        if r.returncode == 0 or "already defined" not in r.stderr:
            print(f"FAIL duplicate import diagnostic: rc={r.returncode} err={r.stderr!r}")
            return 1
        meta_import = os.path.join(tmp, "meta_import.wren")
        with open(meta_import, "w") as f:
            f.write('import "meta" for Meta\nSystem.print(Meta)\n')
        r = run([CFABRIC, "--lang=wren-native", meta_import])
        if r.returncode != 0 or r.stdout != "Meta\n":
            print(f"FAIL meta module import: rc={r.returncode} "
                  f"out={r.stdout!r} err={r.stderr!r}")
            return 1
        print("PASS module diagnostics (missing module/name, duplicate, meta import)")

        # Optional meta module: runtime source compiler/bytecode VM over the
        # native heap. Exercise eval/compile/compileExpression, classes and
        # inheritance, closures, collections, operators, caller module context,
        # getModuleVariables, GC stress and a standalone executable compiled
        # and run without host compiler tools on PATH.
        meta_mod_path = os.path.join(tmp, "meta_mod.wren")
        with open(meta_mod_path, "w") as f:
            f.write('''import "meta" for Meta
var mux = 7
class MetaMod {
  static run() {
    var c = Meta.compile("mux = mux + 5\nreturn mux")
    return c.call()
  }
  static vars() {
    return Meta.getModuleVariables("%s")
  }
}
''' % meta_mod_path[:-5])
        def wq(s):
            return '"' + s.replace('\\', '\\\\').replace('"', '\\"').replace('\n', '\\n') + '"'
        meta_main = os.path.join(tmp, "meta_main.wren")
        meta_lines = [
            'import "meta" for Meta',
            'import "./meta_mod" for MetaMod, mux',
            'var g = 10',
            'class Base {',
            '  construct new(x) { _x = x }',
            '  x { _x }',
            '  greet { "base" + _x.toString }',
            '  static plus(v) { v + 100 }',
            '}',
        ]
        def add_eval(label, src, expr=False):
            if expr:
                meta_lines.append(f'System.print("{label} " + Meta.compileExpression({wq(src)}).call().toString)')
            else:
                meta_lines.append(f'var r_{label} = Meta.compile({wq(src)}).call()')
                meta_lines.append(f'System.print("{label} " + r_{label}.toString)')
        add_eval("arith", "return 1 + 2 * 3")
        add_eval("for", "var fs = 0\nfor (fi in 1..4) { fs = fs + fi }\nreturn fs")
        add_eval("while", "var wi = 0\nvar wt = 0\nwhile (wi < 5) {\nwi = wi + 1\nif (wi == 2) continue\nif (wi == 5) break\nwt = wt + wi\n}\nreturn wt")
        add_eval("list", "var lxs = [1, 2, 3]\nlxs.add(4)\nreturn lxs.map {|x| x * 2}.toList")
        add_eval("map", "var mm = {\"a\": 1}\nmm[\"b\"] = 2\nreturn mm[\"a\"] + mm[\"b\"]")
        add_eval("range", "return (2..4).toList")
        add_eval("closure", "var cn = 0\nvar inc = Fn.new { cn = cn + 1 }\ninc.call()\ninc.call()\nreturn cn")
        add_eval("fn", "var ff = Fn.new {|a, b| a + b }\nreturn ff.call(3, 4)")
        add_eval("cls", "class A {\n construct new(x) { _x = x }\n x { _x }\n bump(k) { _x = _x + k }\n static twice(v) { v * 2 }\n}\nvar ca = A.new(5)\nca.bump(3)\nreturn A.twice(ca.x)")
        add_eval("inherit", "class B {\n construct new(x) { _x = x }\n x { _x }\n show { \"B\" + x.toString }\n}\nclass D is B {\n construct new(x) { super(x + 1) }\n show { \"D\" + super.show }\n}\nvar dd = D.new(4)\nreturn dd.show")
        add_eval("sf", "class S {\n static v { __n }\n static set(v) { __n = v }\n}\nS.set(11)\nreturn S.v")
        add_eval("ops", "class V {\n construct new(n) { _n = n }\n +(o) { V.new(_n + o.n) }\n n { _n }\n toString { \"V\" + _n.toString }\n}\nvar vo = V.new(2) + V.new(3)\nreturn vo.n")
        add_eval("sub", "class Q {\n construct new() { _v = 0 }\n [i] { _v + i }\n [i]=(x) { _v = x + i }\n}\nvar qq = Q.new()\nqq[2] = 5\nreturn qq[3]")
        add_eval("gc", "var gxs = []\nfor (gi in 1..10) { gxs.add(\"s\" + gi.toString) }\nreturn gxs.count")
        add_eval("mod", "g = g + 20\nreturn g")
        add_eval("expr", "(10 + 2) * 3", expr=True)
        meta_lines += [
            'var dyn = Meta.compile(' + wq("class Sub is Base {\n construct new(y) { super(y) }\n x { super.x + 2 }\n greet { super.greet + \"!\" }\n toString { \"sub\" + x.toString }\n}\nreturn Sub.new(5)") + ').call()',
            'System.print("dynX " + dyn.x.toString)',
            'System.print("dynGreet " + dyn.greet)',
            'System.print("dynPrint " + dyn.toString)',
            'var compiled = Fn.new {|x| x * 2 }',
            'System.print("compiledClosure " + Meta.compile("return compiled.call(21)").call().toString)',
            'System.print("staticFromEval " + Meta.compile("return Base.plus(7)").call().toString)',
            'System.print("closureThis " + Meta.compile("class C {\n construct new(v) { _v = v }\n make { Fn.new { _v + 1 } }\n}\nreturn C.new(4).make.call()").call().toString)',
            'System.print("interp " + Meta.compile("var who = \\"w\\"\\nreturn \\"hi \\%(who) \\%(1 + 2)\\"").call().toString)',
            'System.print("fiber " + Meta.compile("var fb = Fiber.new {|x|\\nFiber.yield(x + 1)\\nreturn x + 2\\n}\\nreturn fb.call(5) + fb.call(6)").call().toString)',
            'System.print("imported " + MetaMod.run().toString)',
            'System.print("muxCopy " + mux.toString)',
            'System.print("varsHas " + MetaMod.vars().contains("MetaMod").toString)',
            'System.print("varsFull " + Meta.getModuleVariables("%s").toString)' % meta_main[:-5],
            'System.print("evalNull " + Meta.eval("g = g + 1").toString)',
            'System.print("gAfter " + g.toString)',
            'var strBase = Base.new("str")',
            'System.print("metaFastFallback " + strBase.x)',
            'var badExpr = Meta.compileExpression("1 +")',
            'System.print("badExpr " + badExpr.toString)',
            'var badName = Meta.compile("return nope")',
            'System.print("badName " + badName.toString)',
            'System.print("done")',
        ]
        with open(meta_main, "w") as f:
            f.write("\n".join(meta_lines) + "\n")
        rv = run([CFABRIC, "--lang=wrenvm", meta_main])
        if rv.returncode != 0:
            print(f"FAIL meta oracle: rc={rv.returncode} err={rv.stderr!r}")
            return 1
        expected_meta = rv.stdout
        rn = run([CFABRIC, "--lang=wren-native", meta_main])
        if rn.returncode != 0 or rn.stdout != expected_meta:
            print(f"FAIL meta differential: rc={rn.returncode} "
                  f"out={rn.stdout!r} exp={expected_meta!r} err={rn.stderr!r}")
            return 1
        rg = run([CFABRIC, "--lang=wren-native", meta_main],
                 env={"CF_WREN_NATIVE_GC_STRESS": "1"})
        if rg.returncode != 0 or rg.stdout != expected_meta:
            print(f"FAIL meta GC stress: rc={rg.returncode} "
                  f"out={rg.stdout!r} err={rg.stderr!r}")
            return 1
        rf = run([CFABRIC, "--lang=wren-native", meta_main],
                 env={"CF_WREN_NATIVE_FORCE_DEOPT": "1",
                      "CF_WREN_NATIVE_GC_STRESS": "1"})
        if rf.returncode != 0 or rf.stdout != expected_meta:
            print(f"FAIL meta forced deopt: rc={rf.returncode} "
                  f"out={rf.stdout!r} exp={expected_meta!r} err={rf.stderr!r}")
            return 1
        meta_exe = os.path.join(tmp, "meta_exe")
        rc = run([CFABRIC, "--lang=wren-native", "-o", meta_exe, meta_main],
                 env={"PATH": "/nonexistent"})
        if rc.returncode != 0:
            print(f"FAIL meta standalone compile: rc={rc.returncode} "
                  f"err={rc.stderr!r}")
            return 1
        rexe = run([meta_exe], env={"PATH": "/nonexistent",
                                    "CF_WREN_NATIVE_GC_STRESS": "1"})
        if rexe.returncode != 0 or rexe.stdout != expected_meta:
            print(f"FAIL meta standalone run: rc={rexe.returncode} "
                  f"out={rexe.stdout!r} err={rexe.stderr!r}")
            return 1
        rfd = run([meta_exe], env={"PATH": "/nonexistent",
                                   "CF_WREN_NATIVE_FORCE_DEOPT": "1"})
        if rfd.returncode != 0 or rfd.stdout != expected_meta:
            print(f"FAIL meta standalone forced deopt: rc={rfd.returncode} "
                  f"out={rfd.stdout!r} err={rfd.stderr!r}")
            return 1
        print("PASS optional meta module (eval/compile/VM/inheritance; numeric fast/forced deopt; GC stress; standalone -o)")

        meta_errors = os.path.join(tmp, "meta_errors.wren")
        with open(meta_errors, "w") as f:
            f.write('import "meta" for Meta\nSystem.print("before")\nMeta.eval("return nope")\n')
        rv = run([CFABRIC, "--lang=wrenvm", meta_errors])
        rn = run([CFABRIC, "--lang=wren-native", meta_errors])
        if (rv.returncode != 70 or rn.returncode != 70 or
                rn.stdout != "before\n" or
                "Could not compile source code." not in rn.stderr):
            print(f"FAIL meta eval compile failure: vm={rv.returncode} "
                  f"native={rn.returncode} out={rn.stdout!r} err={rn.stderr!r}")
            return 1
        wrong_type = os.path.join(tmp, "meta_wrong_type.wren")
        with open(wrong_type, "w") as f:
            f.write('import "meta" for Meta\nSystem.print("before")\nMeta.eval(123)\n')
        rn = run([CFABRIC, "--lang=wren-native", wrong_type])
        if (rn.returncode != 70 or
                "Source code must be a string." not in rn.stderr):
            print(f"FAIL meta wrong type: rc={rn.returncode} err={rn.stderr!r}")
            return 1
        missing_mod = os.path.join(tmp, "meta_missing_mod.wren")
        with open(missing_mod, "w") as f:
            f.write('import "meta" for Meta\nMeta.getModuleVariables("no_such_module")\n')
        rn = run([CFABRIC, "--lang=wren-native", missing_mod])
        if (rn.returncode != 70 or
                "Could not find a module named 'no_such_module'." not in rn.stderr):
            print(f"FAIL meta missing module: rc={rn.returncode} err={rn.stderr!r}")
            return 1
        print("PASS meta error paths (compile failure, argument type, missing module)")

    print(f"PASS: {len(DIFF_CASES)} differential programs, modules, meta, errors, diagnostics, native executable")
    return 0


if __name__ == "__main__":
    sys.exit(main())
