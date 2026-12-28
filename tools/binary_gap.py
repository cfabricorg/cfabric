#!/usr/bin/env python3
"""Side-by-side machine-code comparison of two binaries/objects.

    python3 tools/binary_gap.py A B [--match REGEX] [--arch x64]

Designed for comparing a CFabric output object against a rustc/clang
executable without requiring the second compiler to be integrated into the
CFabric pipeline.  Per matched symbol it reports bytes, instructions,
bytes/instruction, stack-memory references, calls, branches, FP/SIMD
instructions and packed SIMD width classes (via simd_survey's classifier).
"""
import argparse
import collections
import json
import os
import platform
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from simd_survey import classify_simd_insn
except Exception:
    def classify_simd_insn(arch, asm):
        return None

FN_RE = re.compile(r"^([0-9a-fA-F]+)\s+<(.+)>:$")
INSN_RE = re.compile(r"^\s*([0-9a-fA-F]+):\s+((?:[0-9a-fA-F]{2}\s+)+)\s*(.*)$")
STACK_RE = re.compile(r"\(%(?:rbp|rsp)(?:,[^)]*)?\)")
FP_ARITH_RE = re.compile(
    r"^v?(?:add|sub|mul|div|sqrt|min|max|u?comi|comis|round|fmadd\d*|fmsub\d*|fnmadd\d*|fnmsub\d*)"
    r"[a-z0-9]*(?:ss|sd|ps|pd)?$")
PACKED_RE = re.compile(r"^v?(?:padd|psub|pmul|pmin|pmax|pand|por|pxor|pcmpeq|pshuf|punpck|"
                       r"psadbw|movdqu|movdqa|movups|movaps|movupd|movapd|addps|addpd|"
                       r"subps|subpd|mulps|mulpd|divps|divpd|minps|minpd|maxps|maxpd|"
                       r"blend|broadcast|perm|shufps|shufpd|unpck|lane|extract|insert)")


def disasm(binary):
    for cmd in (["objdump", "-d", "-C", binary],
                ["llvm-objdump", "-d", "--demangle", binary]):
        if not shutil.which(cmd[0]):
            continue
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip():
            return r.stdout
    return ""


def scan(binary, match_re, arch):
    out = disasm(binary)
    if not out:
        return {}, "no disassembly (missing symbols/section headers?)"
    cur = None
    funcs = collections.OrderedDict()
    for line in out.splitlines():
        m = FN_RE.match(line.strip())
        if m:
            name = m.group(2)
            cur = name if (match_re is None or match_re.search(name)) else None
            if cur:
                funcs.setdefault(cur, {"bytes": 0, "insns": 0, "stack": 0, "calls": 0,
                                       "branches": 0, "xmm": 0, "fp_arith": 0,
                                       "packed": 0, "widths": collections.Counter()})
            continue
        if cur is None:
            continue
        m2 = INSN_RE.match(line)
        if not m2:
            continue
        raw = m2.group(2).split()
        asm = m2.group(3).strip()
        if not asm:
            continue
        f = funcs[cur]
        f["bytes"] += len(raw)
        f["insns"] += 1
        mn = asm.split(None, 1)[0].lower()
        if STACK_RE.search(asm):
            f["stack"] += 1
        if mn == "call" or mn.startswith("call"):
            f["calls"] += 1
        if mn.startswith("j") or mn.startswith("b."):
            f["branches"] += 1
        if "%xmm" in asm or "%ymm" in asm or "%zmm" in asm:
            f["xmm"] += 1
        if FP_ARITH_RE.match(mn):
            f["fp_arith"] += 1
        w = classify_simd_insn(arch, asm)
        if w:
            f["packed"] += 1
            f["widths"][w] += 1
    return funcs, None


def totals(funcs):
    t = collections.Counter()
    widths = collections.Counter()
    for f in funcs.values():
        for k, v in f.items():
            if k == "widths":
                widths.update(v)
            else:
                t[k] += v
    t["widths"] = widths
    return t


def fmt_widths(w):
    if not w:
        return "-"
    return ",".join(f"{k}:{w[k]}" for k in ("AVX512-512", "AVX2-256", "SSE-128", "NEON-128") if w.get(k, 0))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--match", default=None, help="regex on demangled symbol name")
    ap.add_argument("--arch", choices=("auto", "arm64", "x64"), default="auto")
    ap.add_argument("--json", default=None)
    args = ap.parse_args()
    arch = args.arch
    if arch == "auto":
        arch = "arm64" if platform.machine().lower() in ("arm64", "aarch64") else "x64"
    mre = re.compile(args.match) if args.match else None
    fa, err_a = scan(args.a, mre, arch)
    fb, err_b = scan(args.b, mre, arch)
    print(f"A = {args.a}  ({len(fa)} matched functions)")
    print(f"B = {args.b}  ({len(fb)} matched functions)")
    if err_a:
        print(f"  A: {err_a}")
    if err_b:
        print(f"  B: {err_b}")
    print()
    print(f"{'function':<28} {'A bytes':>8} {'B bytes':>8} {'A ins':>6} {'B ins':>6} "
          f"{'A B/in':>7} {'B B/in':>7} {'A stack':>7} {'B stack':>7} "
          f"{'A call':>6} {'B call':>6} {'A br':>5} {'B br':>5} "
          f"{'A xmm':>6} {'B xmm':>6} {'A pack':>6} {'B pack':>6}  A/B SIMD")
    print("-" * 150)
    # Pair exact symbols first, then crate-qualified names such as
    # `raytracer::shade` with `shade`.  Unmatched rows remain visible.
    pairs = []
    used_a, used_b = set(), set()
    for ka in fa:
        tail = ka.split("::")[-1]
        cand = [kb for kb in fb if kb not in used_b and
                (kb == ka or kb.split("::")[-1] == tail)]
        if cand:
            kb = max(cand, key=lambda x: fb[x]["insns"])
            pairs.append((ka, kb)); used_a.add(ka); used_b.add(kb)
    for ka in fa:
        if ka not in used_a:
            pairs.append((ka, None))
    for kb in fb:
        if kb not in used_b:
            pairs.append((None, kb))
    for ka, kb in pairs:
        a = fa.get(ka) if ka else None
        b = fb.get(kb) if kb else None
        name = ka or kb
        def col(f, key):
            return (f or {}).get(key, 0)
        def ratio(f, key):
            return f"{f[key]/f['insns']:.2f}" if f and f["insns"] else "-"
        aw = fmt_widths(a["widths"]) if a else "-"
        bw = fmt_widths(b["widths"]) if b else "-"
        print(f"{name:<28} {col(a,'bytes'):>8} {col(b,'bytes'):>8} "
              f"{col(a,'insns'):>6} {col(b,'insns'):>6} "
              f"{ratio(a,'bytes'):>7} {ratio(b,'bytes'):>7} "
              f"{col(a,'stack'):>7} {col(b,'stack'):>7} "
              f"{col(a,'calls'):>6} {col(b,'calls'):>6} "
              f"{col(a,'branches'):>5} {col(b,'branches'):>5} "
              f"{col(a,'xmm'):>6} {col(b,'xmm'):>6} "
              f"{col(a,'packed'):>6} {col(b,'packed'):>6}  {aw} / {bw}")
    ta, tb = totals(fa), totals(fb)
    def tr(k):
        return f"{tb[k]/ta[k]:.2f}x" if ta[k] else "-"
    print("-" * 150)
    print(f"{'TOTAL':<28} {ta['bytes']:>8} {tb['bytes']:>8} "
          f"{ta['insns']:>6} {tb['insns']:>6} "
          f"{ta['bytes']/ta['insns'] if ta['insns'] else 0:>7.2f} "
          f"{tb['bytes']/tb['insns'] if tb['insns'] else 0:>7.2f} "
          f"{ta['stack']:>7} {tb['stack']:>7} {ta['calls']:>6} {tb['calls']:>6} "
          f"{ta['branches']:>5} {tb['branches']:>5} "
          f"{ta['xmm']:>6} {tb['xmm']:>6} {ta['packed']:>6} {tb['packed']:>6}  "
          f"B/A: bytes={tr('bytes')} ins={tr('insns')} stack={tr('stack')} calls={tr('calls')} br={tr('branches')}")
    if args.json:
        data = {
            "a": {"path": args.a, "functions": {
                k: {**v, "widths": dict(v["widths"])} for k, v in fa.items()},
                "totals": {**ta, "widths": dict(ta["widths"])}},
            "b": {"path": args.b, "functions": {
                k: {**v, "widths": dict(v["widths"])} for k, v in fb.items()},
                "totals": {**tb, "widths": dict(tb["widths"])}},
        }
        with open(args.json, "w") as f:
            json.dump(data, f, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
