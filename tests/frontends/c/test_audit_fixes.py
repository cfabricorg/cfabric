#!/usr/bin/env python3
"""Regression tests for Tier-0 C frontend audit fixes (C-01..C-12, C-17)."""
import os
import subprocess
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")


def run_c(code, extra_args=None):
    cmd = [CF] + (extra_args or []) + ["-e", code]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=20)


class TestCAuditFixes(unittest.TestCase):
    def test_c01_gnu_elvis_short_circuits(self):
        r = run_c(
            "int n = 0; int f(void){ n++; return 5; } "
            "int main(void){ int r = 1 ?: f(); return (r == 1 && n == 0) ? 0 : 1; }"
        )
        self.assertEqual(r.returncode, 0, r.stderr)

        r2 = run_c(
            "int g(int x, int *p) __attribute__((noinline)); "
            "int g(int x, int *p){ return x ?: *p; } "
            "int main(void){ return g(7, (int *)0) == 7 ? 0 : 1; }"
        )
        self.assertEqual(r2.returncode, 0, r2.stderr)

        r3 = run_c(
            "int g(int x, int *p) __attribute__((noinline)); "
            "int g(int x, int *p){ return x ?: *p; } "
            "int main(void){ int v = 9; return g(0, &v) == 9 ? 0 : 1; }"
        )
        self.assertEqual(r3.returncode, 0, r3.stderr)

    def test_c02_ternary_cast_deref_not_speculated(self):
        r = run_c(
            "int f(int *p) __attribute__((noinline)); "
            "int f(int *p){ return p ? (int)*p : 0; } "
            "int main(void){ return f((int *)0); }"
        )
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_c03_ptr_to_narrow_int_truncates_and_rejects_float(self):
        r = run_c("int main(void){ int x = 0; return ((unsigned char)&x) > 255; }")
        self.assertEqual(r.returncode, 0, r.stderr)

        r2 = run_c("int main(void){ int x = 0; double d = (double)&x; return (int)d; }")
        self.assertNotEqual(r2.returncode, 0)

    def test_c04_struct_type_mismatch_rejected(self):
        r1 = run_c("struct A { int x; }; int main(void){ struct A a = {1}; a = 42; return a.x; }")
        self.assertNotEqual(r1.returncode, 0)

        r2 = run_c("struct A { int x; }; struct B { int x; }; int main(void){ struct A a = {1}; struct B b = {2}; a = b; return a.x; }")
        self.assertNotEqual(r2.returncode, 0)

        r3 = run_c("struct S { int x; int y; }; int f(struct S s){ return s.x + s.y; } int main(void){ return f(42); }")
        self.assertNotEqual(r3.returncode, 0)

        r4 = run_c("struct A { int x; }; int main(void){ struct A a = 42; return a.x; }")
        self.assertNotEqual(r4.returncode, 0)

    def test_c05_token_paste_unexpanded_args(self):
        r = run_c(
            "#define ID(x) 42\n"
            "#define CAT(a, b) a ## b\n"
            "#define X_ID(x) 99\n"
            "int main(void){ return CAT(X_, ID(1)) == 99 ? 0 : 1; }\n"
        )
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_c06_array_bound_range_checked(self):
        r1 = run_c("int main(void){ int a[0x100000001LL]; return (int)sizeof(a); }")
        self.assertNotEqual(r1.returncode, 0)

        r2 = run_c("int main(void){ int a[-1]; return (int)sizeof(a); }")
        self.assertNotEqual(r2.returncode, 0)

    def test_c07_incomplete_and_void_struct_members_rejected(self):
        r1 = run_c("struct S { struct S self; }; int main(void){ return sizeof(struct S); }")
        self.assertNotEqual(r1.returncode, 0)

        r2 = run_c("struct S { void x; }; int main(void){ return sizeof(struct S); }")
        self.assertNotEqual(r2.returncode, 0)

    def test_c08_fcmp_result_type_is_int(self):
        r = run_c("int main(void){ return sizeof(1.0 == 1.0) == sizeof(int) ? 0 : 1; }")
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_c09_invalid_pointer_arithmetic_rejected(self):
        r1 = run_c("int main(void){ int a[4] = {1,2,3,4}; int *p = a + 2; int *q = 1 - p; return q != 0; }")
        self.assertNotEqual(r1.returncode, 0)

        r2 = run_c("int main(void){ int a[4] = {1,2,3,4}; int *p = a + 1; int *q = p + p; return q != 0; }")
        self.assertNotEqual(r2.returncode, 0)

    def test_c10_void_prototype_arity_checked(self):
        r = run_c("int f(void) { return 7; } int main(void) { return f(1, 2, 3); }")
        self.assertNotEqual(r.returncode, 0)

    def test_c11_const_assignment_rejected(self):
        r = run_c("int main(void){ const int x = 1; x = 2; return x; }")
        self.assertNotEqual(r.returncode, 0)

    def test_c12_cleanup_runs_on_break_and_continue(self):
        r = run_c(
            "int cleaned = 0; void cl(int *p) { cleaned += *p; }\n"
            "int main(void){\n"
            "  for (int i = 0; i < 3; i++) {\n"
            "    int x __attribute__((cleanup(cl))) = 7;\n"
            "    if (i == 0) continue;\n"
            "    break;\n"
            "  }\n"
            "  return cleaned == 14 ? 0 : 1;\n"
            "}\n"
        )
        self.assertEqual(r.returncode, 0, r.stderr)


if __name__ == "__main__":
    unittest.main()
