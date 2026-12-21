#!/usr/bin/env python3
"""Where does clang -O3 vectorise and cfabric emit nothing — and at what width?

Compiles every example in the benchmark corpus with both compilers, classifies
emitted SIMD instructions by ISA and vector width (NEON-128 on ARM64; SSE-128,
AVX2-256, AVX512-512 on x86-64), and reports functions where clang vectorises
and cfabric does not.

    python3 tools/simd_survey.py [--dir /tmp] [--bench-prefix bm_] [--arch auto|arm64|x64]
"""
import argparse
import collections
import glob
import os
import platform
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")

# ARM64 NEON 128-bit patterns (lane suffixes + q0..q31 128-bit load/store)
ARM64_SIMD_RE = re.compile(r"\.(2d|4s|16b|2s|4h|8h|8b)\b|\bq(?:[0-9]|[12][0-9]|3[01])\b")

# x86-64 vector width patterns
X64_ZMM_RE = re.compile(r"\bzmm(?:[0-9]|[12][0-9]|3[01])\b|\bk[0-7]\b")
X64_YMM_RE = re.compile(r"\bymm(?:[0-9]|1[0-5])\b")
X64_XMM_RE = re.compile(r"\bxmm(?:[0-9]|1[0-5])\b")
# Scalar FP SSE/AVX mnemonics (exclude from packed SSE-128 counts)
X64_SCALAR_FP_RE = re.compile(
    r"^v?(?:mov|add|sub|mul|div|sqrt|min|max|u?comi|cvts|round|fmadd|fmsub|fnmadd|fnmsub)[a-z0-9]*(?:ss|sd)\b"
)

OBJDUMP_FN_RE = re.compile(r"^[0-9a-fA-F]+\s+<([^>]+)>:$")
OBJDUMP_INSN_RE = re.compile(r"^\s*[0-9a-fA-F]+:\s+(?:[0-9a-fA-F]{2,8}\s+)+\s*(.+)$")


def detect_arch(arg_arch: str) -> str:
    if arg_arch != "auto":
        return arg_arch
    m = platform.machine().lower()
    return "arm64" if m in ("arm64", "aarch64") else "x64"


def classify_simd_insn(arch: str, asm_text: str):
    """Return width bucket ('NEON-128', 'SSE-128', 'AVX2-256', 'AVX512-512') or None."""
    parts = asm_text.strip().split(None, 1)
    if not parts:
        return None
    mnem = parts[0].lower()
    if mnem.startswith(".") or mnem == "udf":
        return None
    if arch == "arm64":
        return "NEON-128" if ARM64_SIMD_RE.search(asm_text) else None
    # x86-64
    if X64_ZMM_RE.search(asm_text):
        return "AVX512-512"
    if X64_YMM_RE.search(asm_text):
        return "AVX2-256"
    if X64_XMM_RE.search(asm_text):
        if X64_SCALAR_FP_RE.match(mnem) or mnem in ("movq", "movd", "vmovq", "vmovd", "pxor", "xorps", "xorpd", "movapd", "movaps"):
            # xorps/xorpd/pxor on identical regs is scalar zeroing; movapd/movaps reg-to-reg is scalar FP copy.
            if mnem in ("movapd", "movaps") and len(parts) > 1 and "(" in parts[1]:
                return "SSE-128"
            if mnem in ("pxor", "xorps", "xorpd") and len(parts) > 1:
                ops = [o.strip() for o in parts[1].split(",")]
                if len(ops) == 2 and ops[0] != ops[1]:
                    return "SSE-128"
            return None
        return "SSE-128"
    return None


def simd_per_function(obj: str, arch: str):
    """Return (counts_by_fn, widths_counter) using objdump -d."""
    out = subprocess.run(["objdump", "-d", obj], capture_output=True, text=True).stdout
    cur = None
    counts = {}
    widths = collections.Counter()
    for line in out.splitlines():
        m_fn = OBJDUMP_FN_RE.match(line.strip())
        if m_fn:
            cur = m_fn.group(1)
            counts.setdefault(cur, 0)
            continue
        m_in = OBJDUMP_INSN_RE.match(line)
        if not m_in:
            continue
        bucket = classify_simd_insn(arch, m_in.group(1))
        if bucket:
            counts[cur or "<none>"] = counts.get(cur or "<none>", 0) + 1
            widths[bucket] += 1
    if counts.get("<none>", 0) == 0:
        counts.pop("<none>", None)
    return counts, widths


def fmt_widths(w: collections.Counter) -> str:
    if not w:
        return "-"
    order = ("AVX512-512", "AVX2-256", "SSE-128", "NEON-128")
    parts = [f"{k}:{w[k]}" for k in order if w.get(k, 0) > 0]
    return ",".join(parts) if parts else "-"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dir", default="/tmp", help="where the benchmark .c files live")
    ap.add_argument("--bench-prefix", default="bm_", help="filename prefix to match")
    ap.add_argument("--arch", choices=("auto", "arm64", "x64"), default="auto",
                    help="target ISA to survey (default: host ISA)")
    ap.add_argument("--show", type=int, default=4, help="functions to list per row")
    args = ap.parse_args()

    arch = detect_arch(args.arch)
    if not os.path.exists(CF):
        print(f"error: {CF} not built", file=sys.stderr)
        return 2

    sources = sorted(glob.glob(os.path.join(args.dir, args.bench_prefix + "*.c")))
    if not sources:
        print(f"error: no {args.bench_prefix}*.c in {args.dir}", file=sys.stderr)
        return 2

    obj_cl = os.path.join(args.dir, f"_simd_survey_clang_{arch}.o")
    obj_cf = os.path.join(args.dir, f"_simd_survey_cfabric_{arch}.o")
    cl_arch_flags = ["-arch", "x86_64"] if (arch == "x64" and sys.platform == "darwin") else (
                    ["-arch", "arm64"] if (arch == "arm64" and sys.platform == "darwin") else [])

    rows, total_missing = [], 0
    tot_cl_w, tot_cf_w = collections.Counter(), collections.Counter()
    for src in sources:
        base = os.path.basename(src)
        name = base[len(args.bench_prefix):-2] if base.startswith(args.bench_prefix) else base[:-2]
        subprocess.run(["clang", "-O3", "-std=c99", *cl_arch_flags, "-c", src, "-o", obj_cl],
                       capture_output=True)
        subprocess.run([CF, f"--arch={arch}", "-c", "-o", obj_cf, src], capture_output=True)
        cl, cl_w = simd_per_function(obj_cl, arch)
        cf, cf_w = simd_per_function(obj_cf, arch)
        tot_cl_w.update(cl_w)
        tot_cf_w.update(cf_w)
        missing = {k: v for k, v in cl.items() if v > 0 and cf.get(k, 0) == 0}
        total_missing += sum(missing.values())
        rows.append((name, sum(cl.values()), cl_w, sum(cf.values()), cf_w, missing))

    print(f"ISA: {arch} | clang widths: [{fmt_widths(tot_cl_w)}] | cfabric widths: [{fmt_widths(tot_cf_w)}]")
    print(f"{'benchmark':<28}{'clang SIMD':>11}{'cfabric':>9}  {'clang widths':<22}  "
          f"functions where clang vectorises and we emit none")
    print("-" * 120)
    for name, tc, cl_w, tf, cf_w, missing in rows:
        listed = ", ".join(f"{k}({v})" for k, v in
                           sorted(missing.items(), key=lambda x: -x[1])[:args.show]) or "-"
        print(f"{name:<28}{tc:>11}{tf:>9}  {fmt_widths(cl_w):<22}  {listed}")

    behind = [r for r in rows if r[5]]
    print("-" * 120)
    print(f"{len(behind)}/{len(rows)} benchmarks have functions clang vectorises and "
          f"cfabric does not ({total_missing} instructions of vector work missing)")
    for junk in (obj_cl, obj_cf):
        try:
            os.unlink(junk)
        except OSError:
            pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
