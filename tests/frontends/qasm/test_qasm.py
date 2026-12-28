#!/usr/bin/env python3
"""OpenQASM 2 subset frontend: examples, control flow, diagnostics, --exe."""

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "cfabric"
EXAMPLES = ROOT / "examples" / "qasm"


def run(path):
    return subprocess.run([str(CFABRIC), str(path)], capture_output=True, text=True)


def fails(tmp, name, src, needle):
    path = Path(tmp) / name
    path.write_text(src)
    r = run(path)
    assert r.returncode != 0, f"{name}: unexpectedly succeeded: {r.stdout}"
    assert needle in r.stderr, f"{name}: stderr missing {needle!r}: {r.stderr}"
    return r.stderr.splitlines()[0]


def main():
    if not CFABRIC.exists():
        sys.exit(f"missing {CFABRIC}")
    failures = 0
    total = 0

    def case(name, fn):
        nonlocal failures, total
        total += 1
        try:
            how = fn()
            print(f"PASS {name:<22} {how}")
        except AssertionError as e:
            failures += 1
            print(f"FAIL {name}: {e}")

    def example(name, want):
        path = EXAMPLES / name
        assert path.exists(), f"missing {path}"
        r = run(path)
        assert r.returncode == 0, f"{name}: {r.stderr}"
        assert r.stdout.strip() == want, f"{name}: got {r.stdout.strip()!r}, want {want!r}"
        return want

    with tempfile.TemporaryDirectory() as tmp:
        def case_examples():
            example("bell.qasm", "c=11")
            example("ghz.qasm", "c=111")
            example("grover2.qasm", "c=11")
            example("teleport.qasm", "c=01")
            return "bell/ghz/grover2/teleport"
        case("examples", case_examples)

        def qasm_run(name, body, want):
            src = "OPENQASM 2.0;\ninclude \"qelib1.inc\";\n" + body
            path = Path(tmp) / name
            path.write_text(src)
            r = run(path)
            assert r.returncode == 0, f"{name}: {r.stderr}"
            assert r.stdout.strip() == want, f"{name}: got {r.stdout.strip()!r}, want {want!r}"

        def case_gates():
            qasm_run("hh.qasm", """
qreg q[1]; creg c[1];
h q[0]; h q[0];
measure q[0] -> c[0];
""", "c=0")
            qasm_run("x.qasm", """
qreg q[1]; creg c[1];
x q[0];
measure q[0] -> c[0];
""", "c=1")
            qasm_run("rz.qasm", """
qreg q[1]; creg c[1];
h q[0]; rz(pi) q[0]; h q[0];
measure q[0] -> c[0];
""", "c=1")
            qasm_run("u3.qasm", """
qreg q[1]; creg c[1];
u3(pi, 0, pi) q[0];
measure q[0] -> c[0];
""", "c=1")
            qasm_run("rxry.qasm", """
qreg q[2]; creg c[2];
rx(2*pi) q[0];
ry(-pi) q[1];
measure q[0] -> c[0];
measure q[1] -> c[1];
""", "c=10")
            qasm_run("ccx.qasm", """
qreg q[3]; creg c[3];
x q[0]; x q[1];
ccx q[0], q[1], q[2];
measure q[2] -> c[0];
""", "c=001")
            qasm_run("swap.qasm", """
qreg q[2]; creg c[2];
x q[0];
swap q[0], q[1];
measure q[1] -> c[1];
""", "c=10")
            qasm_run("reset.qasm", """
qreg q[1]; creg c[1];
h q[0]; reset q[0];
measure q[0] -> c[0];
""", "c=0")
            qasm_run("regs.qasm", """
qreg a[1]; qreg b[2]; creg lo[1]; creg hi[2];
x a[0]; x b[1];
measure a[0] -> lo[0];
measure b[0] -> hi[0];
measure b[1] -> hi[1];
""", "lo=1\nhi=10")
            return "gates + multiple registers"
        case("gates", case_gates)

        def case_teleport1():
            qasm_run("teleport1.qasm", """
qreg q[3]; creg c[2];
x q[0];
h q[1]; cx q[1], q[2];
cx q[0], q[1]; h q[0];
measure q[0] -> c[0];
measure q[1] -> c[1];
if (c == 1) x q[2];
if (c == 2) z q[2];
if (c == 3) x q[2];
if (c == 3) z q[2];
measure q[2] -> c[1];
""", "c=11")
            return "|1> teleported and corrected"
        case("teleport_if", case_teleport1)

        def case_diag():
            fails(tmp, "big.qasm", "OPENQASM 2.0;\nqreg q[25];\n", "more than 24 qubits")
            fails(tmp, "badgate.qasm", "OPENQASM 2.0;\nqreg q[1];\nfoo q[0];\n", "unknown gate")
            fails(tmp, "gate.qasm", "OPENQASM 2.0;\nqreg q[1];\ngate g a { x a; }\n",
                  "custom gate definitions")
            fails(tmp, "range.qasm", "OPENQASM 2.0;\nqreg q[1];\nx q[3];\n", "out of range")
            fails(tmp, "noreg.qasm", "OPENQASM 2.0;\nqreg q[1];\nx z[0];\n", "unknown register")
            fails(tmp, "noq.qasm", "OPENQASM 2.0;\ncreg c[1];\n", "declares no qubits")
            fails(tmp, "cond.qasm",
                  "OPENQASM 2.0;\nqreg q[1]; creg c[1];\nif (c = 1) x q[0];\n",
                  "expected '=='")
            return "7 rejected"
        case("diagnostics", case_diag)

        def case_exe():
            if not shutil.which("cc"):
                return "skipped"
            exe = Path(tmp) / "ghz_exe"
            r = subprocess.run([str(CFABRIC), "--exe", "-o", str(exe),
                                str(EXAMPLES / "ghz.qasm")], capture_output=True, text=True)
            assert r.returncode == 0, f"--exe failed: {r.stderr}"
            out = subprocess.run([str(exe)], capture_output=True, text=True)
            assert out.returncode == 0 and out.stdout.strip() == "c=111", out.stdout
            return "linked"
        case("exe", case_exe)

    if failures:
        sys.exit(f"{failures} qasm test(s) failed")
    print(f"{total}/{total} qasm tests passed")


if __name__ == "__main__":
    main()
