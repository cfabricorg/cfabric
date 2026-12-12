#!/usr/bin/env python3
"""CFabric WebAssembly backend smoke/differential tests.

Compiles a small C program to a freestanding .wasm module with `cfabric
--wasm`, validates it when wabt is available, runs it in Node, and checks
integer/array/struct/FP results against known values.

This is the scalar MVP: calls, loops, memory, address-taken locals and floats.
The bench kernels exercise the same path at a larger scale.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")

SOURCE = r"""
int add(int a, int b) { return a + b; }
int fib(int n) { if (n < 2) return n; return fib(n - 1) + fib(n - 2); }
typedef struct { int x, y; } Pair;
int arrays(void) {
    int a[5];
    for (int i = 0; i < 5; i++) a[i] = i * 2;
    int s = 0;
    for (int i = 0; i < 5; i++) s += a[i];
    return s;
}
int struct_test(void) { Pair p; p.x = 3; p.y = 4; return p.x * p.y; }
double fp(double x) { return x * x + 1.5; }
"""

NODE_RUNNER = r"""
const fs = require("fs");
(async () => {
  const bytes = fs.readFileSync(process.argv[2]);
  const inst = await WebAssembly.instantiate(new WebAssembly.Module(bytes), {});
  const e = inst.exports;
  const out = {
    add: e.add(2n, 3n).toString(),
    fib: e.fib(10n).toString(),
    arrays: e.arrays().toString(),
    struct_test: e.struct_test().toString(),
    fp: e.fp(2),
  };
  console.log(JSON.stringify(out));
})().catch((e) => { console.error(e.message); process.exit(1); });
"""


CF_PROG = r"""
#include <stdint.h>
static volatile int cf_zero = 0;

/* nested loops with break/continue: the general structurer's hot path */
static uint64_t nested(void) {
    uint64_t h = 0;
    for (int i = 0; i < 60; i++) {
        for (int j = 0; j < 60; j++) {
            if ((i * 7 + j * 13) % 11 == 0) continue;
            if (j > 40 && i % 5 == 0) break;
            h = h * 131u + (uint64_t)(i * j);
        }
        if (i % 17 == 0) h ^= 0x9e3779b97f4a7c15ull;
    }
    return h;
}

/* switch + do/while + continue */
static int classify(int x) {
    switch (x & 7) {
    case 0: return 3;
    case 1: case 2: return 5;
    case 3: return -1;
    case 4: return 0;
    case 5: return 11;
    case 6: return 2;
    default: return 7;
    }
}
static uint64_t sw(void) {
    uint64_t h = 0; int i = 0;
    do {
        h = h * 33u + (uint64_t)(uint32_t)classify(i);
        if (i % 3 == 0) { i += 2; continue; }
        i++;
    } while (i < 200);
    return h;
}

/* irreducible CFG (goto into a loop body): must fall back to the FSM */
static uint64_t irr(void) {
    uint64_t h = 0; int i = 0, j = 0;
    if (cf_zero) goto inside;
    while (i < 100) {
        i++;
    inside:
        j += i ^ 3;
        h = h * 7u + (uint64_t)j;
        if (j % 19 == 0) break;
    }
    return h;
}

/* BR_CMP_IMM with an immediate >= 0x8000 must stay unsigned. This is the
 * Game Boy memory-map dispatch shape (a < 0x8000u, a < 0xA000u, ...). */
static uint64_t thresholds(uint16_t base) {
    uint64_t h = 0;
    for (uint32_t i = 0; i < 8; i++) {
        uint16_t a = (uint16_t)(base + i * 0x2000u);
        if (a < 0x8000u) h = h * 3u + 1u;
        else if (a < 0xA000u) h = h * 3u + 2u;
        else if (a < 0xC000u) h = h * 3u + 3u;
        else if (a < 0xFE00u) h = h * 3u + 4u;
        else h = h * 3u + 5u;
    }
    return h;
}
uint64_t cf_thresholds(void) { return thresholds(0x1000u) * 1000u + thresholds(0xCFFFu); }

uint64_t cf_checksums(void) { return nested() ^ sw() ^ irr() ^ cf_thresholds(); }
uint64_t cf_nested(void) { return nested(); }
uint64_t cf_sw(void) { return sw(); }
uint64_t cf_irr(void) { return irr(); }
uint64_t cf_thresh(void) { return cf_thresholds(); }
"""

CF_MAIN = r"""
#include <stdio.h>
int main(void) {
    printf("%llu %llu %llu %llu %llu\n",
           (unsigned long long)cf_checksums(), (unsigned long long)cf_nested(),
           (unsigned long long)cf_sw(), (unsigned long long)cf_irr(),
           (unsigned long long)cf_thresh());
    return 0;
}
"""

CF_RUNNER = r"""
const fs = require("fs");
(async () => {
  const mod = new WebAssembly.Module(fs.readFileSync(process.argv[2]));
  const inst = await WebAssembly.instantiate(mod, {});
  const e = inst.exports;
  const u = (x) => BigInt.asUintN(64, x).toString();
  console.log([u(e.cf_checksums()), u(e.cf_nested()), u(e.cf_sw()), u(e.cf_irr()),
               u(e.cf_thresh())].join(" "));
})().catch((e) => { console.error(e.message); process.exit(1); });
"""


def control_flow_case(td, node):
    """Differential structured-control-flow test against the host C compiler."""
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if not cc:
        print("  [SKIP] no host C compiler for differential control-flow test")
        return 0
    src = os.path.join(td, "cf.c")
    nsrc = os.path.join(td, "cf_native.c")
    exe = os.path.join(td, "cf_native")
    wasm = os.path.join(td, "cf.wasm")
    runner = os.path.join(td, "cf_run.js")
    with open(src, "w") as f:
        f.write(CF_PROG)
    with open(nsrc, "w") as f:
        f.write(CF_PROG + CF_MAIN)
    with open(runner, "w") as f:
        f.write(CF_RUNNER)
    r = subprocess.run([cc, "-O1", "-w", "-o", exe, nsrc], capture_output=True, text=True)
    if r.returncode != 0:
        print(f"  [FAIL] native control-flow build: {r.stderr.strip()[:200]}")
        return 1
    nat = subprocess.run([exe], capture_output=True, text=True)
    r = subprocess.run([CF, "--wasm", "-o", wasm, src],
                       capture_output=True, text=True, cwd=ROOT)
    if r.returncode != 0:
        print(f"  [FAIL] wasm control-flow compile: {r.stderr.strip()[:200]}")
        return 1
    validate = shutil.which("wasm-validate")
    if validate:
        v = subprocess.run([validate, wasm], capture_output=True, text=True)
        if v.returncode != 0:
            print(f"  [FAIL] wasm control-flow validate: {v.stderr.strip()[:200]}")
            return 1
    r = subprocess.run([node, runner, wasm], capture_output=True, text=True)
    if r.returncode != 0:
        print(f"  [FAIL] wasm control-flow run: {r.stderr.strip()[:200]}")
        return 1
    ok = r.stdout.strip() == nat.stdout.strip()
    print(f"  [{'PASS' if ok else 'FAIL'}] control flow (structured + FSM fallback)")
    if not ok:
        print(f"         native: {nat.stdout.strip()}")
        print(f"         wasm:   {r.stdout.strip()}")
        return 1
    return 0


def main():
    print("\n=== CFabric WebAssembly backend (scalar MVP) ===")
    node = shutil.which("node")
    if not node:
        print("  [SKIP] node not found")
        return 0
    if not os.path.exists(CF):
        print("  [SKIP] cfabric binary not built")
        return 0

    fails = 0
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "t.c")
        wasm = os.path.join(td, "t.wasm")
        runner = os.path.join(td, "run.js")
        with open(src, "w") as f:
            f.write(SOURCE)
        with open(runner, "w") as f:
            f.write(NODE_RUNNER)

        r = subprocess.run([CF, "--wasm", "-o", wasm, src],
                           capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0:
            print(f"  [FAIL] compile: {r.stderr.strip()[:200]}")
            return 1

        validate = shutil.which("wasm-validate")
        if validate:
            v = subprocess.run([validate, wasm], capture_output=True, text=True)
            if v.returncode != 0:
                print(f"  [FAIL] validate: {v.stderr.strip()[:200]}")
                fails += 1

        r = subprocess.run([node, runner, wasm], capture_output=True, text=True)
        if r.returncode != 0:
            print(f"  [FAIL] node: {r.stderr.strip()[:200]}")
            return 1
        got = json.loads(r.stdout)
        want = {"add": "5", "fib": "55", "arrays": "20", "struct_test": "12",
                "fp": 5.5}
        ok = got == want
        print(f"  [{'PASS' if ok else 'FAIL'}] wasm scalar: {got}")
        if not ok:
            print(f"         want: {want}")
            fails += 1

        # The module exports every defined core; the host can call them by name.
        mod = subprocess.run([node, "-e",
                              "const fs=require('fs');"
                              "WebAssembly.instantiate(fs.readFileSync(process.argv[1]),{}).then(i=>"
                              "console.log(Object.keys(i.instance.exports).join(',')))",
                              wasm], capture_output=True, text=True)
        exports = mod.stdout.strip()
        names_ok = all(n in exports for n in ("add", "fib", "arrays", "struct_test", "fp"))
        print(f"  [{'PASS' if names_ok else 'FAIL'}] exports: {exports}")
        if not names_ok:
            fails += 1

        fails += control_flow_case(td, node)

        with open(src, "w") as f:
            f.write("""
                extern int absent_import(int);
                static int unused(int x) { return absent_import(x); }
                static int (*discarded_pointer)(int) = unused;
                static int callback(int x) { return x + 1; }
                static int (*live_pointer)(int) = callback;
                int answer(int x) { return live_pointer(x); }
            """)
        r = subprocess.run([CF, "--wasm", "--gc-functions", "-o", wasm, src],
                           capture_output=True, text=True, cwd=ROOT)
        if r.returncode != 0:
            print(f"  [FAIL] function collection compile: {r.stderr}")
            return 1
        r = subprocess.run([node, "-e",
                            "const m = new WebAssembly.Module(require('fs').readFileSync(process.argv[1]));"
                            "const x = new WebAssembly.Instance(m).exports;"
                            "if ('unused' in x || 'callback' in x || x.answer(41n) !== 42n) process.exit(1);",
                            wasm], capture_output=True, text=True)
        print(f"  [{'PASS' if r.returncode == 0 else 'FAIL'}] function collection")
        if r.returncode != 0:
            print(r.stderr)
            fails += 1

    if fails:
        print(f"\n{fails} wasm test(s) FAILED")
        return 1
    print("  all WebAssembly tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
