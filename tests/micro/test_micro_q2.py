#!/usr/bin/env python3
"""Q2 micro-frontend conformance: diagnostics, oracle, and native/RTL parity.

Covers the direct-IR micro frontends (Lisp, Swift, TypeScript) that live under
src/micro/. Diagnostics must fail with source/line information and no stdout;
the shared checksum kernel is compared with a native/reference oracle when one
is available (swiftc, cfrt_lisp_vm, or Node/Bun/Deno for TypeScript); Swift and
Lisp are also compiled through --verilog --tb and checked in Verilator.
Missing or inapplicable hosts are reported as SKIP, never as failures.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CFABRIC = ROOT / "cfabric"
EXPECTED = 2870
DIRECT = ("lisp", "swift", "ts")
EXT = {"lisp": "lisp", "swift": "swift", "ts": "ts"}


def compiler(*args, env=None, timeout=180):
    return subprocess.run([str(CFABRIC), *args], env=env, capture_output=True,
                          text=True, timeout=timeout)


def enabled_direct():
    result = compiler("--frontends")
    if result.returncode != 0:
        raise AssertionError(result.stderr)
    rows = {}
    for line in result.stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            rows[parts[0]] = (parts[1], parts[2])
    return {name for name in DIRECT if rows.get(name) == ("micro", "direct-ir")}


SWIFT_Q2 = """\
var total = 0
var i = 1
while i <= 20 {
    total = total + i * i
    i = i + 1
}
print(total)
"""

LISP_Q2 = """\
(define loop (lambda (i acc)
  (if (< 20 i) acc (loop (+ i 1) (+ acc (* i i))))))
(loop 1 0)
"""

TS_Q2 = """\
function compute(): number {
    let total: number = 0;
    let i: number = 1;
    while (i <= 20) {
        total = total + i * i;
        i = i + 1;
    }
    return total;
}
console.log(compute());
"""

SOURCES = {"swift": SWIFT_Q2, "lisp": LISP_Q2, "ts": TS_Q2}

DIAGNOSTICS = (
    ("swift", "print(nope)", 1, "unknown variable 'nope'"),
    ("swift", "let x: Int? = 1\nif x && true { print(1) }", 2,
     "requires a scalar value"),
    ("lisp", "\n(+ 1 2", 2, "cannot be read"),
    ("lisp", "\n(define pair (lambda (x) (quote (1 2))))", 2,
     "outside the bytecode subset"),
    ("ts", "function main(): void {\nconst x = 1; x = 2; }", 2,
     "cannot assign to const"),
    ("ts", "function main(): void {\n/* never closed", 2, "unterminated"),
)


def check_native(path, lang):
    result = compiler(str(path))
    want_rc = (EXPECTED & 0xFF) if lang == "lisp" else 0
    assert result.returncode == want_rc and result.stdout == f"{EXPECTED}\n", \
        (lang, result.returncode, result.stdout, result.stderr)
    return result


def swift_oracle(path, tmp):
    if not shutil.which("swiftc"):
        return None
    binary = tmp / "q2_swift_oracle"
    build = subprocess.run(["swiftc", "-O", str(path), "-o", str(binary)],
                           capture_output=True, text=True, timeout=300)
    assert build.returncode == 0, build.stderr
    run = subprocess.run([str(binary)], capture_output=True, text=True,
                         timeout=60)
    assert run.returncode == 0 and run.stdout == f"{EXPECTED}\n", \
        (run.returncode, run.stdout, run.stderr)
    return "swiftc -O"


def lisp_oracle(path):
    env = os.environ.copy()
    env["CF_LISP_VM"] = "1"
    result = compiler(str(path), env=env)
    assert result.returncode == (EXPECTED & 0xFF) and \
        result.stdout == f"{EXPECTED}\n", \
        (result.returncode, result.stdout, result.stderr)
    return "cfrt_lisp_vm"


def ts_oracle(path):
    candidates = []
    for exe, prefix in (("bun", ["bun", "run"]),
                        ("node", ["node"]),
                        ("node", ["node", "--experimental-strip-types"]),
                        ("deno", ["deno", "run"])):
        exe_path = shutil.which(exe)
        if not exe_path:
            continue
        command = [exe_path, *prefix[1:], str(path)]
        try:
            result = subprocess.run(command, capture_output=True, text=True,
                                    timeout=60)
        except subprocess.TimeoutExpired:
            continue
        if result.returncode == 0:
            assert result.stdout == f"{EXPECTED}\n", \
                (" ".join(prefix), result.stdout, result.stderr)
            return " ".join(prefix)
    return None


def check_rtl(path, lang, tmp):
    out = tmp / f"q2_{lang}.v"
    build = compiler("--verilog", "--tb", "-o", str(out), str(path))
    assert build.returncode == 0, build.stderr
    rtl = out.read_text()
    assert "UNSUPPORTED" not in rtl, f"{lang}: RTL contains an UNSUPPORTED hole"
    obj = tmp / f"obj_q2_{lang}"
    verilator = shutil.which("verilator")
    vb = subprocess.run([verilator, "--binary", "--Wno-lint",
                         "--top-module", "tb_main", "--Mdir", str(obj),
                         "-o", "sim", str(out)],
                        capture_output=True, text=True, timeout=600)
    assert vb.returncode == 0, vb.stderr
    sim = subprocess.run([str(obj / "sim")], capture_output=True, text=True,
                         timeout=120)
    assert f"PRINTF={EXPECTED}" in sim.stdout, sim.stdout
    if lang == "lisp":
        assert f"RESULT={EXPECTED}" in sim.stdout, sim.stdout


def main():
    if not CFABRIC.exists():
        sys.exit(f"missing {CFABRIC}; run make first")
    enabled = enabled_direct()
    if not enabled:
        print("SKIP q2 micro conformance (no direct-IR micro frontends enabled)")
        return 0

    passed = skipped = 0
    with tempfile.TemporaryDirectory() as tmpname:
        tmp = Path(tmpname)

        # 1. Diagnostics: fail nonzero, empty stdout, source path and line.
        n_diag = 0
        for idx, (lang, source, line, needle) in enumerate(DIAGNOSTICS):
            if lang not in enabled:
                continue
            path = tmp / f"bad_{lang}_{idx}.{EXT[lang]}"
            path.write_text(source)
            result = compiler(str(path))
            assert result.returncode != 0, (lang, source)
            assert result.stdout == "", (lang, result.stdout)
            assert f"{path}:{line}:" in result.stderr, (lang, result.stderr)
            assert needle in result.stderr, (lang, result.stderr)
            n_diag += 1
        if n_diag:
            passed += 1
            print(f"PASS diagnostics ({n_diag} source/line cases)")

        # 2. Native checksum + oracle, per enabled language.
        for lang in ("swift", "lisp", "ts"):
            if lang not in enabled:
                continue
            path = tmp / f"q2.{EXT[lang]}"
            path.write_text(SOURCES[lang])
            check_native(path, lang)
            if lang == "swift":
                oracle = swift_oracle(path, tmp)
            elif lang == "lisp":
                oracle = lisp_oracle(path)
            else:
                oracle = ts_oracle(path)
            if oracle is None:
                skipped += 1
                print(f"SKIP oracle {lang} (native/reference runtime not found)")
            else:
                passed += 1
                print(f"PASS oracle {lang} ({oracle})")

        # 3. Native <-> RTL parity. TypeScript has no RTL lowering yet; its
        # explicit diagnostic is part of the contract and is checked here.
        for lang in ("swift", "lisp"):
            if lang not in enabled:
                continue
            if not shutil.which("verilator"):
                skipped += 1
                print(f"SKIP rtl {lang} (verilator not installed)")
                continue
            check_rtl(tmp / f"q2.{EXT[lang]}", lang, tmp)
            passed += 1
            print(f"PASS rtl {lang} (Verilator parity)")
        if "ts" in enabled:
            result = compiler("--verilog", "--lang=ts", "-e",
                              "function main(): number { return 1; }")
            assert result.returncode != 0 and \
                "requires an ARM64 or x86-64 native target" in result.stderr, \
                result.stderr
            skipped += 1
            print("SKIP rtl ts (no RTL lowering; --verilog diagnostic checked)")

    print(f"Q2 micro conformance: {passed} passed, {skipped} skipped")
    return 0


if __name__ == "__main__":
    sys.exit(main())
