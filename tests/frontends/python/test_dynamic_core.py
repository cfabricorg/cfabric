#!/usr/bin/env python3
"""End-to-end tests for CFabric's reusable dynamic Python CORE primitives (D1-D5)."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
CPY = "/opt/homebrew/bin/python3" if os.path.isfile("/opt/homebrew/bin/python3") else sys.executable

CASES = [
    ("d1_dict_methods", """
d = {"a": 1, "b": 2}
print(d.setdefault("b", 99))
print(d.setdefault("c", 3))
print(d.pop("a", -1))
print(d.pop("missing", -1))
print(len(d))
other = {"d": 4, "b": 20}
d.update(other)
print(d["b"])
print(d["d"])
ks = d.keys()
vs = d.values()
print(len(ks))
print(len(vs))
"""),
    ("d2_reflection_and_issubclass", """
class Base:
    def kind(self):
        return 1

class Child(Base):
    def kind(self):
        return 2

c = Child()
print(issubclass(Child, Base))
print(issubclass(Base, Child))
print(isinstance(c, Base))
setattr(c, "score", 42)
print(hasattr(c, "score"))
print(getattr(c, "score", 0))
print(getattr(c, "missing", 99))
delattr(c, "score")
print(hasattr(c, "score"))
print(getattr(c, "score", 77))
"""),
    ("d2_multiple_inheritance_mro", """
class A:
    def who(self):
        return 1

class B(A):
    def who(self):
        return 2

class C(A):
    def who(self):
        return 3
    def extra(self):
        return 30

class D(B, C):
    pass

d = D()
print(d.who())
print(d.extra())
print(issubclass(D, B))
print(issubclass(D, C))
print(issubclass(D, A))
print(isinstance(d, C))
"""),
    ("d3_async_await", """
import asyncio

async def add_one(x):
    await asyncio.sleep(0)
    return x + 1

async def main_coro():
    a = await add_one(10)
    b = await add_one(a)
    return b * 2

print(asyncio.run(main_coro()))
"""),
    ("d5_class_hooks", """
class Registry:
    def __init_subclass__(cls):
        print(cls.__name__)

class PluginA(Registry):
    pass

class PluginB(Registry):
    pass

p = PluginA()
print(p.__class__.__name__)
"""),
]


def main():
    failed = 0
    with tempfile.TemporaryDirectory(prefix="cf_dyncore_") as tmp:
        for name, code in CASES:
            src = os.path.join(tmp, f"{name}.py")
            with open(src, "w", encoding="utf-8") as f:
                f.write(code)
            ref = subprocess.run([CPY, src], capture_output=True, text=True)
            got = subprocess.run([CFABRIC, src], capture_output=True, text=True)
            if got.returncode == ref.returncode and got.stdout == ref.stdout:
                print(f"PASS {name}")
            else:
                print(f"FAIL {name}: ref=({ref.returncode},{ref.stdout!r}) got=({got.returncode},{got.stdout!r}) err={got.stderr!r}")
                failed += 1
    if failed:
        sys.exit(1)
    print(f"PASS: all {len(CASES)} dynamic CORE tests passed")


if __name__ == "__main__":
    main()
