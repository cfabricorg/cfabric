#!/usr/bin/env python3
"""End-to-end Z80 execution tests using cfabric --arch=z80 and z80_bdos_run."""
import os
import subprocess
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
RUNNER_C = os.path.join(ROOT, "tests", "backends", "z80", "z80_bdos_run.c")

def main():
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "z80_bdos_run")
        subprocess.check_call(["cc", "-O2", RUNNER_C, "-o", runner])

        tests = [
            ("arith", "int main(void) { int a = 10; int b = 32; return a + b; }", 42),
            ("sub_neg", "int main(void) { int a = 50; int b = 8; return (a - b) - 2; }", 40),
            ("mul_div", "int main(void) { int a = 7 * 6; int b = a / 2; return b + (a % 5); }", 23),
            ("shifts", "int main(void) { int a = 3 << 4; return a >> 2; }", 12),
            ("loop", "int main(void) { int s = 0; int i = 1; while (i <= 10) { s = s + i; i = i + 1; } return s; }", 55),
            ("call_rec", "int fact(int n) { if (n <= 1) return 1; return n * fact(n - 1); }\nint main(void) { return fact(5); }", 120),
        ]

        for name, src, expected in tests:
            c_path = os.path.join(td, f"{name}.c")
            com_path = os.path.join(td, f"{name}.com")
            with open(c_path, "w") as f:
                f.write(src)
            subprocess.check_call([CFABRIC, "--arch=z80", "-o", com_path, c_path],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            out = subprocess.check_output([runner, com_path]).decode("utf-8").strip()
            assert out == f"HL={expected}", f"{name}: expected HL={expected}, got {out!r}"
            print(f"test_z80_emu [{name}]: {out} (PASS)")

        print(f"test_z80_emu: {len(tests)}/{len(tests)} tests passed")

if __name__ == "__main__":
    main()
