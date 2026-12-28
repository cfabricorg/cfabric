#!/usr/bin/env python3
"""Cross-check the cfabric statevector against itsubaki/qasm as an oracle.

Set QASM_ORACLE to a built github.com/itsubaki/qasm binary:

    git clone --depth 1 https://github.com/itsubaki/qasm
    (cd qasm && go build -o /tmp/qasm-go .)
    QASM_ORACLE=/tmp/qasm-go python3 tests/frontends/qasm/oracle_itsubaki.py

Each circuit is written once in the QASM 2 subset this repository accepts,
run through cfabric with CF_QASM_STATE=1 to dump the final amplitudes, and
mechanically translated to OpenQASM 3 for itsubaki/qasm. Bit order differs:
itsubaki displays qubit 0 as the leftmost character, cfabric's basis index has
qubit 0 as the least significant bit, so the oracle's bitstring is reversed
when mapped onto the basis index. Amplitudes are compared up to a global phase.
"""
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = (Path(sys.argv[1]).resolve()
           if len(sys.argv) > 1 and not sys.argv[1].startswith("--")
           else ROOT / "cfabric")
ORACLE = os.environ.get("QASM_ORACLE")
TOL = 2e-3

# name: (qubit count, QASM 2 source)
CASES = {
    "bell": (2, """
OPENQASM 2.0;
qreg q[2];
h q[0];
cx q[0], q[1];
"""),
    "ghz": (3, """
OPENQASM 2.0;
qreg q[3];
h q[0];
cx q[0], q[1];
cx q[1], q[2];
"""),
    "all-1q": (2, """
OPENQASM 2.0;
qreg q[2];
h q[0];
t q[0];
sdg q[0];
tdg q[1];
s q[1];
rx(pi/3) q[0];
ry(-pi/5) q[1];
rz(pi/7) q[0];
p(pi/9) q[1];
"""),
    "u-gates": (2, """
OPENQASM 2.0;
qreg q[2];
u3(pi/3, pi/4, pi/5) q[0];
u2(pi/6, pi/7) q[1];
u1(pi/8) q[0];
cx q[0], q[1];
"""),
    "2q-gates": (3, """
OPENQASM 2.0;
qreg q[3];
h q[0];
h q[1];
crz(pi/3) q[0], q[1];
cp(pi/5) q[0], q[2];
cu1(-pi/4) q[2], q[1];
cy q[1], q[2];
cz q[0], q[2];
swap q[0], q[2];
"""),
    "3q-gates": (3, """
OPENQASM 2.0;
qreg q[3];
h q[0];
h q[1];
ry(pi/3) q[2];
ccx q[0], q[1], q[2];
cswap q[2], q[0], q[1];
"""),
    "qft3": (3, """
OPENQASM 2.0;
qreg q[3];
x q[2];
h q[0];
cp(pi/2) q[0], q[1];
cp(pi/4) q[0], q[2];
h q[1];
cp(pi/2) q[1], q[2];
h q[2];
swap q[0], q[2];
"""),
    "deutsch": (2, """
OPENQASM 2.0;
qreg q[2];
h q[0];
x q[1];
h q[1];
cx q[0], q[1];
h q[0];
"""),
    "ch": (2, """
OPENQASM 2.0;
qreg q[2];
h q[0];
ry(pi/3) q[1];
ch q[0], q[1];
crz(pi/2) q[1], q[0];
"""),
    "entangled-rot": (4, """
OPENQASM 2.0;
qreg q[4];
h q[0];
ry(pi/7) q[1];
cx q[0], q[1];
rz(-pi/3) q[2];
cx q[1], q[2];
crz(pi/4) q[2], q[3];
h q[3];
cp(pi/6) q[0], q[3];
rx(pi/5) q[2];
ccx q[0], q[1], q[3];
"""),
}


def to_qasm3(src):
    src = src.replace("OPENQASM 2.0;", 'OPENQASM 3.0;\ninclude "stdgates.inc";')
    src = re.sub(r'\s*include\s+"qelib1\.inc";', "", src)
    src = re.sub(r"qreg\s+(\w+)\[(\d+)\];", r"qubit[\2] \1;", src)
    src = re.sub(r"creg\s+\w+\[\d+\];", "", src)
    src = re.sub(r"cu1\s*\(", "cp(", src)
    src = re.sub(r"(?m)^(\s*)u\s*\(", r"\1u3(", src)
    return src


def run_cfabric(src, tmp, name):
    path = Path(tmp) / (name + ".qasm")
    path.write_text(src)
    env = dict(os.environ, CF_QASM_STATE="1")
    r = subprocess.run([str(CFABRIC), str(path)], capture_output=True, text=True, env=env)
    assert r.returncode == 0, f"cfabric failed: {r.stderr}"
    amps = {}
    for line in r.stdout.splitlines():
        if line.startswith("state "):
            _, i, re_, im_ = line.split()
            amps[int(i)] = complex(float(re_), float(im_))
    return amps


def run_oracle(src, n, tmp, name):
    path = Path(tmp) / (name + ".qasm3")
    path.write_text(to_qasm3(src))
    with open(path) as f:
        r = subprocess.run([ORACLE], stdin=f, capture_output=True, text=True)
    assert r.returncode == 0, f"oracle failed: {r.stderr}"
    amps = {}
    pat = re.compile(r"^\[([01 ]+)\]\s+\(\s*([-+]?[0-9.]+)\s*([-+]?[0-9.]+)i\)")
    for line in r.stdout.splitlines():
        m = pat.match(line.strip())
        if not m:
            continue
        bits = m.group(1).replace(" ", "")
        assert len(bits) == n, f"bitstring width {bits} != {n}"
        # itsubaki: qubit 0 is the leftmost bit; cfabric: qubit 0 is the LSB.
        idx = sum((ch == "1") << i for i, ch in enumerate(bits))
        amps[idx] = complex(float(m.group(2)), float(m.group(3)))
    return amps


def worst_error(ours, ref, size):
    """Compare two amplitude dictionaries up to a global phase."""
    if not ours:
        return None
    pivot = max(range(size), key=lambda k: abs(ours.get(k, 0j)))
    if abs(ours.get(pivot, 0j)) < 1e-9 or abs(ref.get(pivot, 0j)) < 1e-9:
        return None
    ratio = ours[pivot] / ref[pivot]
    return max(abs(ours.get(k, 0j) - ratio * ref.get(k, 0j)) for k in range(size))


# Unmodified upstream testdata files that do not measure (so the final
# statevector can be compared directly).
ITSUBAKI_STATE_FILES = (
    "testdata/bell.qasm",
    "testdata/deutsch_jozsa_constant.qasm",
    "testdata/deutsch_jozsa_balanced.qasm",
    "testdata/qft.qasm",
    "testdata/qsp.qasm",
    "testdata/svg/inv_qft.qasm",
    "testdata/svg/barrier.qasm",
    "testdata/emit.qasm",
    "testdata/grover.qasm",
    "testdata/quantum_counting.qasm",
    "testdata/svg/grover.qasm",
)


def run_file_compare(directory):
    """Run the unmodified itsubaki testdata files through both implementations."""
    directory = Path(directory)
    failed = 0
    env = dict(os.environ, CF_QASM_STATE="1")
    for rel in ITSUBAKI_STATE_FILES:
        path = directory / rel
        r = subprocess.run([str(CFABRIC), str(path)], capture_output=True, text=True,
                           env=env, cwd=str(directory))
        assert r.returncode == 0, f"{rel}: cfabric failed: {r.stderr}"
        ours = {}
        for line in r.stdout.splitlines():
            if line.startswith("state "):
                _, i, re_, im_ = line.split()
                ours[int(i)] = complex(float(re_), float(im_))
        with open(path) as f:
            q = subprocess.run([ORACLE], stdin=f, capture_output=True, text=True,
                               cwd=str(directory))
        assert q.returncode == 0, f"{rel}: oracle failed: {q.stderr}"
        ref = {}
        pat = re.compile(r"^\[([01 ]+)\]\s+\(\s*([-+]?[0-9.]+)\s*([-+]?[0-9.]+)i\)")
        for line in q.stdout.splitlines():
            m = pat.match(line.strip())
            if not m:
                continue
            bits = m.group(1).replace(" ", "")
            idx = sum((ch == "1") << i for i, ch in enumerate(bits))
            ref[idx] = complex(float(m.group(2)), float(m.group(3)))
        size = 1 << (len(ours).bit_length() - 1)
        if len(ours) != size or size < 2:
            size = max(ours) + 1 if ours else 0
        err = worst_error(ours, ref, size)
        ok = err is not None and err <= TOL
        print(f"{'PASS' if ok else 'FAIL'} {rel:<40} max err = "
              f"{(err if err is not None else float('nan')):.5f}")
        if not ok:
            failed += 1
    return failed


def write_golden(path, tmp):
    """Store the oracle statevectors as JSON so the test suite checks them
    against cfabric without needing Go or the itsubaki checkout."""
    golden = {}
    for name, (n, src) in CASES.items():
        ref = run_oracle(src, n, tmp, name)
        size = 1 << n
        golden[name] = {
            "n": n,
            "amps": [[round(ref.get(k, 0j).real, 6), round(ref.get(k, 0j).imag, 6)]
                     for k in range(size)],
        }
    Path(path).write_text(json.dumps(golden, indent=1) + "\n")
    print(f"wrote {len(golden)} oracle states to {path}")


def main():
    args = sys.argv[2:] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") else sys.argv[1:]
    if not ORACLE or not Path(ORACLE).exists():
        print("SKIP oracle check: set QASM_ORACLE to a built itsubaki/qasm binary")
        return 0
    failed = 0
    with tempfile.TemporaryDirectory() as tmp:
        if len(args) == 2 and args[0] == "--write-golden":
            write_golden(args[1], tmp)
            return 0
        if len(args) == 2 and args[0] == "--itsubaki-dir":
            failed = run_file_compare(args[1])
            if failed:
                print(f"{failed} itsubaki testdata file(s) failed")
                return 1
            print(f"{len(ITSUBAKI_STATE_FILES)} itsubaki testdata files agree")
            return 0
        for name, (n, src) in CASES.items():
            ours = run_cfabric(src, tmp, name)
            ref = run_oracle(src, n, tmp, name)
            size = 1 << n
            err = worst_error(ours, ref, size)
            norm = sum(abs(v) ** 2 for v in ours.values())
            ok = err is not None and err <= TOL and abs(norm - 1.0) < 1e-6
            print(f"{'PASS' if ok else 'FAIL'} {name:<12} max|a - phase*ref| = "
                  f"{(err if err is not None else float('nan')):.5f}")
            if not ok:
                failed += 1
    if failed:
        print(f"{failed} oracle case(s) failed")
        return 1
    print(f"{len(CASES)}/{len(CASES)} oracle cases agree with itsubaki/qasm")
    return 0


if __name__ == "__main__":
    sys.exit(main())
