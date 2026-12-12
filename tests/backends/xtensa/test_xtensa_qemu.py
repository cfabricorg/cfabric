#!/usr/bin/env python3
"""End-to-end ESP32/Xtensa tests: compile C, boot under QEMU, check the exit code.

The image uses the call0 ABI and the QEMU `sim` machine's known-good map:
RAM at 0xD0000000, reset ROM at 0xFE000000, and `simcall` (SYS_exit) for the
return value.  QEMU's process exit status is the guest's a3 (mod 256), so
expected values above 255 are masked.

    python3 tests/backends/xtensa/test_xtensa_qemu.py

Exit status 0 = all passed, 1 = failure, 77 = skip (QEMU/compiler missing).
"""
import os
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")
QEMU = shutil.which("qemu-system-xtensa") or "/opt/homebrew/bin/qemu-system-xtensa"

# (name, source, expected process exit status)
CASES = [
    ("const", "int main(void){return 42;}", 42),
    ("call", "int add(int a,int b){return a+b;}"
             "int main(void){volatile int x=40,y=2; return add(x,y);}", 42),
    ("arith", "int main(void){int a=10,b=3; return a*b + a/b + a%b;}", 34),
    ("loop", "int main(void){int s=0; for(int i=0;i<10;i++) s+=i; return s;}", 45),
    ("fact", "int fact(int n){return n<=1?1:n*fact(n-1);}"
             "int main(void){volatile int n=5; return fact(n);}", 120),
    ("array", "int main(void){int a[10]; for(int i=0;i<10;i++) a[i]=i*i;"
              " return a[3]+a[4];}", 25),
    ("array_sum", "int main(void){int a[10]; for(int i=0;i<10;i++) a[i]=i*i;"
                  " int s=0; for(int j=0;j<10;j++) s+=a[j]; return s;}", 285 & 0xFF),
    ("index", "int main(void){int a[4]; volatile int i=2; a[i]=7; return a[i];}", 7),
    ("chars", "int main(void){signed char a=-5; unsigned char b=250;"
              " short c=-300; unsigned short d=60000;"
              " return (a+10)+(b-240)+(c/100)+(d/1000);}", 72),
    ("shifts", "int main(void){return (1<<6)+(64>>2)+(-8>>1);}", 76),
    ("lt", "int main(void){int a=3,b=5; return a<b;}", 1),
    ("tern", "int main(void){int a=3,b=5; int c=a<b; return c?7:9;}", 7),
    ("ucmp", "int main(void){unsigned int a=0xFFFFFFFFu; return a>5;}", 1),
    ("two_cmp", "int main(void){int x=5; return (x>3)+(x<10);}", 2),
    ("switch", "int main(void){int x=3,r=0;"
               " switch(x){case 1:r=10;break;case 3:r=33;break;default:r=99;}"
               " return r;}", 33),
    ("global", "int g[4]; int main(void){g[0]=1; g[1]=2; return g[0]+g[1];}", 3),
    ("local_str", "int main(void){char *s=\"hello\"; return s[1];}", 101),
    # A data-arena load is opaque to the optimizer, so this keeps a real
    # forward beqz (and exercises the 16-bit density branch).
    ("fwd_branch", "int main(void){int v=*(volatile int*)0xD0100000;"
                   " int r=2; if(v) r=1; return r;}", 2),
]


def skip(msg):
    print(f"SKIP: {msg}")
    sys.exit(77)


def run_qemu(elf):
    """Boot the image.  `-M sim` occasionally dies by signal on the host (a QEMU
    bug, not a guest failure); retry those once so the suite stays meaningful."""
    for attempt in range(2):
        try:
            q = subprocess.run([QEMU, "-M", "sim", "-cpu", "dc232b",
                                "-semihosting", "-monitor", "none",
                                "-kernel", elf],
                               capture_output=True, text=True, timeout=10)
        except subprocess.TimeoutExpired:
            return None, "timeout"
        if q.returncode >= 0:
            return q, q.returncode & 0xFF
        if attempt == 0:
            time.sleep(0.2)
    return q, "qemu crash (-%d)" % (-q.returncode)


def main():
    if not os.path.exists(CF):
        skip(f"compiler not built at {CF}")
    if not os.path.exists(QEMU):
        skip(f"qemu-system-xtensa not found ({QEMU})")

    with tempfile.TemporaryDirectory() as td:
        fails = 0
        total = 0
        for suffix, extra in (("", []), ("/density", ["--density"])):
            for name, src, want in CASES:
                total += 1
                label = name + suffix
                elf = os.path.join(td, name + suffix.replace("/", "_") + ".elf")
                r = subprocess.run([CF, "--arch=xtensa", "--bare-metal"] + extra +
                                   ["-o", elf, "-e", src],
                                   capture_output=True, text=True)
                if r.returncode != 0:
                    print(f"FAIL {label}: compile error: {r.stderr.strip()[:300]}")
                    fails += 1
                    continue
                q, got = run_qemu(elf)
                if got != want:
                    print(f"FAIL {label}: got {got}, want {want}")
                    if q is not None and q.stderr:
                        print(q.stderr.strip()[:300])
                    fails += 1
                else:
                    print(f"ok   {label}: {got}")

        if fails:
            print(f"\n{fails}/{total} ESP32/Xtensa tests failed")
            return 1
        print(f"\nOK: {total}/{total} ESP32/Xtensa tests passed")
        return 0


if __name__ == "__main__":
    sys.exit(main())
