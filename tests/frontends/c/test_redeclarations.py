#!/usr/bin/env python3
"""Tentative definitions and redefinition diagnostics.

Two things are pinned here:

  * valid C99 re-declarations keep their value semantics (a tentative
    definition plus one initialized definition are one object, in either
    order);
  * invalid re-declarations produce a diagnostic instead of silently picking
    one declaration.

Every valid case is compared against its expected output on the host target
and, when the x86-64 slice is built, on x86-64 as well.

    python3 tests/frontends/c/test_redeclarations.py
"""
import os
import platform
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")
CF_X64 = os.path.join(ROOT, "cfabric-x64")

VALID = [
    ("tentative_after",
     "int g; int g = 3; int main(void) { printf(\"%d\\n\", g); return 0; }",
     "3\n"),
    ("tentative_before",
     "int g = 3; int g; int main(void) { printf(\"%d\\n\", g); return 0; }",
     "3\n"),
    ("static_tentative",
     "static int g; static int g = 5; int main(void) { printf(\"%d\\n\", g); return 0; }",
     "5\n"),
    ("incomplete_array",
     "int a[]; int a[3] = {7,8,9};"
     "int main(void) { printf(\"%d %d %zu\\n\", a[0], a[2], sizeof(a)); return 0; }",
     "7 9 12\n"),
    ("extern_then_definition",
     "extern int g; int g = 4; int main(void) { printf(\"%d\\n\", g); return 0; }",
     "4\n"),
    ("definition_then_extern",
     "int g = 4; extern int g; int main(void) { printf(\"%d\\n\", g); return 0; }",
     "4\n"),
    ("static_then_extern",
     "static int g = 4; extern int g; int main(void) { printf(\"%d\\n\", g); return 0; }",
     "4\n"),
    ("prototype_then_definition",
     "int f(int); int f(int x) { return x + 1; }"
     "int main(void) { printf(\"%d\\n\", f(41)); return 0; }",
     "42\n"),
    ("nested_shadowing",
     "int main(void) { int x = 1; { int x = 2; printf(\"%d \", x); }"
     "for (int i = 0; i < 1; i++) { int i = 9; printf(\"%d \", i); }"
     "printf(\"%d\\n\", x); return 0; }",
     "2 9 1\n"),
    ("for_shadowing_outer",
     "int main(void) { int i = 5;"
     "for (int i = 0; i < 1; i++) { int i = 9; printf(\"%d \", i); }"
     "printf(\"%d\\n\", i); return 0; }",
     "9 5\n"),
]

INVALID = [
    ("duplicate_initialized_global",
     "int g = 3;\nint g = 4;\nint main(void) { return g; }\n",
     "multiple definitions of 'g'", 3),
    ("incompatible_global_type",
     "int g;\ndouble g;\nint main(void) { return 0; }\n",
     "redefinition of 'g' with a different type", 3),
    ("incompatible_extern_type",
     "int g;\nextern double g;\nint main(void) { return 0; }\n",
     "conflicting types for 'g'", 3),
    ("incompatible_array_size",
     "int a[2];\nint a[4] = {1,2,3,4};\nint main(void) { return a[0]; }\n",
     "redefinition of 'a' with a different type", 3),
    ("static_after_nonstatic",
     "int g = 3;\nstatic int g;\nint main(void) { return g; }\n",
     "static declaration of 'g' follows non-static declaration", 3),
    ("static_after_extern",
     "extern int g;\nstatic int g;\nint main(void) { return g; }\n",
     "static declaration of 'g' follows non-static declaration", 3),
    ("duplicate_function",
     "int f(void) { return 1; }\nint f(void) { return 2; }\n"
     "int main(void) { return f(); }\n",
     "redefinition of function 'f'", 3),
    ("nonstatic_after_static",
     "static int f(void);\nint f(void) { return 1; }\n"
     "int main(void) { return f(); }\n",
     "non-static declaration of 'f' follows static declaration", 3),
    ("prototype_definition_type_conflict",
     "int f(int);\ndouble f(int x) { return x + 0.5; }\n"
     "int main(void) { return 0; }\n",
     "conflicting types for 'f'", 3),
    ("duplicate_local",
     "int main(void) {\n    int x = 1;\n    int x = 2;\n    return x;\n}\n",
     "redefinition of 'x'", 4),
    ("duplicate_parameter",
     "int f(int a, int a) { return a; }\nint main(void) { return f(1, 2); }\n",
     "redefinition of parameter 'a'", 2),
    ("duplicate_for_initializer",
     "int main(void) { for (int i = 0, i = 1; i < 2; i++) {} return 0; }\n",
     "redefinition of 'i'", 2),
    ("function_object_extern_clash",
     "int f(void);\nextern int f;\nint main(void) { return 0; }\n",
     "redefinition of 'f' as a different kind of symbol", 3),
    ("global_function_clash",
     "int f;\nint f(void) { return 0; }\nint main(void) { return 0; }\n",
     "redefinition of 'f' as a different kind of symbol", 3),
    ("duplicate_struct_tag_file_scope",
     "struct S { int a; };\nstruct S { int b; };\nint main(void) { return 0; }\n",
     "redefinition of struct 'S'", 3),
    ("duplicate_struct_tag_block_scope",
     "int main(void) { struct S { int a; }; struct S { int b; }; return 0; }\n",
     "redefinition of struct 'S'", 2),
    ("duplicate_enum_constant_same_block",
     "int main(void) { enum { A = 1 }; enum { A = 2 }; return 0; }\n",
     "redefinition of enumerator 'A'", 2),
    ("duplicate_member",
     "struct S { int a; int a; };\nint main(void) { return 0; }\n",
     "duplicate member 'a'", 2),
    ("duplicate_enumerator",
     "enum { A = 1, A = 2 };\nint main(void) { return A; }\n",
     "redefinition of enumerator 'A'", 2),
]

PRELUDE = "#include <stdio.h>\n"

TARGETS = [("host", [CF])]
if os.path.exists(CF_X64):
    if platform.system() == "Darwin" and platform.machine() == "arm64":
        TARGETS.append(("x86-64", ["arch", "-x86_64", CF_X64]))
    else:
        TARGETS.append(("x86-64", [CF_X64]))


def run(argv):
    try:
        return subprocess.run(argv, capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return None


def main():
    if not os.path.exists(CF):
        print(f"SKIP: compiler not built at {CF}")
        return 77

    failures = 0
    total = 0
    with tempfile.TemporaryDirectory() as td:
        for name, body, want in VALID:
            path = os.path.join(td, name + ".c")
            with open(path, "w") as f:
                f.write(PRELUDE + body + "\n")
            for label, prefix in TARGETS:
                total += 1
                r = run(prefix + [path])
                if r is None:
                    print(f"  [FAIL] {name} [{label}]: timeout")
                    failures += 1
                elif r.returncode != 0 or r.stdout != want:
                    print(f"  [FAIL] {name} [{label}]: rc={r.returncode} "
                          f"out={r.stdout!r} want={want!r} err={r.stderr!r}")
                    failures += 1
                else:
                    print(f"  [PASS] {name} [{label}]")

        for name, body, needle, line in INVALID:
            path = os.path.join(td, name + ".c")
            with open(path, "w") as f:
                f.write(PRELUDE + body)
            total += 1
            r = run([CF, path])
            expected_line = f"line {line}:"
            if (r is None or r.returncode == 0 or needle not in r.stderr or
                    expected_line not in r.stderr):
                print(f"  [FAIL] {name}: rc={None if r is None else r.returncode} "
                      f"err={None if r is None else r.stderr!r}")
                failures += 1
            else:
                print(f"  [PASS] {name}")

    if failures:
        print(f"\n{failures}/{total} re-declaration tests failed")
        return 1
    print(f"\nOK: {total}/{total} re-declaration tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
