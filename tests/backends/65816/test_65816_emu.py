#!/usr/bin/env python3
"""Run CFabric --arch=65816 compiled tests on the lightweight 65816 runner.

Each program returns its result from main(); the runner leaves the 16-bit
return value in the accumulator slot at zero page $02-$03.
"""
import os
import subprocess
import tempfile

TESTS = [
    ("arith", """
int main(void) {
    int a = 15;
    int b = 27;
    return a + b;
}
""", 42),
    ("sub_neg", """
int main(void) {
    int a = 50;
    int b = -10;
    return a + b;
}
""", 40),
    ("mul_div", """
int main(void) {
    int a = 7;
    int b = 6;
    return (a * b) / 2 + (a % 4);
}
""", 24),
    ("signed_div", """
int main(void) {
    int a = -100;
    int b = 7;
    int q = a / b;
    int r = a % b;
    return q * 10 + r;
}
""", (-14 * 10) + (-2)),
    ("shifts", """
int main(void) {
    int a = 3;
    int b = a << 4;
    int c = -32 >> 2;
    return b + c;
}
""", 40),
    ("var_shifts", """
int main(void) {
    int a = 5;
    int n = 3;
    int b = a << n;
    int c = b >> 2;
    return c;
}
""", 10),
    ("cmp_all", """
int main(void) {
    int a = 10;
    int b = 20;
    int r = 0;
    if (a < b) r = r + 1;
    if (a <= b) r = r + 2;
    if (b > a) r = r + 4;
    if (b >= a) r = r + 8;
    if (a == 10) r = r + 16;
    if (a != b) r = r + 32;
    if (a > b) r = r + 64;
    return r;
}
""", 63),
    ("signed_cmp", """
int main(void) {
    int neg = -45;
    int pos = 127;
    int r = 0;
    if (neg > pos) r = r + 1;      /* must be false: -45 < 127 */
    if (neg < pos) r = r + 2;
    if (neg >= -50) r = r + 4;
    if (neg <= -45) r = r + 8;
    if (neg == -45) r = r + 16;
    return r;
}
""", 30),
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
""", 55),
    ("local_array", """
int main(void) {
    int a[8];
    int i = 0;
    while (i < 8) {
        a[i] = i * i;
        i = i + 1;
    }
    int s = 0;
    i = 0;
    while (i < 8) {
        s = s + a[i];
        i = i + 1;
    }
    return s;
}
""", 140),
    ("byte_array", """
int main(void) {
    unsigned char b[4];
    b[0] = 200;
    b[1] = 100;
    b[2] = 50;
    b[3] = 5;
    return b[0] + b[1] + b[2] + b[3];
}
""", 355),
    ("call_rec", """
int fact(int n) {
    if (n <= 1) return 1;
    return n * fact(n - 1);
}
int main(void) {
    return fact(5);
}
""", 120),
    ("mux", """
int main(void) {
    int x = 7;
    int a = x > 5 ? 100 : 200;
    int b = x > 50 ? 100 : 200;
    return a + b;
}
""", 300),
    ("bitwise", """
int main(void) {
    int a = 0x0F0F;
    int b = 0x00FF;
    return (a & b) + (a | b) + (a ^ b);
}
""", (0x0F & 0xFF) + (0x0FFF) + (0x0FF0)),
    ("and_imm", """
int main(void) {
    int a = 0x1234;
    return a & 0x00FF;
}
""", 0x34),
    ("global_ptr", """
int main(void) {
    volatile unsigned char *p = (volatile unsigned char *)0x0300;
    p[0] = 11;
    p[1] = 22;
    p[2] = 33;
    int s = 0;
    int i = 0;
    while (i < 3) {
        s = s + p[i];
        i = i + 1;
    }
    return s;
}
""", 66),
]


def main():
    root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
    cfabric = os.path.join(root, "cfabric")
    assert os.path.exists(cfabric), f"build cfabric first: {cfabric}"
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "w65816_run")
        subprocess.check_call(["cc", "-O2", "-std=c99",
                               os.path.join(root, "tests", "backends", "65816", "w65816_run.c"),
                               "-o", runner])
        failed = 0
        for name, src, expect_acc in TESTS:
            c_path = os.path.join(td, f"{name}.c")
            bin_path = os.path.join(td, f"{name}.bin")
            acc_path = os.path.join(td, f"{name}.acc")
            with open(c_path, "w") as f:
                f.write(src)
            subprocess.check_call([cfabric, "--arch=65816", "-o", bin_path, c_path])
            subprocess.check_output([runner, bin_path, "--max-steps", "50000000",
                                     f"--dump-mem=0x02,2,{acc_path}"],
                                    stderr=subprocess.DEVNULL)
            acc = open(acc_path, "rb").read()
            got = acc[0] | acc[1] << 8
            got = got - 0x10000 if got & 0x8000 else got
            if got == expect_acc:
                print(f"PASS {name}: ACC={got}")
            else:
                print(f"FAIL {name}: ACC={got} expected {expect_acc}")
                failed += 1
        if failed:
            raise SystemExit(1)
        print(f"OK: {len(TESTS)}/{len(TESTS)} 65816 emulator tests passed")


if __name__ == "__main__":
    main()
