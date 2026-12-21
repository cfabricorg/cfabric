#!/usr/bin/env python3
"""Tests for @staticmethod, @classmethod, and @property in direct-IR Python."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")

SRC = """
class Box:
    def __init__(self, w, h):
        self.w = w
        self.h = h

    @property
    def area(self):
        return self.w * self.h

    @staticmethod
    def add(a, b):
        return a + b

    @classmethod
    def label(cls):
        return cls.__name__

b = Box(6, 7)
print(b.area)
print(Box.add(10, 32))
print(b.add(1, 2))
print(Box.label())
print(b.label())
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
        print("PASS: test_decorators (@staticmethod, @classmethod, @property)")
    finally:
        if os.path.exists(path):
            os.unlink(path)


if __name__ == "__main__":
    main()
