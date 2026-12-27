"""Check LA64 ELF images and execute on QEMU virt if installed."""
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[3]
CC = ROOT / "cfabric"
QEMU = shutil.which("qemu-system-loongarch64")

CASES = {
    "lp64": ("""#if !defined(__loongarch__) || __loongarch_grlen != 64
#error wrong target
#endif
int main(void) { return 100*sizeof(int) + 10*sizeof(void*) + sizeof(long); }""", 488),
    "globals": ("""volatile int i = 3; int a[4];
int main(void) { a[i] += 5; return a[i] + "test"[i]; }""", 121),
    "recursion": ("""int fib(int n) { return n < 2 ? n : fib(n-1) + fib(n-2); }
int main(void) { return fib(10); }""", 55),
    "frame": ("""int main(void) { volatile int a[800]; int s=0;
for (int i=0; i<800; ++i) { a[i]=i; s+=a[i]; } return s; }""", 319600),
    "vla": ("""volatile int size = 17;
int main(void) {
    int a[size];
    for (int i=0; i<size; i++) a[i]=i * 3;
    return a[size-3];
}""", 42),
    "math": ("""volatile long a=-201, b=17;
int main(void) { return 300 + (a/b)*10 + a%b; }""", 176),
    "constant": ("""volatile unsigned long k=0xdeadbeef81234567UL;
int main(void) { return (k >> 32) == 0xdeadbeefUL ? (k & 255) : 0; }""", 103),
    "indirect": ("""int plus(int a,int b) { return a+b; }
int (*volatile fp)(int,int)=plus;
int main(void) { return fp(15,27); }""", 42),
    "arguments": ("""int sum(int a,int b,int c,int d,int e,int f,int g,int h,int i,int j) {
return a+b+c+d+e+f+g+h+i+j; }
int main(void) { return sum(1,2,3,4,5,6,7,8,9,10); }""", 55),
    "goto": ("""volatile int i = 1;
int main(void) {
    void *labels[] = { &&zero, &&one };
    goto *labels[i];
zero: return 0;
one: return 42;
}""", 42),
    "atomics": ("""unsigned char bytes[4] = {1,2,3,4};
unsigned short halves[2] = {100,200};
long x = 7; int y = 8;
int main(void) {
    long e = 10;
    int bad = 1;
    if (__atomic_fetch_add(&bytes[2], 255, 5) != 3 || bytes[2] != 2 || bytes[3] != 4) return 1;
    if (__atomic_exchange_n(&halves[1], 500, 5) != 200 || halves[0] != 100) return 2;
    if (__atomic_fetch_add(&x, 3, 5) != 7) return 3;
    if (!__atomic_compare_exchange_n(&x, &e, 42, 0, 5, 5)) return 4;
    if (__atomic_compare_exchange_n(&y, &bad, 0, 0, 5, 5) || bad != 8) return 5;
    __atomic_store_n(&y, 4, 3);
    if (__atomic_fetch_xor(&y, 7, 5) != 4 || __atomic_load_n(&y, 2) != 3) return 6;
    return x;
}""", 42),
    "varargs": ("""#include <stdarg.h>
int sum(int n, ...) {
    va_list ap; va_start(ap, n); int s = 0;
    for (int i=0; i<n; i++) s += va_arg(ap, int);
    double tail = va_arg(ap, double);
    va_end(ap); return s + (int)tail;
}
int main(void) { return sum(9,1,2,3,4,5,6,7,8,9,10.5); }""", 55),
    "double": ("""volatile double d=3.5;
double f(double x, int n) { return x*n+0.5; }
int main(void) { return d>2.0 ? (int)f(d, 12) : 0; }""", 42),
    "unsigned_fp": ("""volatile unsigned long x = 0xc000000000000000UL, y = 42;
int main(void) {
    double d = (double)x;
    float f = (float)y;
    return (unsigned long)d == x ? (unsigned)f : 0;
}""", 42),
    "float": ("""volatile float a=3.5f, b=2.0f;
int main(void) { return (int)((a/b)*24.0f); }""", 42),
}


def run(image, stops=(0x200018, 0x20001c)):
    cmd = [QEMU, "-M", "virt", "-m", "1G", "-kernel", image,
           "-display", "none", "-monitor", "stdio"]
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as proc:
        try:
            time.sleep(0.25)
            output, _ = proc.communicate("info registers\nquit\n", timeout=5)
        finally:
            if proc.poll() is None:
                proc.kill()
    assert proc.returncode == 0 and "r3 0000000007000000" in output, output
    assert int(re.search(r"PC=([0-9a-f]+)", output)[1], 16) in stops, output
    return int(re.search(r"GPR04:\s+r4 ([0-9a-f]+)", output)[1], 16)


def check_object(directory):
    source, obj = directory / "call.c", directory / "call.o"
    source.write_text("""extern int twice(int);
int add = 3;
int *p = &add;
int main(void) { return twice(18) + add + *p; }
""")
    subprocess.run([CC, "--arch=la64", "-c", "-o", obj, source], check=True)
    data = obj.read_bytes()
    assert struct.unpack_from("<HH", data, 16) == (1, 258)
    shoff = struct.unpack_from("<Q", data, 40)[0]
    count = struct.unpack_from("<H", data, 60)[0]
    relocations = set()
    for i in range(count):
        sh = struct.unpack_from("<IIQQQQIIQQ", data, shoff + i*64)
        if sh[1] == 4:
            for off in range(sh[4], sh[4] + sh[5], sh[9]):
                relocations.add(struct.unpack_from("<I", data, off + 8)[0])
    assert relocations == {2, 66, 71, 72}, relocations
    print("PASS ELF relocations")
    mc = shutil.which("llvm-mc") or shutil.which("/opt/homebrew/opt/llvm/bin/llvm-mc")
    linker = ["ld.lld"] if shutil.which("ld.lld") else ["zig", "ld.lld"]
    if not mc or not shutil.which(linker[0]) or not QEMU:
        print("SKIP independent link (requires llvm-mc, LLD and QEMU)")
        return
    start, image = directory / "start.o", directory / "linked.elf"
    subprocess.run([mc, "-triple=loongarch64", "-filetype=obj", "-o", start],
                   check=True, text=True, input=""" .text
.global _start
_start:
lu12i.w $sp,0x7000
bl main
1: b 1b
.global twice
twice:
add.d $a0,$a0,$a0
jr $ra
""")
    subprocess.run([*linker, "--image-base=0x200000", "-o", image, start, obj], check=True)
    entry = struct.unpack_from("<Q", image.read_bytes(), 24)[0]
    assert run(image, [entry + 8]) == 42
    print("PASS independent link")


def check_linux(directory):
    source, image = directory / "linux.c", directory / "linux"
    source.write_text("""#ifndef __linux__
#error missing Linux target
#endif
int main(int argc, char **argv) { return argc + 41; }
""")
    for args in [["--target=loongarch64-linux"], ["--arch=la64", "--exe"]]:
        subprocess.run([CC, *args, "-o", image, source], check=True)
        data = image.read_bytes()
        start = struct.unpack_from("<Q", data, 72)[0]
        # addi.d a7,zero,93 and syscall 0
        assert struct.pack("<II", 0x02c1740b, 0x002b0000) in data[start:start+64]
        if shutil.which("qemu-loongarch64"):
            assert subprocess.run(["qemu-loongarch64", image], timeout=5).returncode == 42
    print("PASS Linux startup" if shutil.which("qemu-loongarch64") else "PASS Linux encoding (execution skipped)")


def check(directory):
    source, image = directory / "program.c", directory / "program.elf"
    for name, (code, expected) in CASES.items():
        source.write_text(code + "\n")
        for opt in ["-O0", "-O2"]:
            subprocess.run([CC, "--arch=loongarch64", opt, "-o", image, source], check=True)
            data = image.read_bytes()
            assert data[:7] == b"\x7fELF\2\1\1"
            assert struct.unpack_from("<HHIQ", data, 16) == (2, 258, 1, 0x200000)
            assert struct.unpack_from("<I", data, 48)[0] == 0x43
            if QEMU:
                result = run(image)
                assert result == expected, (name, opt, result, expected)
        print("PASS", name)
    for code, error in [
        ("int f(void) { return 1; }", "main"),
        ("extern int missing(void); int main(void) { return missing(); }", "missing"),
    ]:
        source.write_text(code + "\n")
        result = subprocess.run([CC, "--arch=loongarch64", "-o", image, source],
                                capture_output=True, text=True)
        assert result.returncode and error in result.stderr, result
    check_object(directory)
    check_linux(directory)
    if not QEMU:
        print("SKIP execution (qemu-system-loongarch64 unavailable)")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp))
