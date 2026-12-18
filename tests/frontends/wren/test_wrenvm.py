#!/usr/bin/env python3
"""Hosted full-Wren baseline (`--lang=wrenvm`) and GC-stress tests."""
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


CASES = [
    ("language_core", "hi 5\n10\n[1, 4, 9]\n3\n", r"""
System.print("hi %(2 + 3)")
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
  }
  static sum(p, q) { p.x + p.y + q.x + q.y }
}
var p = Point.new(2, 3)
p.scale(2)
System.print(p.x + p.y)
System.print([1, 2, 3].map {|x| x * x }.toList)
var m = {"a": 1, "b": 2}
System.print(m["a"] + m.count)
"""),
    ("closures_upvalues", "11\n13\n6\n", r"""
var make = Fn.new {|start|
  var n = start
  return Fn.new {|d|
    n = n + d
    return n
  }
}
var c = make.call(10)
System.print(c.call(1))
System.print(c.call(2))
var fns = []
for (i in 1..3) {
  fns.add(Fn.new { i * 2 })
}
System.print(fns[2].call())
"""),
    ("inheritance_operators", "woof Rex\n(3, 4)\n", r"""
class Animal {
  construct new(name) {
    _name = name
  }
  speak { "..." }
  describe { "%(speak) %(_name)" }
}
class Dog is Animal {
  construct new(name) {
    super(name)
  }
  speak { "woof" }
}
System.print(Dog.new("Rex").describe)
class Vec {
  construct new(x, y) {
    _x = x
    _y = y
  }
  x { _x }
  y { _y }
  +(o) { Vec.new(_x + o.x, _y + o.y) }
  toString { "(%(_x), %(_y))" }
}
System.print(Vec.new(1, 2) + Vec.new(2, 2))
"""),
    ("fibers", "got 21\n42\nresumed\n", r"""
var f = Fiber.new {|x|
  System.print("got %(x)")
  Fiber.yield(x * 2)
  System.print("resumed")
}
var first = f.call(21)
System.print(first)
f.call()
"""),
    ("optional_random", "true\ntrue\n", r"""
import "random" for Random
var r = Random.new(12345)
var a = r.int(100)
var b = r.int(100)
System.print(a >= 0 && a < 100)
System.print(b >= 0 && b < 100)
"""),
]


def test_source(name, expected, source, stress=False):
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, name + ".wren")
        with open(src, "w") as f:
            f.write(source)
        env = {"CF_WREN_GC_STRESS": "1"} if stress else None
        r = run([CFABRIC, "--lang=wrenvm", name + ".wren"], cwd=tmp, env=env)
        if r.returncode != 0 or r.stdout != expected:
            print(f"FAIL {name}{' [gc-stress]' if stress else ''}: "
                  f"rc={r.returncode} stdout={r.stdout!r} stderr={r.stderr!r}")
            return False
    print(f"PASS {name}{' [gc-stress]' if stress else ''}")
    return True


def main():
    for name, expected, source in CASES:
        if not test_source(name, expected, source):
            return 1
    # Run the core language/closures/fiber program under collect-per-allocation.
    for name, expected, source in CASES[:4]:
        if not test_source(name, expected, source, stress=True):
            return 1

    with tempfile.TemporaryDirectory() as tmp:
        with open(os.path.join(tmp, "util.wren"), "w") as f:
            f.write("class Helper {\n  static cube(n) { n * n * n }\n}\n")
        with open(os.path.join(tmp, "main.wren"), "w") as f:
            f.write('import "./util" for Helper\nSystem.print(Helper.cube(3))\n')
        r = run([CFABRIC, "--lang=wrenvm", "main.wren"], cwd=tmp)
        if r.returncode != 0 or r.stdout != "27\n":
            print(f"FAIL relative import: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")
            return 1
        with open(os.path.join(tmp, "bare.wren"), "w") as f:
            f.write('import "util" for Helper\nSystem.print(Helper.cube(4))\n')
        r = run([CFABRIC, "--lang=wrenvm", "bare.wren"], cwd=tmp)
        if r.returncode != 0 or r.stdout != "64\n":
            print(f"FAIL bare import: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")
            return 1
    print("PASS relative and bare imports")

    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "bad.wren")
        with open(src, "w") as f:
            f.write("var x = )\n")
        r = run([CFABRIC, "--lang=wrenvm", src])
        if r.returncode != 65 or "Error" not in r.stderr or "line 1" not in r.stderr:
            print(f"FAIL compile error: rc={r.returncode} err={r.stderr!r}")
            return 1
        with open(src, "w") as f:
            f.write('Fiber.abort("kaboom")\n')
        r = run([CFABRIC, "--lang=wrenvm", src])
        if r.returncode != 70 or "kaboom" not in r.stderr or "] in" not in r.stderr:
            print(f"FAIL runtime error: rc={r.returncode} err={r.stderr!r}")
            return 1
    print("PASS compile/runtime error codes and diagnostics")

    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "one.wren")
        with open(src, "w") as f:
            f.write("System.print(1)\n")
        for extra, needle in [(["-o", os.path.join(tmp, "one")], "runs directly"),
                              (["--verilog", "--tb", "-o", os.path.join(tmp, "one.v")], "runs directly"),
                              (["-c", "-o", os.path.join(tmp, "one.o")], "runs directly"),
                              (["-e", "System.print(1)"], "expects a .wren file")]:
            r = run([CFABRIC, "--lang=wrenvm"] + extra + [src])
            if r.returncode == 0 or needle not in r.stderr:
                print(f"FAIL unsupported mode {extra}: rc={r.returncode} err={r.stderr!r}")
                return 1
    print("PASS unsupported compile-output modes are rejected clearly")

    # The extension still selects MicroWren unless the hosted profile is named.
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "micro.wren")
        with open(src, "w") as f:
            f.write("System.print(7)\n")
        r = run([CFABRIC, src])
        if r.returncode != 0 or r.stdout != "7\n":
            print(f"FAIL default .wren is MicroWren: rc={r.returncode} out={r.stdout!r} err={r.stderr!r}")
            return 1
    print("PASS .wren extension keeps the MicroWren profile")

    print(f"PASS: {len(CASES)} hosted programs, 4 under GC stress, imports, diagnostics")
    return 0


if __name__ == "__main__":
    sys.exit(main())
