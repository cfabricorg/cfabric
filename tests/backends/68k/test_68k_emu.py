#!/usr/bin/env python3
"""Compile & run C programs under --arch=68000 using tests/m68k_run."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
RUNNER_SRC = os.path.join(ROOT, "tests", "backends", "68k", "m68k_run.c")

TESTS = [
    ("arith", """
int main(void) {
    int a = 100000;
    int b = 23456;
    return (a + b) - 123414; /* 42 */
}
""", 42, ""),
    ("mul_div", """
int main(void) {
    int a = 100000;
    int b = -37;
    int prod = a * b;        /* -3700000 */
    int q = prod / 1000;     /* -3700 */
    int r = (-12345) % 100;  /* -45 */
    unsigned int u = 4000000000u / 100000000u; /* 40 */
    return q + r + (int)u + 3705; /* 0 */
}
""", 0, ""),
    ("shifts", """
int main(void) {
    int x = -1024;
    int a = x >> 3;           /* -128 */
    unsigned int u = 0x80000000u;
    unsigned int b = u >> 28; /* 8 */
    int c = 1 << 12;          /* 4096 */
    return a + (int)b + c - 4000 + 24; /* 0 */
}
""", 0, ""),
    ("loop_sum", """
int main(void) {
    int s = 0;
    for (int i = 1; i <= 100; i++) s += i;
    return s; /* 5050 */
}
""", 5050, ""),
    ("rec_fib", """
int fib(int n) {
    if (n <= 1) return n;
    return fib(n - 1) + fib(n - 2);
}
int main(void) {
    return fib(12); /* 144 */
}
""", 144, ""),
    ("globals_ptrs", """
int g_arr[4] = {10, 20, 30, 40};
int putchar(int ch);
int main(void) {
    const char *s = "68K!";
    for (int i = 0; s[i]; i++) putchar(s[i]);
    return g_arr[0] + g_arr[3]; /* 50 */
}
""", 50, "68K!"),
    ("local_stack", """
int main(void) {
    int buf[4];
    for (int i = 0; i < 4; i++) buf[i] = i * 10 + 1;
    return buf[0] + buf[1] + buf[2] + buf[3]; /* 1+11+21+31 = 64 */
}
""", 64, ""),
]

def main():
    with tempfile.TemporaryDirectory() as td:
        runner = os.path.join(td, "m68k_run")
        subprocess.run(["cc", "-O2", "-std=c99", RUNNER_SRC, "-o", runner], check=True)
        passed = 0
        for name, src, exp_exit, exp_out in TESTS:
            c_path = os.path.join(td, f"{name}.c")
            bin_path = os.path.join(td, f"{name}.bin")
            with open(c_path, "w") as f:
                f.write(src)
            subprocess.run([CFABRIC, "--arch=68000", "-o", bin_path, c_path], check=True)
            out = subprocess.check_output([runner, bin_path], text=True)
            lines = out.split("\nEXIT=")
            got_out = lines[0]
            got_exit = int(lines[1].strip())
            if got_exit != exp_exit or got_out != exp_out:
                print(f"FAIL {name}: exit={got_exit} (exp {exp_exit}), out={got_out!r} (exp {exp_out!r})",
                      file=sys.stderr)
                sys.exit(1)
            passed += 1
        print(f"OK: {passed}/{len(TESTS)} 68000 emulator tests passed")

if __name__ == "__main__":
    main()
