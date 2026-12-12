#!/usr/bin/env python3
"""Differential tests for 2-D arrays (m[i][j]) in CFabric.

Every program in the battery is executed twice: once through CFabric's JIT
(exit code = main's return, stdout compared) and once compiled by the host
C compiler at -O2. The two outputs must agree byte for byte, including exit
codes. This is the same differential style as the rest of the suite, chosen
because a wrong stride or a wrong decay shows up as a wrong number, not as a
compile error.
"""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CF = os.path.join(ROOT, "cfabric")
CC = os.environ.get("CC", "cc")

# (label, source, expected-stdout). Exit codes asserted too.
PROGRAMS = [
    ("global 2-D store/load",
     "int g[3][4]; int main(void){ g[1][2]=5; return g[1][2]; }", ""),
    ("global nested init + read",
     "int g[3][4]={{1,2,3,4},{5,6,7,8},{9,10,11,12}}; int main(void){ return g[1][2]+g[0][3]; }",
     ""),
    ("global row designators",
     "int g[3][4]={[1]={7,8,9,10}}; int main(void){ return g[1][3]; }", ""),
    ("sizeof 2-D",
     "int g[3][4]; int main(void){ return (int)sizeof(g); }", ""),
    ("local nested init",
     "int main(void){ int loc[2][3]={{1,2,3},{4,5,6}}; loc[1][2]+=1; return loc[1][2]; }",
     ""),
    ("local init zeroes omitted rows",
     "int main(void){ int loc[3][3]={{1},{2,3}}; return loc[0][2]+loc[1][1]+loc[2][0]; }", ""),
    ("local static 2-D",
     "int main(void){ static int s[2][2]={{3,4},{5,6}}; return s[1][0]; }", ""),
    ("param int m[][4]",
     "int f(int m[][4]){ return m[1][2]; } int g[3][4]; int main(void){ return f(g); }", ""),
    ("param int m[3][4]",
     "int f(int m[3][4]){ return m[1][2]; } int g[3][4]; int main(void){ return f(g); }", ""),
    ("param int (*m)[4]",
     "int f(int (*m)[4]){ return m[2][1]; } int g[3][4]; int main(void){ return f(g); }", ""),
    ("row pointer variable",
     "int g[3][4]; int main(void){ int (*p)[4]=g; p[2][1]=3; return p[2][1]; }", ""),
    ("row pointer arithmetic (stride 16)",
     "int g[3][4]; int main(void){ return (int)(g[2]-g[0]); }", ""),
    ("&row passes as T(*)[N]",
     "int g[3][4]; int f(int (*m)[4]){ return m[2][3]; } "
     "int main(void){ return f(&g[0]); }", ""),
    ("2-D row decays to 1-D pointer",
     "int f(int *p){ return p[8]; } int g[3][4]; int main(void){ return f(g[2]); }", ""),
    ("typedef row array",
     "typedef int Row[4]; Row m[3]; int main(void){ m[2][3]=1; return m[2][3]; }", ""),
    ("typedef grid",
     "typedef int Grid[3][4]; Grid g; int main(void){ g[2][3]=6; return g[2][3]; }", ""),
    ("local typedef",
     "int main(void){ typedef int R[2]; R m[2]={{5,6},{7,8}}; return m[1][0]; }", ""),
    ("2-D struct field",
     "struct S { int m[2][3]; }; struct S s; int main(void){ s.m[1][2]=8; return s.m[1][2]; }",
     ""),
    ("array of pointers",
     "int *a[3]; int x=1,y=2,z=3; int main(void){ a[0]=&x; a[1]=&y; a[2]=&z; "
     "return *a[0]+*a[1]*10+*a[2]*100; }", ""),
    ("array of function pointers",
     "int add(int a,int b){return a+b;} int mul(int a,int b){return a*b;} "
     "typedef int (*Op)(int,int); Op ops[2]={add,mul}; "
     "int main(void){ return ops[0](3,4)+ops[1](3,4); }", ""),
    ("matrix multiply 8x8 (float)",
     """#include <stdio.h>
float a[8][8], b[8][8], c[8][8];
int main(void) {
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++) {
            a[i][j] = (float)(i * 8 + j);
            b[j][i] = (float)((i * j) % 13);
        }
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++) {
            float s = 0.0f;
            for (int k = 0; k < 8; k++) s += a[i][k] * b[k][j];
            c[i][j] = s;
        }
    /* checksum printed so the comparison does not depend on FP rounding */
    float t = 0.0f;
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++) t += c[i][j];
    printf("mm=%.2f\\n", t);
    return 0;
}""",
     ""),
]


def build_clang(src, out):
    e = subprocess.run([CC, "-O2", "-w", "-std=c99", "-x", "c", "-o", out, "-"],
                       input=src, capture_output=True, text=True)
    if e.returncode != 0:
        raise RuntimeError("host cc failed: " + e.stderr[:400])


def main():
    print("\n=== 2-D arrays: CFabric vs host cc (-O2) ===")
    fails = 0
    with tempfile.TemporaryDirectory() as td:
        for i, (label, src, want) in enumerate(PROGRAMS):
            csrc = os.path.join(td, f"p{i}.c")
            with open(csrc, "w") as f:
                f.write(src)
            cf = subprocess.run([CF, csrc], capture_output=True, text=True,
                                cwd=ROOT, timeout=120)
            hb = os.path.join(td, f"p{i}_host")
            build_clang(src, hb)
            hc = subprocess.run([hb], capture_output=True, text=True, timeout=120)
            ok = cf.stdout == hc.stdout and cf.returncode == hc.returncode
            tag = "PASS" if ok else "FAIL"
            print(f"  [{tag}] {label}: cf={cf.stdout.strip()!r}/{cf.returncode} "
                  f"cc={hc.stdout.strip()!r}/{hc.returncode}")
            if not ok:
                fails += 1
            if want and cf.stdout.strip() != want:
                fails += 1
    if fails:
        print(f"\n{fails} 2-D array test(s) FAILED")
        return 1
    print("  all 2-D array programs agree with the host compiler")
    return 0


if __name__ == "__main__":
    sys.exit(main())
