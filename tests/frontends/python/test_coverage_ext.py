#!/usr/bin/env python3
"""Tests for @x.setter, enumerate(), zip(), and sorted() in direct-IR Python."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")

SRC = """
class Temp:
    def __init__(self, c):
        self._c = c

    @property
    def c(self):
        return self._c

    @c.setter
    def c(self, value):
        if value < -273:
            self._c = -273
        else:
            self._c = value

t = Temp(20)
print(t.c)
t.c = 100
print(t.c)
t.c = -500
print(t.c)

xs = [10, 20, 30]
for i, v in enumerate(xs):
    print(i, v)
for i, v in enumerate(xs, 5):
    print(i, v)

a = [1, 2, 3, 4]
b = [10, 20, 30]
for x, y in zip(a, b):
    print(x, y)

u = [5, 2, 9, 1, 5, 6]
s1 = sorted(u)
for v in s1:
    print(v)
s2 = sorted(u, reverse=True)
for v in s2:
    print(v)
# Original list remains unmodified
print(u[0])
"""


def main():
    with tempfile.NamedTemporaryFile("w", suffix=".py", delete=False) as tf:
        tf.write(SRC)
        path = tf.name
    try:
        cpy = subprocess.check_output([sys.executable, path], text=True)
        cf = subprocess.check_output([CFABRIC, path], text=True)
        if cf != cpy:
            print("MISMATCH:\nCFabric:\n" + cf + "\nCPython:\n" + cpy, file=sys.stderr)
            raise SystemExit(1)
        print("PASS: test_coverage_ext (@x.setter, enumerate, zip, sorted)")
    finally:
        if os.path.exists(path):
            os.unlink(path)


if __name__ == "__main__":
    main()
