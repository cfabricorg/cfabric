#!/usr/bin/env python3
"""Measure the code-size effect of `--density` on every target that has one.

Compiles a corpus twice per architecture (default vs `--density`) and reports
the emitted code/module bytes.  Xtensa reserves a fixed literal-pool area per
core (512 B) inside `code=`, so its report subtracts `cores * 512` to show the
instruction-size effect; the absolute delta is unaffected either way.

    python3 tools/density_report.py [--verbose] [file.c ...]

Exit status: 0 = every target shrank or stayed equal, 1 = a target grew,
77 = the compiler is not built.
"""
import argparse
import glob
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
XT_POOL_BYTES = 512  # keep in sync with bitstream_xtensa.c

# Target name -> (argv prefix, size-field regex)
TARGETS = {
    "xtensa": (["--arch=xtensa", "--bare-metal"], r"code=(\d+) B"),
    "rv64":   (["--arch=rv64", "--emit-only"], r"code=(\d+) B"),
    "x64":    (["--arch=x64", "--emit-only"], r"code=(\d+) B"),
    "arm64":  (["--arch=arm64", "--emit-only"], r"code=(\d+) B"),
    "wasm":   (["--arch=wasm"], r"module=(\d+) B"),
}


def corpus(arch, extra):
    if extra:
        return [(os.path.basename(p), p) for p in extra]
    if arch == "xtensa":
        # Bare-metal subset: tests/programs use printf/malloc, which this
        # target deliberately does not support yet.
        return [
            ("const", "int main(void){return 42;}"),
            ("loop", "int main(void){int s=0; for(int i=0;i<10;i++) s+=i; return s;}"),
            ("array", "int main(void){int a[10]; for(int i=0;i<10;i++) a[i]=i*i;"
                      " int s=0; for(int j=0;j<10;j++) s+=a[j]; return s;}"),
            ("call", "int add(int a,int b){return a+b;}"
                     " int main(void){volatile int x=40,y=2; return add(x,y);}"),
            ("fact", "int fact(int n){return n<=1?1:n*fact(n-1);}"
                     " int main(void){volatile int n=5; return fact(n);}"),
            ("switch", "int main(void){int x=3,r=0;"
                       " switch(x){case 1:r=10;break;case 3:r=33;break;default:r=99;}"
                       " return r;}"),
            ("fwd_branch", "int main(void){int v=*(volatile int*)0xD0100000;"
                           " int r=2; if(v) r=1; return r;}"),
        ]
    files = sorted(glob.glob(os.path.join(ROOT, "tests", "programs", "*.c")))
    for name in ("raytracer.c", "sudoku.c", "sudoku_dlx.c"):
        p = os.path.join(ROOT, "examples", "c", name)
        if os.path.exists(p):
            files.append(p)
    return [(os.path.basename(p), p) for p in files]


def compile_size(arch, item, density, td):
    name, src = item
    prefix, field = TARGETS[arch]
    out = os.path.join(td, name + "." + arch)
    is_rust = os.path.exists(src) and str(src).endswith(".rs") and \
              arch in ("x64", "arm64", "rv64")
    if is_rust:
        cmd = [CF, "--arch=" + arch, "--stats", "-c", "-o", out]
        if density:
            cmd.append("--density")
        cmd.append(src)
    else:
        cmd = [CF] + prefix + ["--stats"]
        if density:
            cmd.append("--density")
        if arch in ("xtensa", "wasm"):
            cmd += ["-o", out]
        if os.path.exists(src):
            cmd.append(src)
        else:
            cmd += ["-e", src]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    except subprocess.TimeoutExpired:
        return None
    if r.returncode != 0:
        return None
    text = r.stdout + r.stderr
    m = re.search(field, text)
    if not m:
        return None
    size = int(m.group(1))
    cores = 1
    cm = re.search(r"cores=(\d+)", text)
    if cm:
        cores = int(cm.group(1))
    return size, cores


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("files", nargs="*")
    args = ap.parse_args()

    if not os.path.exists(CF):
        print("SKIP: cfabric is not built", file=sys.stderr)
        return 77

    grew = False
    with tempfile.TemporaryDirectory() as td:
        for arch in TARGETS:
            base_total = dens_total = 0
            measured = 0
            rows = []
            for item in corpus(arch, args.files):
                base = compile_size(arch, item, False, td)
                dens = compile_size(arch, item, True, td)
                if base is None or dens is None:
                    continue
                b, ncores = base
                d, _ = dens
                if arch == "xtensa":
                    # Compare instruction bytes, not the fixed pool reservation.
                    b_text = max(0, b - ncores * XT_POOL_BYTES)
                    d_text = max(0, d - ncores * XT_POOL_BYTES)
                else:
                    b_text, d_text = b, d
                if b_text == 0 and d_text == 0:
                    continue
                measured += 1
                base_total += b_text
                dens_total += d_text
                rows.append((item[0], b_text, d_text))
            if not measured:
                print(f"{arch:7}  (no compilable inputs)")
                continue
            delta = dens_total - base_total
            pct = (100.0 * delta / base_total) if base_total else 0.0
            print(f"{arch:7}  {measured:3} files  {base_total:8} -> {dens_total:8} B"
                  f"  {delta:+8} B  ({pct:+6.2f}%)")
            if args.verbose:
                for name, b_text, d_text in rows:
                    d = d_text - b_text
                    if d:
                        print(f"           {name:40} {b_text:7} -> {d_text:7}  {d:+6}")
            if dens_total > base_total:
                grew = True
    return 1 if grew else 0


if __name__ == "__main__":
    sys.exit(main())
