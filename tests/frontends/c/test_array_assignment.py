#!/usr/bin/env python3
"""C array expressions decay on reads and cannot be assignment targets."""
from pathlib import Path
import subprocess
import tempfile
import unittest


CF = Path(__file__).resolve().parents[3] / "cfabric"


class ArrayAssignment(unittest.TestCase):
    def compile(self, source):
        with tempfile.TemporaryDirectory() as tmp:
            return subprocess.run(
                [CF, "-c", "-e", source, "-o", Path(tmp) / "array.o"],
                capture_output=True, text=True,
            )

    def test_invalid_stores(self):
        for source in (
            'void f(void) { char models[384]; models = "HTTP"; }',
            'int a[2], b[2]; void f(void) { a = b; }',
            'void f(void) { int a[2]; a += 1; }',
            'void f(void) { struct S { char x[4]; } s; s.x = "abc"; }',
            'void f(void) { int a[2][4]; a[1] = a[0]; }',
            'void f(int (*p)[2]) { int a[2]; *p = a; }',
        ):
            with self.subTest(source=source):
                result = self.compile(source)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("cannot assign to an array", result.stderr)

    def test_valid_stores(self):
        for source in (
            'void f(void) { char a[] = "HTTP"; char *p; p = a; p[0] = 0; }',
            'void f(char a[4]) { a = "abc"; }',
            'void f(void) { int a[2][4]; int (*p)[4]; p = a; p[1][2] = 3; }',
            'void f(void) { struct S { char x[4]; } a, b = {"abc"}; a = b; }',
        ):
            with self.subTest(source=source):
                result = self.compile(source)
                self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
