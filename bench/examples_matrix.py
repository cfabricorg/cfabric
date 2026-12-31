#!/usr/bin/env python3
"""Benchmark the example programs: CFabric vs Clang/FTLC (native) and vs GCC/Clang (RV64).

Scope
-----
The five compute examples in examples/c/ are full programs with main(), printf and
malloc, unlike the micro-kernels in benchmark_vs_clang.py. They are measured in
three places:

  1. ARM64 native (this host): real compile time and real execution time.
     FTLC (when found on PATH / ~/.ftlc/bin / $FTLC) joins this table only:
     upstream ships no x64-macOS or RV64 target.
  2. x86-64 native (Rosetta 2): real compile time and real execution time.
  3. RV64 bare metal (QEMU virt): compile time and *instructions retired*.

RV64 has no hardware here, so the examples are compiled freestanding and the
libc surface they use is shimmed:
  - `printf` becomes `bm_out(fmt, a1..a9)`, a fixed-arity formatter (CFabric
    cannot define variadic functions). Call sites are rewritten mechanically;
    for the five examples every conversion is %d/%lld/%llu, so an int64 arg
    vector is sufficient.
  - `malloc`/`free` become a static bump arena; `sqrt` maps to FSQRT.D and
    `floor` to one shared plain-C helper (GCC's RISCV backend calls libm and
    this toolchain ships no newlib).
The shimmed output is hashed (FNV-1a 64) and compared against the hash of the
native program's stdout, so every RV64 run is verified byte-for-byte.
"""
import os
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HERE = os.path.dirname(os.path.abspath(__file__))
CF = os.path.join(ROOT, "cfabric")
CF_X64 = os.path.join(ROOT, "cfabric-x64")
LINK_LD = os.path.join(HERE, "rv64", "link.ld")
START_S = os.path.join(HERE, "rv64", "start.S")
BUILD = os.path.join(HERE, "examples_build")

EXAMPLES = ["bitcoin_sim", "chess_sim", "raytracer", "sort_merge", "sort_quick", "sudoku", "sudoku_dlx"]

GCC = shutil.which("riscv64-elf-gcc")
QEMU = shutil.which("qemu-system-riscv64")


def find_riscv_clang():
    cands = ["/opt/homebrew/opt/llvm/bin/clang", "/usr/local/opt/llvm/bin/clang",
             shutil.which("clang"), shutil.which("clang-23"), shutil.which("clang-22")]
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "p.c")
        open(src, "w").write("int f(int x){return x+1;}\n")
        for c in cands:
            if not c or not os.path.exists(c):
                continue
            r = subprocess.run([c, "--target=riscv64-unknown-elf", "-march=rv64gc",
                                "-mabi=lp64d", "-c", src, "-o", os.path.join(td, "p.o")],
                               capture_output=True, text=True)
            if r.returncode == 0:
                return c
    return None


CLANG = find_riscv_clang()
NATIVE_CLANG = shutil.which("clang") or "/usr/bin/clang"


def find_ftlc():
    env = os.environ.get("FTLC")
    if env:
        return env if os.path.exists(env) else shutil.which(env)
    for c in (os.path.expanduser("~/.ftlc/bin/ftlc"), "/opt/homebrew/bin/ftlc",
              "/usr/local/bin/ftlc"):
        if os.path.exists(c):
            return c
    return shutil.which("ftlc")


FTLC = find_ftlc()


def run(cmd, timeout=300):
    return subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, timeout=timeout)


def median(vals):
    return statistics.median(vals)


# --------------------------------------------------------------------------
# Native (ARM64 / x86-64) measurements
# --------------------------------------------------------------------------
CF_STATS_RE = re.compile(r"compile=([0-9.]+) us(?: \([^)]*\))? \| exec=([0-9.]+) ms")


def cf_native(cf_cmd, src, runs=7):
    """CFabric in-process JIT: compile us + exec ms come straight from --stats."""
    comp, exe = [], []
    for _ in range(runs):
        r = run(cf_cmd + ["--stats", src])
        m = CF_STATS_RE.search(r.stderr)
        if not m:
            raise RuntimeError(f"no CFabric stats for {src}: {r.stderr[:400]}")
        comp.append(float(m.group(1)) / 1000.0)
        exe.append(float(m.group(2)))
    return median(comp), min(exe)


def cf_native_wall(cf_cmd, src, runs=7):
    """CFabric compile wall-to-wall: one whole process producing a -c object.

    Comparable to clang -c (exec + dyld + headers + codegen + object write);
    the in-process --stats counter is NOT used for the compile column.
    """
    comp = []
    with tempfile.TemporaryDirectory() as td:
        obj = os.path.join(td, "prog.o")
        for _ in range(runs):
            t0 = time.perf_counter()
            r = run(cf_cmd + ["-c", "-o", obj, src])
            comp.append((time.perf_counter() - t0) * 1000.0)
            if r.returncode != 0:
                raise RuntimeError(f"cfabric -c failed for {src}: {r.stderr[:400]}")
    return median(comp)


def measure_startup(build_cmd, run_prefix=None, runs=25):
    """Wall time of a do-nothing binary built/run exactly like the examples.

    `build_cmd(src, binp)` returns the compiler command for one engine, so
    each engine subtracts its own startup (FTLC's static binary differs from
    Clang's dynamic one). On macOS a trivial dynamic executable costs ~2.8 ms
    (dyld + libc init + exit). The examples run in 2-12 ms, so that constant
    is subtracted from the measured wall time to compare against CFabric,
    whose --stats `exec` value is an in-process measurement taken after the JIT.
    """
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "noop.c")
        open(src, "w").write("int main(void){return 0;}\n")
        binp = os.path.join(td, "noop")
        r = run(build_cmd(src, binp))
        if r.returncode != 0:
            raise RuntimeError(f"noop build failed: {r.stderr[:300]}")
        vals = []
        for _ in range(runs):
            t0 = time.perf_counter()
            subprocess.run((run_prefix or []) + [binp], stdout=subprocess.DEVNULL)
            vals.append((time.perf_counter() - t0) * 1000.0)
    return min(vals)   # min: startup is the floor, so the minimum is the estimate


def clang_startup(extra):
    return measure_startup(lambda s, b: [NATIVE_CLANG] + extra + ["-o", b, s],
                           extra_run(extra))


def clang_native(src, extra, startup_ms=0.0, runs=25):
    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "prog")
        obj = os.path.join(td, "prog.o")
        ctimes = []
        for _ in range(3):
            t0 = time.perf_counter()
            r = run([NATIVE_CLANG] + extra + ["-c", "-o", obj, src])
            ctimes.append((time.perf_counter() - t0) * 1000.0)
        if r.returncode != 0:
            raise RuntimeError(f"clang -c failed for {src}: {r.stderr[:400]}")
        r = run([NATIVE_CLANG] + extra + ["-o", binp, src, "-lm"])
        if r.returncode != 0:
            raise RuntimeError(f"clang build failed for {src}: {r.stderr[:400]}")
        etimes = []
        for _ in range(runs):
            t0 = time.perf_counter()
            r = run(extra_run(extra) + [binp])
            etimes.append((time.perf_counter() - t0) * 1000.0)
        if r.returncode != 0:
            raise RuntimeError(f"clang run failed for {src}: {r.stderr[:400]}")
    net = max(0.001, min(etimes) - startup_ms)
    return median(ctimes), net, r.stdout


def ftlc_native(src, startup_ms=0.0, runs=25):
    """FTLC counterpart of clang_native(): full `-o` build compile wall + exec.

    FTLC's `-c` only serializes an `FTLCUNITftlc-unit 1` text file without
    emitting machine code, so we time `-o` (the real compile + codegen + link)
    at `-O2 -j 1` (single-threaded, matching CFabric and Clang).
    FTLC needs no `-lm` (its runtime provides libm).
    Returns (compile_ms, net_exec_ms, stdout); stdout is checked by the caller
    against the Clang -O3 reference output.
    """
    with tempfile.TemporaryDirectory() as td:
        binp = os.path.join(td, "prog")
        ctimes = []
        for _ in range(3):
            t0 = time.perf_counter()
            r = run([FTLC, "-std=c99", "-O2", "-j", "1", "-o", binp, src])
            ctimes.append((time.perf_counter() - t0) * 1000.0)
        if r.returncode != 0:
            raise RuntimeError(f"ftlc build failed for {src}: {r.stderr[:400]}")
        etimes = []
        for _ in range(runs):
            t0 = time.perf_counter()
            r = run([binp])
            etimes.append((time.perf_counter() - t0) * 1000.0)
        if r.returncode != 0:
            raise RuntimeError(f"ftlc run failed for {src}: {r.stderr[:400]}")
    net = max(0.001, min(etimes) - startup_ms)
    return median(ctimes), net, r.stdout


def extra_run(extra):
    return ["arch", "-x86_64"] if "x86_64" in extra else []


# --------------------------------------------------------------------------
# RV64 bare-metal harness
# --------------------------------------------------------------------------
PRELUDE = r"""
#include <stdint.h>
#include <stddef.h>

#define UART0 0x10000000ULL
#define MTIME 0x200BFF8ULL

static void bm_putc(char c) { *(volatile uint8_t *)UART0 = (uint8_t)c; }
static void bm_puts(const char *s) { while (*s) bm_putc(*s++); }
static void bm_put_hex(uint64_t v) {
    static const char d[] = "0123456789abcdef";
    bm_puts("0x");
    for (int i = 60; i >= 0; i -= 4) bm_putc(d[(v >> i) & 0xF]);
}

static uint64_t bm_ticks(void) { return *(volatile uint64_t *)MTIME; }

/* FNV-1a over everything the program prints, so the RV64 run can be compared
 * byte-for-byte with the native program's stdout. */
static uint64_t bm_hash = 0xcbf29ce484222325ULL;
static uint64_t bm_outlen = 0;
static void bm_emit(char c) {
    bm_hash ^= (uint64_t)(uint8_t)c;
    bm_hash *= 0x100000001b3ULL;
    bm_outlen++;
}

static void bm_emit_str(const char *s) { while (*s) bm_emit(*s++); }

static void bm_emit_u64(uint64_t u) {
    char buf[24];
    int n = 0;
    if (u == 0) { bm_emit('0'); return; }
    while (u > 0) { buf[n++] = (char)('0' + (u % 10u)); u /= 10u; }
    while (n > 0) bm_emit(buf[--n]);
}

static void bm_emit_i64(int64_t v) {
    if (v < 0) { bm_emit('-'); bm_emit_u64((uint64_t)(-(v + 1)) + 1u); }
    else       { bm_emit_u64((uint64_t)v); }
}

/* Fixed-arity printf: all conversions in the examples are %d/%lld/%llu, so an
 * int64 argument vector is enough. Padding args (0) are never consumed. */
static void bm_out(const char *fmt, int64_t a1, int64_t a2, int64_t a3,
                   int64_t a4, int64_t a5, int64_t a6, int64_t a7,
                   int64_t a8, int64_t a9) {
    int64_t args[9];
    args[0] = a1; args[1] = a2; args[2] = a3; args[3] = a4; args[4] = a5;
    args[5] = a6; args[6] = a7; args[7] = a8; args[8] = a9;
    int next = 0;
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { bm_emit(*p); continue; }
        p++;
        while (*p == 'l') p++;
        if (*p == '%') { bm_emit('%'); continue; }
        if (*p == 'd' || *p == 'u' || *p == 'x' || *p == 'i') {
            int64_t v = (next < 9) ? args[next] : 0;
            next++;
            if (*p == 'u') bm_emit_u64((uint64_t)v);
            else           bm_emit_i64(v);
            continue;
        }
        /* unsupported conversion: emit it literally so mismatches are loud */
        bm_emit('%');
        bm_emit(*p);
    }
}

#define printf bm_out

/* libc shims */
#define BM_ARENA_BYTES (4u * 1024u * 1024u)
static uint8_t bm_arena[BM_ARENA_BYTES];
static size_t  bm_arena_used = 0;
static void *bm_alloc(size_t n) {
    size_t base = (bm_arena_used + 15u) & ~(size_t)15u;
    if (base + n > BM_ARENA_BYTES) return (void *)0;
    bm_arena_used = base + n;
    return (void *)(bm_arena + base);
}
#define malloc(n) bm_alloc(n)
#define free(p)   ((void)(p))

static double bm_floor(double x) {
    double t = (double)(int64_t)x;
    return (t > x) ? (t - 1.0) : t;
}
#define floor(x) bm_floor(x)
#ifdef __CFABRIC__
#define sqrt(x) sqrt(x)
#else
#define sqrt(x) __builtin_sqrt(x)
#endif

#define main bm_example_main
"""

DRIVER = r"""
#undef main
int bm_example_main(void);

int main(void) {
    uint64_t t0 = bm_ticks();
    volatile int rc = bm_example_main();
    uint64_t t1 = bm_ticks();
    bm_put_hex(t1 - t0);
    bm_putc(' ');
    bm_put_hex(bm_hash);
    bm_putc(' ');
    bm_put_hex(bm_outlen);
    bm_putc(' ');
    bm_put_hex((uint64_t)rc);
    bm_putc('\n');
    return 0;
}
"""

LIB_INC_RE = re.compile(r"^\s*#include\s*<(stdio|stdlib|math|string|time|stdbool|"
                        r"stddef|limits|inttypes)\.h>\s*$")


def rv64_source(src_text):
    """Strip libc headers, rewrite printf call sites to the fixed-arity shim."""
    lines = [l for l in src_text.splitlines(True) if not LIB_INC_RE.match(l)]
    text = "".join(lines)

    out = []
    i = 0
    while True:
        j = text.find("printf", i)
        if j < 0:
            out.append(text[i:])
            break
        if j > 0 and (text[j - 1].isalnum() or text[j - 1] == "_"):
            out.append(text[i:j + 6])
            i = j + 6
            continue
        k = j + 6
        while k < len(text) and text[k] in " \t":
            k += 1
        if k >= len(text) or text[k] != "(":
            out.append(text[i:k])
            i = k
            continue

        p = k
        depth = 0
        args, cur = [], []
        while p < len(text):
            c = text[p]
            if c == '"':
                cur.append(c)
                p += 1
                while p < len(text) and text[p] != '"':
                    if text[p] == "\\" and p + 1 < len(text):
                        cur.append(text[p]); p += 1
                    cur.append(text[p]); p += 1
                if p < len(text):
                    cur.append('"'); p += 1
                continue
            if c == "(":
                depth += 1
                if depth > 1:
                    cur.append(c)
                p += 1
                continue
            if c == ")":
                depth -= 1
                if depth == 0:
                    p += 1
                    break
                cur.append(c); p += 1
                continue
            if c == "," and depth == 1:
                args.append("".join(cur).strip()); cur = []
                p += 1
                continue
            cur.append(c)
            p += 1
        if cur or args:
            args.append("".join(cur).strip())
        if len(args) > 10:
            raise RuntimeError(f"printf with {len(args)} args needs a bigger shim")
        padded = args + ["0"] * (10 - len(args))
        out.append(text[i:j] + "bm_out(" + ", ".join(padded) + ")")
        i = p
    return PRELUDE + "".join(out) + DRIVER


RVM_FLAGS = ["-march=rv64gc", "-mabi=lp64d", "-mcmodel=medany", "-ffreestanding",
             "-fno-math-errno", "-fno-common", "-nostdlib"]


def build_rv64(name, engine, src_text, td):
    src = os.path.join(td, "prog.c")
    open(src, "w").write(src_text)
    elf = os.path.join(td, engine.replace(" ", "_").replace("-", "") + ".elf")
    if engine == "CFabric":
        cmd = [CF, "--bare-metal", "--arch=rv64", "-o", elf, src]
    elif engine.startswith("GCC"):
        cmd = [GCC, "-" + engine.split()[-1].lstrip("-")] + RVM_FLAGS + \
              ["-Wl,--no-warn-rwx-segments", "-T", LINK_LD, "-o", elf, START_S, src]
    else:
        cmd = [CLANG, "-" + engine.split()[-1].lstrip("-"),
               "--target=riscv64-unknown-elf"] + RVM_FLAGS + \
              ["-fuse-ld=lld", "-T", LINK_LD, "-o", elf, START_S, src]
    run(cmd)  # warm-up: first invocation pays cold-cache/page-in costs
    times = []
    for _ in range(3):
        t0 = time.perf_counter()
        r = run(cmd)
        times.append((time.perf_counter() - t0) * 1000.0)
    if r.returncode != 0:
        raise RuntimeError(f"{engine} RV64 build failed for {name}:\n{r.stderr[:800]}")
    return elf, median(times)


def run_rv64(elf, repeat=2):
    vals = []
    for _ in range(repeat):
        r = run([QEMU, "-M", "virt", "-bios", "none", "-nographic",
                 "-icount", "shift=0", "-kernel", elf], timeout=600)
        m = re.search(r"^(0x[0-9a-f]+) (0x[0-9a-f]+) (0x[0-9a-f]+) (0x[0-9a-f]+)$",
                      r.stdout, re.M)
        if not m:
            raise RuntimeError(f"no measurement from {os.path.basename(elf)}: "
                               f"stdout={r.stdout!r} stderr={r.stderr!r}")
        vals.append(tuple(int(g, 16) for g in m.groups()))
    if len({v[0] for v in vals}) != 1:
        raise RuntimeError(f"non-deterministic ticks for {elf}: {vals}")
    return vals[0]


def fnv1a(data):
    h = 0xcbf29ce484222325
    for b in data:
        h ^= b
        h = (h * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h


# --------------------------------------------------------------------------
BTC_SIM_RE = re.compile(
    r"Bitcoin Sim: nodes=\d+ blocks=\d+ txs=(\d+) minted=(\d+) moved=(\d+) hashes=(\d+)"
)
CHESS_SIM_RE = re.compile(
    r"Chess Sim: plies=(\d+) result=\d+ nodes=(\d+)"
)


def main():
    if not os.path.exists(CF):
        print("cfabric not built; run `make` first")
        return 1
    os.makedirs(BUILD, exist_ok=True)

    arm, x64, rv = [], [], []
    btc_metrics = None
    chess_metrics = None
    startup_arm_o0 = clang_startup(["-O0"])
    startup_arm_o3 = clang_startup(["-O3"])
    startup_x64_o3 = clang_startup(["-arch", "x86_64", "-O3"]) if os.path.exists(CF_X64) else 0.0
    startup_ftlc = (measure_startup(lambda s, b: [FTLC, "-std=c99", "-O2", "-j", "1", "-o", b, s])
                    if FTLC else 0.0)
    print("Native + RV64 example matrix")
    print("  process-startup overhead subtracted: ARM64 -O0 %.2f ms, ARM64 -O3 %.2f ms, "
          "x86-64 -O3 %.2f ms, FTLC %s\n" % (
              startup_arm_o0, startup_arm_o3, startup_x64_o3,
              ("%.2f ms" % startup_ftlc) if FTLC else "n/a (FTLC not found)"))

    for name in EXAMPLES:
        src = os.path.join("examples", "c", name + ".c")
        text = open(os.path.join(ROOT, src)).read()
        print(f"  {name}")

        # ---- ARM64 native
        cf_c = cf_native_wall([CF], src)
        _, cf_e = cf_native([CF], src)
        c0_c, c0_e, _ = clang_native(src, ["-O0"], startup_arm_o0)
        c3_c, c3_e, ref_out = clang_native(src, ["-O3"], startup_arm_o3)
        if name == "bitcoin_sim":
            m_btc = BTC_SIM_RE.search(ref_out)
            if m_btc:
                btc_metrics = tuple(int(m_btc.group(i)) for i in range(1, 5))
        elif name == "chess_sim":
            m_ch = CHESS_SIM_RE.search(ref_out)
            if m_ch:
                chess_metrics = tuple(int(m_ch.group(i)) for i in range(1, 3))
        ft_c = ft_e = float("nan")
        ft_ok = None
        if FTLC:
            try:
                ft_c, ft_e, ft_out = ftlc_native(src, startup_ftlc)
                ft_ok = (ft_out == ref_out)
                if not ft_ok:
                    print(f"    [WARN] FTLC output differs from Clang -O3 for {name}")
            except Exception as ex:
                print(f"    [WARN] FTLC failed for {name}: {ex}")
        arm.append((name, cf_c, cf_e, c0_c, c0_e, c3_c, c3_e, ft_c, ft_e, ft_ok))

        # ---- x86-64 native (Rosetta)
        x_cf_c = x_cf_e = x_cl_c = x_cl_e = float("nan")
        if os.path.exists(CF_X64):
            x_cf_c = cf_native_wall(["arch", "-x86_64", CF_X64], src)
            _, x_cf_e = cf_native(["arch", "-x86_64", CF_X64], src)
            x_cl_c, x_cl_e, _ = clang_native(src, ["-arch", "x86_64", "-O3"], startup_x64_o3)
        x64.append((name, x_cf_c, x_cf_e, x_cl_c, x_cl_e))

        # ---- RV64 bare metal
        rv_src = rv64_source(text)
        ref_hash = fnv1a(ref_out.encode())
        row = {"name": name, "engines": {}, "ref_hash": ref_hash, "ok": True}
        if GCC and CLANG and QEMU:
            engines = ["CFabric", "GCC -O2", "GCC -O3", "Clang -O2", "Clang -O3"]
            with tempfile.TemporaryDirectory(dir=BUILD) as td:
                for eng in engines:
                    elf, cms = build_rv64(name, eng, rv_src, td)
                    ticks, h, olen, rc = run_rv64(elf)
                    if h != ref_hash:
                        row["ok"] = False
                    row["engines"][eng] = (ticks * 100, cms, h, olen)
            rv.append(row)
        else:
            print("    [SKIP] RV64 engines (need riscv64-elf-gcc, riscv64 clang, qemu)")

    # ------------------------------------------------------------------ tables
    def fms(v, nd=2):
        return ("%%.%df ms" % nd) % v if v == v else "-"

    def fx(v):
        return "%.2fx" % v if v == v else "-"

    print("\n## ARM64 native (Apple M1): wall-to-wall compile + execution time\n")
    print("| Example | CFabric compile (`-c`, wall) | CFabric exec | Clang -O0 compile (`-c`, wall) | Clang -O0 exec* "
          "| Clang -O3 compile (`-c`, wall) | Clang -O3 exec* | FTLC `-O2 -j 1` compile (`-o`, wall) | FTLC exec* "
          "| CFabric exec vs -O3 | CFabric exec vs FTLC |")
    print("| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |")
    for n, cc, ce, zc, ze, tc, te, fc, fe, _ok in arm:
        print(f"| {n} | **{cc:.2f} ms** | **{ce:.3f} ms** | {zc:.0f} ms | {ze:.3f} ms "
              f"| {tc:.0f} ms | {te:.3f} ms | {fms(fc)} | {fms(fe, 3)} | {ce/te:.2f}x | {fx(ce/fe)} |")
    if FTLC:
        nok = sum(1 for r in arm if r[9])
        print(f"\nFTLC (native ARM64 only; no x64-macOS/RV64 target): stdout matched "
              f"Clang -O3 on {nok}/{len(arm)} examples.")

    if btc_metrics:
        btc_row = next((r for r in arm if r[0] == "bitcoin_sim"), None)
        if btc_row:
            txs, minted, moved, hashes = btc_metrics
            print("\n### Bitcoin Sim throughput (derived from native ARM64 exec time)\n")
            print("| Engine | exec (ms) | tokens minted/s | tokens moved/s | tx/s | hashes/s |")
            print("| :--- | :---: | :---: | :---: | :---: | :---: |")
            for label, ems in [
                ("CFabric", btc_row[2]),
                ("Clang -O0", btc_row[4]),
                ("Clang -O3", btc_row[6]),
                ("FTLC -O2", btc_row[8]),
            ]:
                if ems != ems or ems <= 0.0:
                    print(f"| {label} | - | - | - | - | - |")
                else:
                    sec = ems / 1000.0
                    print(f"| {label} | {ems:.3f} ms | {minted/sec:,.0f} | {moved/sec:,.0f} "
                          f"| {txs/sec:,.0f} | {hashes/sec:,.0f} |")

    if chess_metrics:
        ch_row = next((r for r in arm if r[0] == "chess_sim"), None)
        if ch_row:
            plies, nodes = chess_metrics
            print("\n### Chess Sim throughput (derived from native ARM64 exec time)\n")
            print("| Engine | exec (ms) | nodes/s (NPS) | plies/s |")
            print("| :--- | :---: | :---: | :---: |")
            for label, ems in [
                ("CFabric", ch_row[2]),
                ("Clang -O0", ch_row[4]),
                ("Clang -O3", ch_row[6]),
                ("FTLC -O2", ch_row[8]),
            ]:
                if ems != ems or ems <= 0.0:
                    print(f"| {label} | - | - | - |")
                else:
                    sec = ems / 1000.0
                    print(f"| {label} | {ems:.3f} ms | {nodes/sec:,.0f} | {plies/sec:,.1f} |")

    if os.path.exists(CF_X64):
        print("\n## x86-64 native (SysV AMD64 via Rosetta 2)\n")
        print("| Example | CFabric compile | CFabric exec | Clang -O3 compile | Clang -O3 exec "
              "| CFabric exec vs -O3 |")
        print("| :--- | :---: | :---: | :---: | :---: | :---: |")
        for n, cc, ce, tc, te in x64:
            print(f"| {n} | **{cc:.2f} ms** | **{ce:.3f} ms** | {tc:.0f} ms | {te:.3f} ms "
                  f"| {ce/te:.2f}x |")

    if rv:
        engines = ["CFabric", "GCC -O2", "GCC -O3", "Clang -O2", "Clang -O3"]
        print("\n## RV64 bare metal (QEMU virt): compile time & instructions retired\n")
        hdr = "| Example | " + " | ".join(f"{e} compile" for e in engines) + " | " + \
              " | ".join(f"{e} instr" for e in engines) + " | CFabric vs best |"
        print(hdr)
        print("| " + " | ".join([":---"] * (1 + 2 * len(engines) + 1)) + " |")
        for row in rv:
            en = row["engines"]
            best = max(1, min(en[e][0] for e in engines))
            cells_c = " | ".join(f"{en[e][1]:.1f} ms" for e in engines)
            cells_i = " | ".join(("**%s**" % f"{en[e][0]:,}" if en[e][0] == best
                                  else f"{en[e][0]:,}") for e in engines)
            print(f"| {row['name']} | {cells_c} | {cells_i} | {en['CFabric'][0]/best:.3f} |")

        print("\n### Output verification (RV64 vs native stdout, FNV-1a 64)\n")
        print("| Example | native chars | native hash | RV64 hash | match |")
        print("| :--- | :---: | :---: | :---: | :---: |")
        for row in rv:
            en = row["engines"]["CFabric"]
            print(f"| {row['name']} | {en[3]:,} | 0x{row['ref_hash']:016x} "
                  f"| 0x{en[2]:016x} | {'yes' if row['ok'] else 'NO'} |")
        if all(r["ok"] for r in rv):
            print("\nAll RV64 example outputs are byte-identical to the native runs.")

    return 0


if __name__ == "__main__":
    sys.exit(main())
