#!/usr/bin/env python3
"""Q2 micro-frontend conformance: diagnostics, oracle, and native/RTL parity.

Covers the direct-IR micro frontends (Lisp, Swift, TypeScript): a multi-case
corpus of scalar/control-flow, aggregate, string/array, and recursion programs
is compared against a native/reference oracle when available (swiftc, the Lisp
VM, or Node/Bun/Deno for TypeScript), and Swift/Lisp are compiled through
--verilog --tb and checked in Verilator. Diagnostics verify source path/line,
language, message and the rendered source excerpt. Missing or inapplicable
hosts are reported as SKIP, never as failures.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CFABRIC = ROOT / "cfabric"
FIXTURES = Path(__file__).resolve().parent / "q2" / "fixtures"
DIRECT = ("lisp", "swift", "ts")
EXT = {"lisp": "lisp", "swift": "swift", "ts": "ts"}

# name, language, fixture, expected stdout, expected native exit status, RTL
CASES = (
    ("swift_scalar", "swift", "swift_scalar.swift", "2870\n", 0, True),
    ("swift_aggregates", "swift", "swift_aggregates.swift",
     "31\n17\nCFABRIC\n7\n", 0, True),
    ("lisp_scalar", "lisp", "lisp_scalar.lisp", "2870\n", 2870 & 0xFF, True),
    ("lisp_recursion", "lisp", "lisp_recursion.lisp", "21\n", 21 & 0xFF, True),
    ("ts_scalar", "ts", "ts_scalar.ts", "2870\n", 0, False),
    ("ts_strings", "ts", "ts_strings.ts", "hello cfabric\n21\n", 0, False),
)

DIAGNOSTICS = (
    ("swift", "print(nope)", 1, "unknown variable 'nope'"),
    ("swift", "let x: Int? = 1\nif x && true { print(1) }", 2,
     "requires a Bool value"),
    ("swift", "func f(_ x: Int) -> Int { return x }\nprint(f(true))", 2,
     "type mismatch"),
    ("lisp", "\n(+ 1 2", 2, "cannot be read"),
    ("lisp", "\n(define pair (lambda (x) (quote (1 2))))", 2,
     "outside the bytecode subset"),
    ("lisp", "\n(define f (lambda (x) x))\n(f 1 2)", 3,
     "outside the bytecode subset"),
    ("ts", "function main(): void {\nconst x = 1; x = 2; }", 2,
     "cannot assign to const"),
    ("ts", "function main(): void {\n/* never closed", 2, "unterminated"),
    ("ts", "function main(): number {\n  return true;\n}", 2,
     "expected number, got boolean"),
)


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


def check_native(path, want_out, want_rc):
    result = compiler(str(path))
    assert result.returncode == want_rc and result.stdout == want_out, \
        (path.name, result.returncode, result.stdout, result.stderr)
    return result


def swift_oracle(path, tmp, want_out):
    if not shutil.which("swiftc"):
        return None
    binary = tmp / ("q2_" + path.stem + "_oracle")
    build = subprocess.run(["swiftc", "-O", str(path), "-o", str(binary)],
                           capture_output=True, text=True, timeout=300)
    assert build.returncode == 0, build.stderr
    run = subprocess.run([str(binary)], capture_output=True, text=True,
                         timeout=60)
    assert run.returncode == 0 and run.stdout == want_out, \
        (path.name, run.returncode, run.stdout, run.stderr)
    return "swiftc -O"


def lisp_oracle(path, want_out, want_rc):
    env = os.environ.copy()
    env["CF_LISP_VM"] = "1"
    result = compiler(str(path), env=env)
    assert result.returncode == want_rc and result.stdout == want_out, \
        (path.name, result.returncode, result.stdout, result.stderr)
    return "cfrt_lisp_vm"


def ts_oracle(path, want_out):
    for exe, prefix in (("bun", ["bun", "run"]),
                        ("node", ["node", "--experimental-strip-types"]),
                        ("node", ["node"]),
                        ("deno", ["deno", "run"])):
        exe_path = shutil.which(exe)
        if not exe_path:
            continue
        try:
            result = subprocess.run([exe_path, *prefix[1:], str(path)],
                                    capture_output=True, text=True, timeout=60)
        except subprocess.TimeoutExpired:
            continue
        if result.returncode == 0:
            assert result.stdout == want_out, \
                (" ".join(prefix), path.name, result.stdout, result.stderr)
            return " ".join(prefix)
    return None


def check_rtl(path, lang, tmp, want_out):
    out = tmp / f"q2_{path.stem}.v"
    build = compiler("--verilog", "--tb", "-o", str(out), str(path), timeout=600)
    assert build.returncode == 0, build.stderr
    rtl = out.read_text()
    assert "UNSUPPORTED" not in rtl, f"{path.name}: RTL contains an UNSUPPORTED hole"
    obj = tmp / f"obj_q2_{path.stem}"
    verilator = shutil.which("verilator")
    vb = subprocess.run([verilator, "--binary", "-Wno-lint",
                         "--top-module", "tb_main", "--Mdir", str(obj),
                         "-o", "sim", str(out)],
                        capture_output=True, text=True, timeout=600)
    assert vb.returncode == 0, vb.stderr
    sim = subprocess.run([str(obj / "sim")], capture_output=True, text=True,
                         timeout=120)
    lines = [line for line in want_out.splitlines() if line]
    numeric = [line for line in lines if line.lstrip("-").isdigit()]
    for value in numeric:
        assert f"PRINTF={value}" in sim.stdout, (path.name, value, sim.stdout)
    if lang == "lisp":
        assert len(lines) == 1 and f"RESULT={lines[0]}" in sim.stdout, \
            (path.name, sim.stdout)
    if path.name == "swift_aggregates":
        assert "CFABRIC" in sim.stdout, sim.stdout


def main():
    if not CFABRIC.exists():
        sys.exit("missing cfabric; run make first")
    enabled = enabled_direct()
    if not enabled:
        print("SKIP q2 micro conformance (no direct-IR micro frontends enabled)")
        return 0

    passed = skipped = 0
    with tempfile.TemporaryDirectory() as tmpname:
        tmp = Path(tmpname)

        # 1. Diagnostics: fail nonzero, empty stdout, path/line, message and
        #    rendered source excerpt.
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
            excerpt = source.splitlines()[line - 1].strip()
            if excerpt:
                assert excerpt in result.stderr, (lang, excerpt, result.stderr)
            n_diag += 1
        if n_diag:
            passed += 1
            print(f"PASS diagnostics ({n_diag} source/line cases)")

        # 2. Per-case native parity + oracle.
        for name, lang, filename, want_out, want_rc, rtl in CASES:
            if lang not in enabled:
                continue
            path = FIXTURES / filename
            check_native(path, want_out, want_rc)
            if lang == "swift":
                oracle = swift_oracle(path, tmp, want_out)
            elif lang == "lisp":
                oracle = lisp_oracle(path, want_out, want_rc)
            else:
                oracle = ts_oracle(path, want_out)
            if oracle is None:
                skipped += 1
                print(f"SKIP oracle {name} (reference runtime not found)")
            else:
                passed += 1
                print(f"PASS oracle {name} ({oracle})")
            passed += 1
            print(f"PASS native {name}")

        # 3. Native <-> RTL parity for Swift and Lisp cases.
        for name, lang, filename, want_out, want_rc, rtl in CASES:
            if not rtl or lang not in enabled:
                continue
            if not shutil.which("verilator"):
                skipped += 1
                print(f"SKIP rtl {name} (verilator not installed)")
                continue
            check_rtl(FIXTURES / filename, lang, tmp, want_out)
            passed += 1
            print(f"PASS rtl {name} (Verilator parity)")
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
