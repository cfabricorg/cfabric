#!/usr/bin/env python3
"""Run CFabric --arch=6502 compiled tests on the lightweight 6502 runner."""
import os
import re
import subprocess
import tempfile

TESTS = [
    ("arith", """
int main(void) {
    int a = 15;
    int b = 27;
    return a + b;
}
""", 42, ""),
    ("sub_neg", """
int main(void) {
    int a = 50;
    int b = -10;
    return a + b;
}
""", 40, ""),
    ("mul_div", """
int main(void) {
    int a = 7;
    int b = 6;
    return (a * b) / 2 + (a % 4);
}
""", 24, ""),
    ("shifts", """
int main(void) {
    int a = 3;
    int b = a << 4;
    int c = -32 >> 2;
    return b + c;
}
""", 40, ""),
    ("loop", """
int main(void) {
    int s = 0;
    int i = 1;
    while (i <= 10) {
        s = s + i;
        i = i + 1;
    }
    return s;
}
""", 55, ""),
    ("call_rec", """
int fact(int n) {
    if (n <= 1) return 1;
    return n * fact(n - 1);
}
int main(void) {
    return fact(5);
}
""", 120, ""),
    ("putchar_ptr", """
int putchar(int c);
int main(void) {
    const char *s = "HI6502";
    int i = 0;
    while (s[i]) {
        putchar(s[i]);
        i = i + 1;
    }
    return i;
}
""", 6, "HI6502"),
]

def main():
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "m6502_run")
        subprocess.check_call(["cc", "-O2", "tests/backends/6502/m6502_run.c", "-o", runner])
        for name, src, expect_acc, expect_out in TESTS:
            c_path = os.path.join(td, f"{name}.c")
            bin_path = os.path.join(td, f"{name}.bin")
            with open(c_path, "w") as f:
                f.write(src)
            subprocess.check_call(["./cfabric", "--arch=6502", "-o", bin_path, c_path])
            p = subprocess.run([runner, bin_path], capture_output=True, text=True, check=True)
            m = re.search(r"ACC=(-?\d+)", p.stderr)
            assert m, f"{name}: missing ACC in stderr: {p.stderr}"
            acc = int(m.group(1))
            if acc != expect_acc or p.stdout != expect_out:
                print(f"FAIL {name}: got ACC={acc}, out={p.stdout!r} (expected {expect_acc}, {expect_out!r})")
                return 1
            print(f"PASS {name}: ACC={acc}" + (f" out={p.stdout!r}" if expect_out else ""))
    print(f"OK: {len(TESTS)}/{len(TESTS)} 6502 emulator tests passed")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
