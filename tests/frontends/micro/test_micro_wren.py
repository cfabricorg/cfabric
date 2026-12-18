#!/usr/bin/env python3
"""MicroWren frontend tests: native execution, diagnostics and scalar HLS."""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
EXAMPLE = os.path.join(ROOT, "examples", "micro", "wren", "sum_sq.wren")

POSITIVE = [
    ("classes_and_range", "385\n", r"""
class Accumulator {
  construct new() { _sum = 0 }
  add(x) { _sum = _sum + x }
  value { _sum }
}
var acc = Accumulator.new()
for (i in 1..10) acc.add(i * i)
System.print(acc.value)
"""),
    ("recursion_statics_double", "610\n6\n3.5\n", r"""
class Math {
  static fib(n) {
    if (n < 2) return n
    return fib(n - 1) + fib(n - 2)
  }
  static gcd(a, b) {
    while (b != 0) {
      var t = b
      b = a % b
      a = t
    }
    return a
  }
}
System.print(Math.fib(15))
System.print(Math.gcd(48, 18))
var d = 7.0 / 2
System.print(d)
"""),
    ("loops_break_continue", "16\n3\nyes\n", r"""
var total = 0
for (i in 1..10) {
  if (i % 2 == 0) continue
  if (i > 7) break
  total += i
}
System.print(total)
var j = 0
while (j < 3) j += 1
System.print(j)
System.print(true ? "yes" : "no")
"""),
    ("constructors_getters_statics", "10\n10\n9\n4\n6\n", r"""
class Point {
  construct new(x, y) { _x = x _y = y }
  x { _x }
  y { _y }
  sum { _x + _y }
  scale(k) {
    _x = _x * k
    _y = _y * k
  }
  static origin { Point.new(0, 0) }
  static square(n) { return n * n }
}
var p = Point.new(2, 3)
p.scale(2)
System.print(p.sum)
System.print(p.x + p.y)
var o = Point.origin
System.print(Point.square(3) + o.sum)
System.print(p.x)
System.print(p.y)
"""),
    ("overload_arity_and_implicit_self", "1\n6\n6\n", r"""
class Over {
  construct new(v) { set(v) }
  set(v) { _v = v }
  v { _v }
  twice { v + v }
  static f() { return 1 }
  static f(x) { return x + 1 }
}
var o = Over.new(3)
System.print(Over.f())
System.print(Over.f(5))
System.print(o.twice)
"""),
    ("strings_bools_and_io", "ab\n\ntrue\nfalse\nfalse\ntrue\n", r"""
System.write("a")
System.write("b")
System.print()
System.print()
System.print(true)
System.print(false)
System.print(1 > 2)
System.print("abc" == "abc")
"""),
    ("nested_comments_hex_underscores", "16\n1000\n", r"""
/* outer /* nested */ still a comment */
System.print(0x10)
var n = 1_000
System.print(n)
"""),
    ("numeric_promotion", "3.5\n2.5\n1\n", r"""
class A {
  construct new() { _x = 1 }
  add(y) { _x += y }
  x { _x }
}
var a = A.new()
a.add(2.5)
System.print(a.x)
var n = 1
n = 2.5
System.print(n)
System.print(true ? 1 : 2.5)
"""),
    # Documented v1 deviation: class values are structs, not shared references.
    ("class_value_semantics", "11\n10\n10\n", r"""
class Box {
  construct new(v) { _v = v }
  v { _v }
  set(v) { _v = v }
}
class Use {
  static bump(b) {
    b.set(b.v + 1)
    return b.v
  }
}
var a = Box.new(10)
var b = a
System.print(Use.bump(a))
System.print(a.v)
System.print(b.v)
"""),
]

NEGATIVE = [
    ("inheritance", "class A is B {}", "inheritance is outside the supported Wren subset"),
    ("list_literal", "var xs = [1, 2]", "list literals are outside the supported Wren subset"),
    ("list_index", "var xs = 1\nSystem.print(xs[0])", "indexing and subscript methods"),
    ("import", 'import "util"', "modules and import are outside the supported Wren subset"),
    ("null", "var n = null", "'null' is outside MicroWren"),
    ("interpolation", 'var s = "x %(1)"', "string interpolation is outside the supported Wren subset"),
    ("string_plus", 'var s = "a" + "b"', "string concatenation"),
    ("foreign", "class A { foreign f() {} }", "foreign classes and methods"),
    ("operator_method", "class A { +(o) { return 1 } }", "operator methods are outside the supported Wren subset"),
    ("setter_method", "class A { foo=(v) { _x = v } }", "setters are outside the supported Wren subset"),
    ("private_field", "class A { construct new() { _x = 1 } }\nvar a = A.new()\nSystem.print(a._x)", "private to its class"),
    ("temporary_getter", "class A { construct new() { _x = 1 } x { _x } }\nSystem.print(A.new().x)", "named values"),
    ("unknown_variable", "System.print(missing)", "unknown variable 'missing'"),
    ("wrong_arity", "class A { static f(x) { return x + 1 } }\nSystem.print(A.f())", "taking 0 arguments"),
    ("missing_return_path", "class A { f() { if (true) return 1 } }", "must return int on every path"),
    ("property_assignment", "class A { construct new() { _x = 1 } x { _x } }\nvar a = A.new()\na.x = 2", "assignment to properties"),
    ("static_this", "class A { static f() { return this } }", "not available in a static method"),
    ("field_in_static", "class A { static f() { _x = 1 } }", "fields cannot be used in static methods"),
    ("class_valued_field", "class B { construct new() { _v = 1 } }\nclass A { construct new(b) { _b = b } }\nvar a = A.new(B.new())", "class-valued field"),
    ("unknown_parameter", "class A { construct new() { _z = 0 } z { _z } f(x) { return 1 } }\nvar a = A.new()\nSystem.print(a.z)", "cannot infer the type of parameter 'x'"),
    ("return_top_level", "return 1", "'return' outside a method"),
    ("break_outside", "break", "'break' outside a loop"),
    ("type_mismatch", 'var x = 1\nx = "s"', "type mismatch"),
    ("duplicate_class", "class A {}\nclass A {}", "duplicate class 'A'"),
    ("duplicate_method", "class A { f() {} f() {} }", "duplicate method 'f'"),
    ("is_expression", "var x = 1 is 1", "'is' type tests and inheritance"),
]


def run(cmd):
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def main():
    for name, expected, source in POSITIVE:
        with tempfile.TemporaryDirectory() as tmp:
            srcp = os.path.join(tmp, name + ".wren")
            binp = os.path.join(tmp, name)
            with open(srcp, "w") as f:
                f.write(source)
            r = run([CFABRIC, "-o", binp, srcp])
            if r.returncode != 0:
                print(f"FAIL {name}: compile failed:\n{r.stderr}")
                return 1
            r = run([binp])
            if r.returncode != 0 or r.stdout != expected:
                print(f"FAIL {name}: stdout={r.stdout!r}, expected={expected!r} (rc={r.returncode})")
                return 1
        print(f"PASS {name}")

    for name, source, needle in NEGATIVE:
        with tempfile.TemporaryDirectory() as tmp:
            srcp = os.path.join(tmp, name + ".wren")
            with open(srcp, "w") as f:
                f.write(source)
            r = run([CFABRIC, srcp])
            if r.returncode == 0:
                print(f"FAIL {name}: accepted invalid source")
                return 1
            if needle not in r.stderr:
                print(f"FAIL {name}: expected {needle!r} in:\n{r.stderr}")
                return 1
        print(f"PASS {name} (diagnostic)")

    # .wren extension and explicit --lang=wren both select the frontend.
    with tempfile.TemporaryDirectory() as tmp:
        srcp = os.path.join(tmp, "forced.wren")
        binp = os.path.join(tmp, "forced")
        with open(srcp, "w") as f:
            f.write("System.print(42)\n")
        r = run([CFABRIC, "--lang=wren", "-o", binp, srcp])
        if r.returncode != 0:
            print(f"FAIL --lang=wren: {r.stderr}")
            return 1
        r = run([binp])
        if r.stdout != "42\n":
            print(f"FAIL --lang=wren output: {r.stdout!r}")
            return 1
    print("PASS language selection")

    # The class-based example must stay inside the synthesizable scalar subset.
    has_verilator = shutil.which("verilator") is not None
    with tempfile.TemporaryDirectory() as tmp:
        binp = os.path.join(tmp, "sum_sq")
        vp = os.path.join(tmp, "sum_sq.v")
        r = run([CFABRIC, "-o", binp, EXAMPLE])
        if r.returncode != 0 or run([binp]).stdout != "385\n":
            print(f"FAIL example native: {r.stderr}")
            return 1
        r = run([CFABRIC, "--verilog", "--tb", "-o", vp, EXAMPLE])
        if r.returncode != 0 or not os.path.exists(vp):
            print(f"FAIL example verilog: {r.stderr}")
            return 1
        if has_verilator:
            r = run(["verilator", "--lint-only", "--timing", "-Wall",
                     "-Wno-BLKSEQ", "-Wno-DECLFILENAME", "-Wno-UNUSED", "-Wno-WIDTH",
                     "-Wno-MULTITOP", "-Wno-PINMISSING", vp])
            if r.returncode != 0:
                print(f"FAIL example verilator lint:\n{r.stderr}")
                return 1
    print("PASS class example native + verilog" + (" + verilator" if has_verilator else ""))

    print(f"PASS: {len(POSITIVE)} native programs, {len(NEGATIVE)} diagnostics, HLS example")
    return 0


if __name__ == "__main__":
    sys.exit(main())
