#!/usr/bin/env python3
"""End-to-end Intel 8086 / MS-DOS .COM execution tests.

Each C program is compiled with `cfabric --arch=8086 -o prog.com`, placed on a
1.44 MB floppy image behind a small boot sector (tests/backends/8086/i8086_dos_boot.asm) that
installs a minimal INT 21h, and run under qemu-system-i386 in real mode.  The
program's `main` return value comes back through DOS AH=4Ch, which the boot
shim forwards to QEMU's isa-debug-exit device.

Requires nasm and qemu-system-i386; skips (77) when either is missing.
"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
BOOT_ASM = os.path.join(ROOT, "tests", "backends", "8086", "i8086_dos_boot.asm")
PAYLOAD_SECTORS = 32           # must match tests/backends/8086/i8086_dos_boot.asm
FLOPPY_BYTES = 1474560        # 1.44 MB, 18 sectors/track, 2 heads

TESTS = [
    ("arith", "int main(void) { int a = 10; int b = 32; return a + b; }", 42, ""),
    ("sub_neg", "int main(void) { int a = 50; int b = 8; return (a - b) - 2; }", 40, ""),
    ("mul_div", "int main(void) { int a = 7 * 6; int b = a / 2; return b + (a % 5); }", 23, ""),
    ("shifts", "int main(void) { int a = 3 << 4; return a >> 2; }", 12, ""),
    ("loop_sum", """
int main(void) {
    int s = 0;
    for (int i = 1; i <= 10; i++) s += i;
    return s;
}
""", 55, ""),
    ("while_do", """
int main(void) {
    int i = 0, s = 0;
    do { s += 2; i++; } while (i < 5);
    while (i > 0) { s++; i--; }
    return s; /* 10 + 5 */
}
""", 15, ""),
    ("rec_fact", """
int fact(int n) { if (n <= 1) return 1; return n * fact(n - 1); }
int main(void) { return fact(5); }
""", 120, ""),
    ("signed_cmp", """
int main(void) {
    int a = -7, b = 3;
    int x = a < b ? 20 : 30;
    int y = a >= -7 ? 4 : 5;
    return x + y; /* 24 */
}
""", 24, ""),
    ("globals", """
int g_arr[4] = {10, 20, 30, 40};
int g_total;
int sum(void) { int s = 0; for (int i = 0; i < 4; i++) s += g_arr[i]; return s; }
int main(void) { g_total = sum(); return g_total; /* 100 */ }
""", 100, ""),
    ("char_array", """
int puts_like(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}
int main(void) { return puts_like("DOS16"); }
""", 5, ""),
    ("putchar", """
int putchar(int c);
int main(void) {
    putchar('8'); putchar('0'); putchar('8'); putchar('6'); putchar('\\n');
    return 42;
}
""", 42, "8086\n"),
    ("func_ptr", """
int inc(int x) { return x + 1; }
int main(void) {
    int (*fp)(int) = inc;
    return fp(41);
}
""", 42, ""),
    ("local_array", """
int main(void) {
    int buf[4];
    for (int i = 0; i < 4; i++) buf[i] = i * 10 + 1;
    return buf[0] + buf[1] + buf[2] + buf[3]; /* 64 */
}
""", 64, ""),
    ("short_circuit", """
int main(void) {
    int a = 0, b = 5;
    int x = (a && b) ? 1 : 2;
    int y = (a || b) ? 10 : 20;
    return x + y + (a != 0) * 7; /* 12 */
}
""", 12, ""),
    ("hex_ops", """
int main(void) {
    unsigned int x = 0xF0F0;
    unsigned int y = 0x0FF0;
    unsigned int a = x & y;     /* 0x00F0 */
    unsigned int o = x | y;     /* 0xFFF0 */
    unsigned int z = x ^ y;     /* 0xFF00 */
    return (int)((a >> 4) + ((o >> 8) & 0x0F) + ((z >> 8) >> 4)); /* 45 */
}
""", 45, ""),
    ("multi_arg", """
int add3(int a, int b, int c) { return a + b + c; }
int main(void) { return add3(10, 20, 12); }
""", 42, ""),
    ("var_shift", """
int main(void) {
    int x = 1;
    for (int n = 0; n < 6; n++) x = x << 1;
    return x >> 1; /* 32 */
}
""", 32, ""),
    ("global_ptr", """
int g = 7;
int *p = &g;
int main(void) { *p += 35; return g; }
""", 42, ""),
    ("global_string", """
const char *msg = "DOS!";
int main(void) {
    int n = 0;
    while (msg[n]) n++;
    return n + 38; /* 4 + 38 */
}
""", 42, ""),
    ("struct_member", """
struct P { char a; int b; };
int main(void) {
    struct P p;
    p.a = 2; p.b = 40;
    return p.a + p.b;
}
""", 42, ""),
    ("switch_small", """
int f(int x) {
    switch (x) {
        case 0: return 10;
        case 1: return 20;
        default: return 12;
    }
}
int main(void) { return f(1) + f(0); }
""", 30, ""),
    ("div_neg", """
int main(void) {
    int a = -100;
    int q = a / 7;   /* -14 */
    int r = a % 7;   /* -2  */
    return q + r + 58; /* 42 */
}
""", 42, ""),
    ("unsigned_cmp", """
int main(void) {
    unsigned int big = 0xFFFF;
    unsigned int one = 1;
    int a = big > one;
    int b = big < one;
    return 40 + a + b; /* 41 */
}
""", 41, ""),
    ("ptr_walk", """
int g[5] = {1, 2, 3, 4, 30};
int main(void) {
    int *p = g;
    int s = 0;
    for (int i = 0; i < 5; i++) s += p[i];
    return s; /* 40 */
}
""", 40, ""),
    ("call_loop", """
int step(int x) { return x * 2 + 1; }
int main(void) {
    int s = 0;
    for (int i = 0; i < 3; i++) s += step(i);
    return s; /* 1 + 3 + 5 = 9 */
}
""", 9, ""),
    ("char_signed", """
int main(void) {
    char c = -1;
    return (c < 0 ? 40 : 1) + (sizeof(char) == 1 ? 2 : 0); /* 42 */
}
""", 42, ""),
    ("putchar_loop", """
int putchar(int c);
int main(void) {
    for (char c = 'A'; c < 'E'; c++) putchar(c);
    return 42;
}
""", 42, "ABCD"),
    ("uchar_zext", """
int main(void) {
    unsigned char c = 200;
    int x = c;
    return (x == 200) ? 42 : 1;
}
""", 42, ""),
    ("short_neg", """
int main(void) {
    short s = -5;
    return (s < 0) ? 42 : 1;
}
""", 42, ""),
    ("exit_call", """
void exit(int status);
int main(void) {
    exit(7);
    return 42; /* unreachable */
}
""", 7, ""),
    ("arg_order", """
int sub(int a, int b) { return a - b; }
int sub3(int a, int b, int c) { return a - b - c; }
int main(void) { return sub(50, 8) + sub3(55, 10, 5); }
""", 82, ""),
    ("putchar_ret", """
int putchar(int c);
int main(void) {
    int r = putchar('X');
    return r == 'X' ? 42 : 1;
}
""", 42, "X"),
    ("ilp16_sizes", """
int main(void) {
    return (sizeof(int) == 2 && sizeof(unsigned int) == 2 &&
            sizeof(void *) == 2 && sizeof(size_t) == 2 &&
            sizeof(short) == 2 && sizeof(long) == 4) ? 42 : 1;
}
""", 42, ""),
    ("long_arith", """
int main(void) {
    long a = 70000L, b = 30000L;
    long s = a + b;
    long d = a - 100000L;
    long m = 20000L * 30000L;
    if (s != 100000L || d != -30000L || m != 600000000L) return 1;
    long q = m / 30000L;
    long r = m % 30000L;
    return (q == 20000L && r == 0L) ? 42 : 2;
}
""", 42, ""),
    ("long_call", """
long addl(long x, long y) { return x + y; }
long mull(long x, long y) { return x * y; }
int main(void) {
    if (addl(70000L, 30000L) != 100000L) return 1;
    if (mull(1000L, 1000L) != 1000000L) return 2;
    long (*fp)(long, long) = addl;
    return fp(20000L, 22000L) == 42000L ? 42 : 3;
}
""", 42, ""),
    ("long_bits", """
int main(void) {
    long sh = 1L << 20;
    unsigned long u = 0x12345678UL;
    if (sh != 1048576L) return 1;
    if ((u >> 16) != 0x1234UL) return 2;
    if ((u << 8) != 0x34567800UL) return 3;
    unsigned long w = 0xFFFFFFFFUL;
    if (w + 1UL != 0UL) return 4;
    if (~0L != -1L) return 5;
    return 42;
}
""", 42, ""),
    ("long_cmp_cast", """
int main(void) {
    long a = -1L;
    long b = 1L;
    unsigned long ub = 1UL;
    if (a >= b) return 1;
    if (!(a > -5L)) return 2;
    if (!(ub > 0UL)) return 3;
    if (!(a >= ub)) return 6; /* mixed signed/unsigned compares unsigned */
    unsigned int lo = (unsigned int)0x12345678UL;
    unsigned int hi = (unsigned int)(0x12345678UL >> 16);
    if (lo != 0x5678 || hi != 0x1234) return 4;
    long c = -1L;
    if ((unsigned int)c != 65535U) return 5;
    return 42;
}
""", 42, ""),
    ("long_mem", """
long g = 123456789L;
long gneg = -123456L;
struct S { int x; long y; };
int main(void) {
    if (g != 123456789L || gneg != -123456L) return 1;
    long a[3];
    a[0] = 100000L; a[1] = -50000L; a[2] = a[0] + a[1];
    if (a[2] != 50000L) return 2;
    struct S s;
    s.x = 3; s.y = 70000L;
    if (s.x != 3 || s.y != 70000L || sizeof(struct S) != 6) return 3;
    return 42;
}
""", 42, ""),
    ("argc_argv", """
int main(int argc, char **argv) {
    if (argc != 3) return 1;
    if (argv[1][0] != 'a' || argv[1][4] != 'a' || argv[1][5] != 0) return 2;
    if (argv[2][0] != 'b' || argv[2][3] != 'a' || argv[2][4] != 0) return 3;
    if (argv[3] != 0) return 4;
    return 42;
}
""", 42, ""),
    ("float_arith", """
float mulf(float a, float b) { return a * b; }
double add(double a, double b) { return a + b; }
struct P { int x; double d; };
int main(void) {
    double a = 1.5, b = 2.25;
    if (a + b != 3.75) return 1;
    if (a * b != 3.375) return 2;
    if (b - a != 0.75) return 3;
    if (b / a != 1.5) return 4;
    if (-a != -1.5) return 5;
    if (!(a < b) || !(b > a) || !(a <= a) || !(b >= a) ||
        !(a == 1.5) || !(a != b)) return 6;
    if (add(a, b) != 3.75) return 7;
    if (mulf(a, b) != 3.375f) return 8;
    struct P p;
    p.x = 3; p.d = 1.25;
    if (p.x + p.d != 4.25) return 9;
    double arr[3];
    arr[0] = 1.5; arr[1] = 2.5; arr[2] = arr[0] + arr[1];
    if (arr[2] != 4.0) return 10;
    return 42;
}
""", 42, ""),
    ("float_conv", """
int main(void) {
    if ((int)3.9 != 3) return 1;
    if ((int)-3.9 != -3) return 2;
    if ((unsigned int)5.6 != 5u) return 3;
    if ((double)42 != 42.0) return 4;
    if (1L != 1) return 5;
    long a = (long)123456.75;
    if (a != 123456L) return 6;
    long b = (long)-123456.75;
    if (b != -123456L) return 7;
    unsigned long u = (unsigned long)4000000000.5;
    if (u != 4000000000UL) return 8;
    long c = -70000L;
    if ((double)c != -70000.0) return 9;
    if ((double)100000L != 100000.0) return 10;
    if ((int)floor(3.7) != 3 || (int)floor(-3.2) != -4) return 11;
    return 42;
}
""", 42, ""),
    ("div_const", """
int main(void) {
    int a = 2121;
    int b = a / 100;   /* 21 */
    int c = a / 1000;  /* 2  */
    int d = a % 100;   /* 21 */
    return b + c + d;  /* 44 */
}
""", 44, ""),
    ("big_local", """
int main(void) {
    char buf[300];
    int s = 0;
    for (int i = 0; i < 300; i++) buf[i] = (char)(i & 0x7F);
    for (int i = 0; i < 300; i++) s += buf[i];
    return s & 0x7F; /* 17202 mod 128 = 50 */
}
""", 50, ""),
]


CPU_8086_TESTS = ("arith", "long_arith", "long_call", "long_mem", "float_arith")


def read_exit_and_stdout(run):
    return run.returncode, run.stdout


def main():
    tools = {name: shutil.which(name) for name in ("nasm", "qemu-system-i386")}
    missing = [name for name, path in tools.items() if not path]
    if missing:
        print(f"[SKIP] missing tools: {', '.join(missing)}")
        return 77

    with tempfile.TemporaryDirectory() as td:
        boot_bin = os.path.join(td, "boot.bin")
        r = subprocess.run([tools["nasm"], "-f", "bin", "-o", boot_bin, BOOT_ASM],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print(r.stderr, file=sys.stderr)
            return 1
        boot = open(boot_bin, "rb").read()
        assert len(boot) == 512, f"boot sector is {len(boot)} bytes, expected 512"

        passed = 0
        for name, src, exp_exit, exp_out in TESTS:
            c_path = os.path.join(td, f"{name}.c")
            with open(c_path, "w") as f:
                f.write(src)
            runs = [("386", "O2", None), ("386", "O0", {"CF_NO_OPT": "1"})]
            if name in CPU_8086_TESTS:
                runs.append(("8086", "O2", None))
            for cpu_name, opt_name, opt_env in runs:
                tag = f"{cpu_name}/{opt_name}"
                com_path = os.path.join(td, f"{name}-{cpu_name}-{opt_name}.com")
                img_path = os.path.join(td, f"{name}-{cpu_name}-{opt_name}.img")
                env = dict(os.environ)
                if opt_env:
                    env.update(opt_env)
                cmd = [CFABRIC, "--arch=8086"]
                if cpu_name == "8086":
                    cmd.append("--cpu=8086")
                cmd += ["-o", com_path, c_path]
                r = subprocess.run(cmd, capture_output=True, text=True, env=env)
                if r.returncode != 0:
                    print(f"FAIL {name} [{tag}]: compile failed\n{r.stderr}",
                          file=sys.stderr)
                    return 1
                com = open(com_path, "rb").read()
                if len(com) > PAYLOAD_SECTORS * 512:
                    print(f"FAIL {name} [{opt_name}]: .COM is {len(com)} bytes (boot shim loads "
                          f"{PAYLOAD_SECTORS * 512})", file=sys.stderr)
                    return 1

                img = bytearray(FLOPPY_BYTES)
                img[0:512] = boot
                img[512:512 + len(com)] = com
                with open(img_path, "wb") as f:
                    f.write(img)

                r = subprocess.run(
                    [tools["qemu-system-i386"], "-machine", "pc", "-boot", "a",
                     "-drive", f"if=floppy,format=raw,file={img_path}",
                     "-display", "none", "-serial", "stdio",
                     "-device", "isa-debug-exit,iobase=0xf4,iosize=0x04",
                     "-no-reboot"],
                    input=b"", capture_output=True, timeout=60)
                want_rc = (exp_exit << 1) | 1
                got_out = r.stdout.decode("latin-1")
                if r.returncode != want_rc or got_out != exp_out:
                    print(f"FAIL {name} [{tag}]: exit={r.returncode} (wanted {want_rc}), "
                          f"stdout={got_out!r} (wanted {exp_out!r})\n"
                          f"qemu stderr={r.stderr.decode('latin-1')!r}", file=sys.stderr)
                    return 1
            modes = "O2+O0+8086" if name in CPU_8086_TESTS else "O2+O0"
            print(f"test_8086_emu [{name}]: exit={exp_exit}, output={exp_out!r} (PASS, {modes})")
            passed += 1

        total = len(TESTS) * 2 + len(CPU_8086_TESTS)
        print(f"test_8086_emu: {passed}/{len(TESTS)} tests passed "
              f"({total} runs, optimized and -O0)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
