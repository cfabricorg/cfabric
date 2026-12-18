#!/usr/bin/env python3
"""Native dynamic Wren slice tests, including differential checks vs hosted VM."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")


def run(args, cwd=None):
    return subprocess.run(args, cwd=cwd, stdout=subprocess.PIPE,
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
            print(f"PASS {name} (native == hosted VM)")
        # One case compiled to a real standalone native executable.
        first = os.path.join(tmp, DIFF_CASES[0][0] + ".wren")
        exe = os.path.join(tmp, "native_exe")
        r = run([CFABRIC, "--lang=wren-native", "-o", exe, first])
        if r.returncode != 0:
            print(f"FAIL native executable compile: {r.stderr}")
            return 1
        r = run([exe])
        if r.stdout != DIFF_CASES[0][1]:
            print(f"FAIL native executable output: {r.stdout!r}")
            return 1
        print("PASS native executable (-o)")

        # Runtime errors use exit 70, like Wren runtime failures.
        runtime_errors = [
            ('System.print(1 + "x")\n', "operator '+'"),
            ("if (1) System.print(1)\n", "Bool"),
            ("class A { f() {} }\nvar a = 1\na.nope()\n", "non-object"),
        ]
        for source, needle in runtime_errors:
            src = os.path.join(tmp, "rt.wren")
            with open(src, "w") as f:
                f.write(source)
            r = run([CFABRIC, "--lang=wren-native", src])
            if r.returncode != 70 or needle not in r.stderr:
                print(f"FAIL runtime error: rc={r.returncode} err={r.stderr!r}")
                return 1
        print("PASS runtime errors (exit 70)")

        diagnostics = [
            ("list", "var xs = [1, 2]", "list literals"),
            ("inheritance", "class A is B {}", "inheritance"),
            ("import", 'import "util"', "modules and import"),
            ("bitwise", "System.print(1 & 2)", "bitwise operators"),
            ("unknown", "System.print(nope)", "unknown variable"),
            ("static_field", "class A { static f() { _x = 1 } }", "static methods"),
            ("this_top", "System.print(this)", "only available inside"),
            ("property_set", "class A { construct new() { _x = 1 } x { _x } }\nvar a = A.new()\na.x = 2\n", "assignment to properties"),
            ("duplicate_method", "class A { f() {} f() {} }", "duplicate method signature"),
        ]
        for name, source, needle in diagnostics:
            src = os.path.join(tmp, name + ".wren")
            with open(src, "w") as f:
                f.write(source)
            r = run([CFABRIC, "--lang=wren-native", src])
            if r.returncode == 0 or needle not in r.stderr:
                print(f"FAIL diagnostic {name}: rc={r.returncode} err={r.stderr!r}")
                return 1
        print("PASS compile diagnostics")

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

    print(f"PASS: {len(DIFF_CASES)} differential programs, errors, diagnostics, native executable")
    return 0


if __name__ == "__main__":
    sys.exit(main())
