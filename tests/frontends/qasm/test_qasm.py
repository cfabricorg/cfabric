#!/usr/bin/env python3
"""OpenQASM 2 subset frontend: examples, gates, shots, diagnostics, --exe,
and the checked-in statevectors generated from itsubaki/qasm (oracle_golden.json)."""

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else ROOT / "cfabric"
EXAMPLES = ROOT / "examples" / "qasm"
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import oracle_itsubaki  # noqa: E402


def run(path, extra=()):
    return subprocess.run([str(CFABRIC), *extra, str(path)], capture_output=True, text=True)


def worst_error(ours, ref, size):
    """Compare two amplitude dictionaries up to a global phase."""
    pivot = next((k for k in range(size) if abs(ours.get(k, 0j)) > 0.1), None)
    if pivot is None or abs(ref.get(pivot, 0j)) < 1e-9:
        return None
    ratio = ours[pivot] / ref[pivot]
    return max(abs(ours.get(k, 0j) - ratio * ref.get(k, 0j)) for k in range(size))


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
            print(f"PASS {name:<14} {how}")
        except AssertionError as e:
            failures += 1
            print(f"FAIL {name}: {e}")

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)

        def write(name, body):
            path = tmp / name
            path.write_text("OPENQASM 2.0;\n" + body)
            return path

        def qasm_run(name, body, want, extra=()):
            path = write(name, body)
            r = run(path, extra)
            assert r.returncode == 0, f"{name}: {r.stderr}"
            assert r.stdout.strip() == want, f"{name}: got {r.stdout.strip()!r}, want {want!r}"
            return r

        def case_examples():
            want = {
                "bell.qasm": "c=11",
                "ghz.qasm": "c=111",
                "grover2.qasm": "c=11",
                "teleport.qasm": "c=01",
                "error_correct.qasm": "m0=0\nm1=1\nout=1",
            }
            for name, out in want.items():
                r = run(EXAMPLES / name)
                assert r.returncode == 0, f"{name}: {r.stderr}"
                assert r.stdout.strip() == out, f"{name}: got {r.stdout.strip()!r}"
            return "bell/ghz/grover2/teleport"
        case("examples", case_examples)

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

        def case_new_gates():
            # control |1>, target |1>, CH -> |1>|->, H -> |1>|1>
            qasm_run("ch.qasm", """
qreg q[2]; creg c[2];
x q[0]; x q[1];
ch q[0], q[1];
h q[1];
measure q[1] -> c[1];
""", "c=10")
            # cu3(pi/2, 0, pi) == CH: H|0> then H -> |0>
            qasm_run("cu3.qasm", """
qreg q[2]; creg c[2];
x q[0];
cu3(pi/2, 0, pi) q[0], q[1];
h q[1];
measure q[1] -> c[1];
""", "c=00")
            # CCZ flips the phase of |111>: H .. CCZ .. H turns |1> into |0>? no:
            # with both controls |1>, CCZ acts as Z on q[2]; H Z H = X.
            qasm_run("ccz.qasm", """
qreg q[3]; creg c[3];
x q[0]; x q[1];
h q[2];
ccz q[0], q[1], q[2];
h q[2];
measure q[2] -> c[2];
""", "c=100")
            return "ch / cu3 / ccz"
        case("new_gates", case_new_gates)

        def case_gate_defs():
            qasm_run("defs.qasm", """
gate flip a { x a; }
gate myh a { h a; }
gate rot(theta) a { rz(theta) a; }
gate bellish a, b { myh a; cx a, b; }
qreg q[2]; creg c[2];
bellish q[0], q[1];
flip q[0];
flip q[0];
measure q[0] -> c[0];
measure q[1] -> c[1];
""", "c=11")
            qasm_run("defparam.qasm", """
gate rot(theta) a { rz(theta) a; }
gate twice(t) a { rot(t) a; rot(t) a; }
qreg q[1]; creg c[1];
h q[0];
twice(pi/2) q[0];
h q[0];
measure q[0] -> c[0];
""", "c=1")
            qasm_run("defU.qasm", """
gate myx a { U(pi, 0, pi) a; }
qreg q[1]; creg c[1];
myx q[0];
measure q[0] -> c[0];
""", "c=1")
            return "gate defs with params, nesting, U/CX primitives"
        case("gate_defs", case_gate_defs)

        def case_exprs():
            qasm_run("exprs.qasm", """
qreg q[2]; creg c[2];
rx(sin(pi/2)*pi) q[0];
ry(2^0*pi) q[1];
measure q[0] -> c[0];
measure q[1] -> c[1];
""", "c=11")
            qasm_run("exprs2.qasm", """
qreg q[1]; creg c[1];
rx(sqrt(4)*pi/2) q[0];
h q[0]; h q[0];
measure q[0] -> c[0];
""", "c=1")
            return "sin / sqrt / ^"
        case("expressions", case_exprs)

        def case_qasm3():
            def run3(name, body, want):
                path = tmp / name
                path.write_text("OPENQASM 3.0;\ninclude \"stdgates.inc\";\n" + body)
                r = run(path)
                assert r.returncode == 0, f"{name}: {r.stderr}"
                assert r.stdout.strip() == want, f"{name}: got {r.stdout.strip()!r}"

            run3("ghz3.qasm", """
qubit[3] q;
bit[3] c;
h q[0];
cx q[0], q[1];
cx q[1], q[2];
c = measure q;
""", "c=111")
            run3("bcast1.qasm", """
qubit[2] q;
bit[2] c;
x q;
c = measure q;
""", "c=11")
            run3("bcast2.qasm", """
qubit[2] a;
qubit[2] b;
bit[2] c;
x a;
cx a, b;
c = measure b;
""", "c=11")
            run3("single.qasm", """
qubit q;
bit m;
x q;
m = measure q;
""", "m=1")
            run3("bitinit.qasm", """
qubit q;
x q;
bit m = measure q;
""", "m=1")
            run3("resetreg.qasm", """
qubit[2] q;
bit[2] c;
x q;
reset q;
c = measure q;
""", "c=00")
            run3("mixscalar.qasm", """
qubit a;
qubit[2] e;
bit[2] c;
x a;
cx a, e;
c = measure e;
""", "c=11")
            return "qubit/bit declarations, broadcast, register measure/reset"
        case("qasm3", case_qasm3)

        def case_qasm3_advanced():
            def run3(name, body, want):
                path = tmp / name
                path.write_text("OPENQASM 3.0;\ninclude \"stdgates.inc\";\n" + body)
                r = run(path)
                assert r.returncode == 0, f"{name}: {r.stderr}"
                assert r.stdout.strip() == want, f"{name}: got {r.stdout.strip()!r}"

            # User gate definitions shadowing builtins, built from U + gphase
            # and ctrl @ (the itsubaki stdgates pattern).
            run3("defmods.qasm", """
gate x q { U(pi, 0, pi) q; gphase(-pi/2); }
gate h q { U(pi/2, 0, pi) q; gphase(-pi/4); }
gate cx c, t { ctrl @ U(pi, 0, pi) c, t; ctrl @ gphase(-pi/2) c; }
qubit[2] q;

bit[2] c;
h q[0];
cx q[0], q[1];
c = measure q;
""", "c=11")
            run3("ctrl2.qasm", """
qubit[3] q; bit[3] c;
x q[0]; x q[1];
ctrl(2) @ x q[0], q[1], q[2];
c = measure q;
""", "c=111")
            run3("negctrl.qasm", """
qubit[2] q; bit[2] c;
x q[1];
negctrl @ x q[0], q[1];
c = measure q;
""", "c=00")
            run3("ctrl_phase.qasm", """
qubit q; bit c;
h q;
ctrl @ gphase(pi) q;
h q;
c = measure q;
""", "c=1")
            run3("def.qasm", """
def flip(qubit a) { x a; }
def both(qubit[2] r) { flip(r[0]); flip(r[1]); }
qubit[2] q; bit[2] c;
both(q);
c = measure q;
""", "c=11")
            run3("const.qasm", """
const float theta = pi;
qubit q; bit c;
rx(theta) q;
c = measure q;
""", "c=1")
            run3("boolif.qasm", """
qubit[2] q; bit[2] c;
x q[0]; x q[1];
bit m0 = measure q[0];
bit m1 = measure q[1];
if (m0 && m1) { x q[0]; }
if (!m0 || !m1) { x q[1]; }
c = measure q;
""", "c=10\nm0=1\nm1=1")
            run3("bcastctrl.qasm", """
qubit[2] a; qubit[2] b; bit[2] c;
x a;
ctrl @ x a, b;
c = measure b;
""", "c=11")
            return "modifiers, gphase, def, const, boolean if"
        case("qasm3_adv", case_qasm3_advanced)

        def case_qasm3_loops():
            def run3(name, body, want):
                path = tmp / name
                path.write_text("OPENQASM 3.0;\ninclude \"stdgates.inc\";\n" + body)
                r = run(path)
                assert r.returncode == 0, f"{name}: {r.stderr}"
                assert r.stdout.strip() == want, f"{name}: got {r.stdout.strip()!r}"

            run3("forloop.qasm", """
const int n = 2;
qubit[n] q;
bit[n] c;
for int i in [0:n-1] {
    x q[i];
}
c = measure q;
""", "c=11")
            run3("nestedfor.qasm", """
qubit[2] q; bit[2] c;
for int i in [0:1] {
    for int j in [0:(1<<i)-1] {
        x q[i];
    }
}
c = measure q;
""", "c=01")
            run3("vars.qasm", """
const int n = 2;
int N = 2**n;
int R = int(pi/4 * sqrt(float(N)/float(2)));
qubit[1 << n] q;
bit c;
for int i in [0:R-1] {
    x q[i];
}
measure q[0] -> c;
""", "c=1")
            run3("loopexpr.qasm", """
qubit[2] q; bit[2] c;
for int i in [0:1] {
    rx((i + 1) * pi) q[i];
}
c = measure q;
""", "c=01")
            return "for loops, nested bounds, **/sqrt/int vars"
        case("qasm3_loops", case_qasm3_loops)

        def case_qasm2_regmeasure():
            qasm_run("regmeasure.qasm", """
qreg q[2]; creg c[2];
x q[0];
measure q -> c;
""", "c=01")
            path = write("measure_discard.qasm", """
qubit[2] q;
x q[0];
measure q;
""")
            r = run(path)
            assert r.returncode == 0 and r.stdout.strip() == "", (r.returncode, r.stdout)
            return "measure q -> c and measure q;"
        case("reg_measure", case_qasm2_regmeasure)

        def case_hybrid():
            chsh = subprocess.run([str(CFABRIC), str(ROOT / "examples" / "q" / "chsh.c")],
                                  capture_output=True, text=True)
            assert chsh.returncode == 0, chsh.stderr
            m = re.search(r"S\s*=\s*([+-][0-9.]+)", chsh.stdout)
            assert m, chsh.stdout
            s_val = float(m.group(1))
            assert abs(s_val - 2.8284) < 0.15, f"S={s_val}"
            chsh2 = subprocess.run([str(CFABRIC), str(ROOT / "examples" / "q" / "chsh.c")],
                                   capture_output=True, text=True)
            assert chsh2.stdout == chsh.stdout, "chsh output must be reproducible"
            qaoa = subprocess.run([str(CFABRIC), str(ROOT / "examples" / "q" / "qaoa.c")],
                                  capture_output=True, text=True)
            assert qaoa.returncode == 0, qaoa.stderr
            m = re.search(r"best <cut> = ([0-9.]+)", qaoa.stdout)
            assert m, qaoa.stdout
            best = float(m.group(1))
            assert 1.9 <= best <= 2.0001, f"qaoa best cut {best}"
            return f"CHSH S={s_val:.4f}, QAOA cut={best:.4f}"
        case("hybrid_c", case_hybrid)

        def case_noise():
            cmd = [str(CFABRIC), str(ROOT / "examples" / "q" / "bitflip_code.c")]
            r = subprocess.run(cmd, capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            m1 = re.search(r"raw error rate\s*=\s*([0-9.]+)", r.stdout)
            m2 = re.search(r"logical error rate\s*=\s*([0-9.]+)", r.stdout)
            assert m1 and m2, r.stdout
            raw, logical = float(m1.group(1)), float(m2.group(1))
            assert abs(raw - (1 - 0.95 ** 3)) < 0.02, f"raw {raw}"
            assert abs(logical - (3 * 0.05 ** 2 - 2 * 0.05 ** 3)) < 0.01, f"logical {logical}"
            assert logical < raw / 10, f"logical {logical} not suppressed vs raw {raw}"
            r2 = subprocess.run(cmd, capture_output=True, text=True)
            assert r2.stdout == r.stdout, "noise example must be reproducible"
            return f"raw={raw:.4f} logical={logical:.4f} (p=0.05)"
        case("noise", case_noise)

        def case_density_example():
            r = subprocess.run([str(CFABRIC), str(ROOT / "examples" / "q" / "bitflip_code_dm.c")],
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            m1 = re.search(r"raw error probability\s*=\s*([0-9.]+)\s*\(ideal ([0-9.]+)\)", r.stdout)
            m2 = re.search(r"logical error probability\s*=\s*([0-9.]+)\s*\(ideal ([0-9.]+)\)",
                           r.stdout)
            assert m1 and m2, r.stdout
            for got, ideal in (m1.groups(), m2.groups()):
                assert abs(float(got) - float(ideal)) < 1e-5, (got, ideal)
            return f"exact raw={m1.group(1)} logical={m2.group(1)}"
        case("dm_example", case_density_example)

        def case_stabilizer_example():
            r = subprocess.run([str(CFABRIC), str(ROOT / "examples" / "q" / "ghz_stabilizer.c")],
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            assert "P(qubit 0 = 1) = 0.50, P(qubit 31 = 1) = 0.50" in r.stdout, r.stdout
            m = re.search(r"all 32 measurements agree: ([01])", r.stdout)
            assert m, r.stdout
            return f"32-qubit GHZ, outcome {m.group(1)}"
        case("stabilizer", case_stabilizer_example)

        def case_backends():
            det = write("backend_det.qasm", """
qreg q[2]; creg c[2];
x q[0];
h q[1]; h q[1];
cx q[0], q[1];
measure q[0] -> c[0];
measure q[1] -> c[1];
""")
            for b in ("state", "stab", "dm"):
                r = run(det, [f"--qasm-backend={b}"])
                assert r.returncode == 0, f"{b}: {r.stderr}"
                assert r.stdout.strip() == "c=11", f"{b}: got {r.stdout.strip()!r}"
            # 30-qubit GHZ only via the stabilizer backend
            lines = ["OPENQASM 3.0;", "include \"stdgates.inc\";", "qubit[30] q;",
                     "bit[30] c;", "h q[0];"]
            for i in range(29):
                lines.append(f"cx q[{i}], q[{i + 1}];")
            lines.append("c = measure q;")
            big = tmp / "ghz30.qasm"
            big.write_text("\n".join(lines) + "\n")
            r = run(big, ["--qasm-backend=stab"])
            assert r.returncode == 0, r.stderr
            bits = r.stdout.strip()[2:]
            assert len(bits) == 30 and bits in ("0" * 30, "1" * 30), bits
            # diagnostics for backend limits and non-Clifford gates
            ry = write("bad_stab.qasm", "qreg q[1];\nry(pi/3) q[0];\n")
            r = run(ry, ["--qasm-backend=stab"])
            assert r.returncode != 0 and "not Clifford" in r.stderr, r.stderr
            r = run(write("dm_cap.qasm", "OPENQASM 3.0;\nqubit[11] q;\n"),
                    ["--qasm-backend=dm"])
            assert r.returncode != 0 and "more than 10 qubits" in r.stderr, r.stderr
            r = run(det, ["--qasm-backend=stab", "--qasm-noise=0.1"])
            assert r.returncode != 0 and "--qasm-noise" in r.stderr, r.stderr
            r = run(det, ["--qasm-backend=dm", "--qasm-noise=1.5"])
            assert r.returncode != 0 and "--qasm-noise" in r.stderr, r.stderr
            return "state/stab/dm agree; 30-qubit stab GHZ; diagnostics"
        case("backends", case_backends)

        def case_auto():
            # 30-qubit Clifford GHZ: auto must pick the stabilizer backend
            lines = ["OPENQASM 3.0;", "qubit[30] q;", "bit[30] c;", "h q[0];"]
            for i in range(29):
                lines.append(f"cx q[{i}], q[{i + 1}];")
            lines.append("c = measure q;")
            big = tmp / "auto30.qasm"
            big.write_text("\n".join(lines) + "\n")
            r = run(big, ["--qasm-backend=auto"])
            assert r.returncode == 0, r.stderr
            bits = r.stdout.strip()[2:]
            assert len(bits) == 30 and bits in ("0" * 30, "1" * 30), bits
            # Non-Clifford small circuit: auto falls back to the statevector
            ry = write("auto_ry.qasm", """
qreg q[1]; creg c[1];
ry(pi) q[0];
measure q[0] -> c[0];
""")
            r = run(ry, ["--qasm-backend=auto"])
            assert r.returncode == 0 and r.stdout.strip() == "c=1", r.stderr
            # Non-Clifford above 24 qubits is rejected with a clear message
            huge = tmp / "auto_bad30.qasm"
            huge.write_text("OPENQASM 3.0;\nqubit[30] q;\nry(0.3) q[0];\n")
            r = run(huge, ["--qasm-backend=auto"])
            assert r.returncode != 0 and "not Clifford" in r.stderr, r.stderr
            # auto + noise forces the state backend and works
            flip = write("auto_flip.qasm", """
qreg q[1]; creg c[1];
x q[0];
measure q[0] -> c[0];
""")
            r = run(flip, ["--qasm-backend=auto", "--qasm-noise=1.0",
                           "--qasm-noise-model=bitflip"])
            assert r.returncode == 0 and r.stdout.strip() == "c=0", r.stderr
            # auto + CF_QASM_STATE selects the state backend for the dump
            env = dict(os.environ, CF_QASM_STATE="1")
            r = subprocess.run([str(CFABRIC), "--qasm-backend=auto", str(ry)],
                               capture_output=True, text=True, env=env)
            assert r.returncode == 0 and "state 0" in r.stdout, r.stderr
            return "stab for Clifford, state fallback, noise/dump handling"
        case("auto", case_auto)

        def case_runtime_classical():
            def qrun(name, body, want, extra=()):
                path = tmp / name
                path.write_text("OPENQASM 3.0;\ninclude \"stdgates.inc\";\n" + body)
                r = run(path, extra)
                assert r.returncode == 0, f"{name}: {r.stderr}"
                assert r.stdout.strip() == want, f"{name}: got {r.stdout.strip()!r}"

            qrun("runtime_while.qasm", """
qubit q; bit c;
int n = 0;
while (n < 3) {
    x q;
    n += 1;
}
c = measure q;
""", "c=1")
            qrun("runtime_assign.qasm", """
qubit q; bit c;
int k = 2;
float t = pi;
if (k == 2) { k = k * 3; }
if (k == 6) { rx(t) q; }
c = measure q;
""", "c=1")
            qrun("runtime_counter.qasm", """
qubit q; bit c;
int n = 0;
while (n < 4) { n += 1; }
if (n == 4) { x q; }
c = measure q;
""", "c=1")
            qrun("runtime_reassign.qasm", """
qubit q; bit c;
float a = 0.0;
a = pi;
rx(a) q;
c = measure q;
""", "c=1")
            qrun("runtime_block.qasm", """
qubit q; bit c;
int x = 1;
if (x) { int y = 3; x = y; }
if (x == 3) { x q; }
c = measure q;
""", "c=1")
            qrun("def_classical.qasm", """
def rot(qubit a, float theta) { rx(theta) a; return; }
def twice(qubit a, float t) { rot(a, t); rot(a, t); }
def flipk(qubit a, int k) { rx(k * pi) a; }
qubit[2] q; bit[2] c;
twice(q[0], pi/2);
flipk(q[1], 1);
c = measure q;
""", "c=11")
            # value returns are diagnosed
            bad = tmp / "def_ret.qasm"
            bad.write_text('OPENQASM 3.0;\ndef f(int x) -> int { return x; }\n'
                           'qubit q;\n')
            r = run(bad)
            assert r.returncode != 0 and "return values" in r.stderr, r.stderr
            return "while, mutable vars/assignments, blocks, def classical params"
        case("runtime_classical", case_runtime_classical)

        def case_noise_flags():
            flip = write("noise_flip.qasm", """
qreg q[1]; creg c[1];
x q[0];
measure q[0] -> c[0];
""")
            for b in ("state", "dm"):
                r = run(flip, [f"--qasm-backend={b}", "--qasm-noise=1.0",
                               "--qasm-noise-model=bitflip"])
                assert r.returncode == 0, r.stderr
                assert r.stdout.strip() == "c=0", f"{b} noise: {r.stdout.strip()!r}"
            r = run(flip, ["--qasm-backend=dm", "--qasm-noise=0.5",
                           "--qasm-noise-model=bitflip", "--qasm-shots=400",
                           "--qasm-seed=5"])
            assert r.returncode == 0, r.stderr
            seen = {}
            for line in r.stdout.splitlines():
                parts = line.split()
                bits = parts[0][2:]
                cnt, shots = parts[1].split("/")
                assert shots == "400"
                seen[bits] = int(cnt)
            assert sum(seen.values()) == 400 and len(seen) == 2, seen
            return "bit-flip noise after gates (state trajectories + dm exact)"
        case("noise_flags", case_noise_flags)

        def case_includes():
            inc = tmp / "inc"
            inc.mkdir(exist_ok=True)
            (inc / "lib2.qasm").write_text("def flip(qubit a) { x a; }\n")
            (inc / "lib.qasm").write_text(
                'const int K = 1;\n'
                'gate myx a { U(pi, 0, pi) a; gphase(-pi/2); }\n'
                'include "lib2.qasm";\n')
            mainp = inc / "main.qasm"
            mainp.write_text(
                "OPENQASM 3.0;\n"
                'include "stdgates.inc";\n'
                'include "lib.qasm";\n'
                "qubit[2] q;\nbit[2] c;\nmyx q[0];\nflip q[1];\nc = measure q;\n")
            r = run(mainp)
            assert r.returncode == 0, r.stderr
            assert r.stdout.strip() == "c=11", r.stdout
            bad = inc / "bad.qasm"
            bad.write_text('OPENQASM 2.0;\ninclude "missing_inc.qasm";\n')
            r = run(bad)
            assert r.returncode != 0 and "cannot open include" in r.stderr, r.stderr
            (inc / "a.qasm").write_text('include "b.qasm";\n')
            (inc / "b.qasm").write_text('include "a.qasm";\n')
            r = run(inc / "a.qasm")
            assert r.returncode != 0 and "include cycle" in r.stderr, r.stderr
            return "relative, nested, cyclic and missing includes"
        case("includes", case_includes)

        def case_fusion():
            path = write("fuse.qasm", """
qreg q[2]; creg c[2];
h q[0]; h q[0];
x q[1]; x q[1];
h q[0];
rz(pi/2) q[0];
rz(pi/2) q[0];
h q[0];
measure q[0] -> c[0];
measure q[1] -> c[1];
""")
            env = dict(os.environ, CF_QASM_DUMP_C="1")
            r = subprocess.run([str(CFABRIC), str(path)], capture_output=True,
                               text=True, env=env)
            assert r.returncode == 0, r.stderr
            assert r.stdout.strip() == "c=01", r.stdout
            gen = r.stderr
            assert gen.count("cfrt_q_gate1") <= 3, \
                f"expected fusion to leave <=3 gate1 calls: {gen.count('cfrt_q_gate1')}"
            assert "((" in gen, "Rz(pi/2)+Rz(pi/2) should merge into one call"
            r2 = subprocess.run([str(CFABRIC), "--qasm-backend=dm", str(path)],
                                capture_output=True, text=True, env=env)
            assert r2.returncode == 0 and r2.stdout.strip() == "c=01", r2.stdout
            assert r2.stderr.count("cfrt_dm_gate1") <= 3, r2.stderr.count("cfrt_dm_gate1")
            return "H H / X X cancel, Rz merge, dm path too"
        case("fusion", case_fusion)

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

        def case_shots():
            bell = EXAMPLES / "bell.qasm"
            r = run(bell, ["--qasm-shots=200", "--qasm-seed=7"])
            assert r.returncode == 0, r.stderr
            seen = {}
            for line in r.stdout.splitlines():
                parts = line.split()
                assert len(parts) == 2 and parts[0].startswith("c="), line
                bits, frac = parts[0][2:], parts[1]
                count, shots = frac.split("/")
                assert bits in ("00", "11"), bits
                assert int(shots) == 200
                seen[bits] = int(count)
            assert sum(seen.values()) == 200 and len(seen) == 2, seen
            r2 = run(bell, ["--qasm-shots=200", "--qasm-seed=7"])
            assert r2.stdout == r.stdout, "same seed must reproduce the histogram"
            r3 = run(bell, ["--qasm-shots=200", "--qasm-seed=8"])
            assert r3.returncode == 0 and r3.stdout != r.stdout, "different seed gave same histogram"
            # shots without a seed still run (deterministic default seed)
            r4 = run(bell, ["--qasm-shots=50"])
            assert r4.returncode == 0 and sum(int(x.split("/")[0]) for x in
                                              (l.split()[1] for l in r4.stdout.splitlines())) == 50
            return "histogram, --qasm-shots, --qasm-seed"
        case("shots", case_shots)

        def case_golden():
            golden = json.loads((HERE / "oracle_golden.json").read_text())
            assert golden, "oracle_golden.json is empty"
            for name, (n, src) in oracle_itsubaki.CASES.items():
                assert name in golden, f"{name} missing from golden"
                path = tmp / f"oracle_{name}.qasm"
                path.write_text(src)
                env = dict(os.environ, CF_QASM_STATE="1")
                r = subprocess.run([str(CFABRIC), str(path)], capture_output=True,
                                   text=True, env=env)
                assert r.returncode == 0, f"{name}: {r.stderr}"
                ours = {}
                for line in r.stdout.splitlines():
                    if line.startswith("state "):
                        _, i, re_, im_ = line.split()
                        ours[int(i)] = complex(float(re_), float(im_))
                ref = {k: complex(v[0], v[1]) for k, v in enumerate(golden[name]["amps"])}
                err = worst_error(ours, ref, 1 << n)
                assert err is not None and err <= 1.5e-3, f"{name}: max err {err}"
            return f"{len(golden)} states match itsubaki/qasm"
        case("oracle_golden", case_golden)

        def fails(name, src, needle):
            path = tmp / name
            path.write_text(src)
            r = run(path)
            assert r.returncode != 0, f"{name}: unexpectedly succeeded: {r.stdout}"
            assert needle in r.stderr, f"{name}: stderr missing {needle!r}: {r.stderr}"

        def case_diag():
            fails("big.qasm", "OPENQASM 2.0;\nqreg q[25];\n", "more than 24 qubits")
            fails("badgate.qasm", "OPENQASM 2.0;\nqreg q[1];\nfoo q[0];\n", "unknown gate")
            fails("opaque.qasm", "OPENQASM 2.0;\nopaque g a;\n", "opaque")
            fails("dup.qasm", "OPENQASM 2.0;\nqreg q[2];\ncx q[0], q[0];\n", "distinct qubits")
            fails("dup3.qasm", "OPENQASM 2.0;\nqreg q[3];\nccx q[0], q[1], q[0];\n",
                  "distinct qubits")
            fails("dupdef.qasm", "OPENQASM 2.0;\nqreg q[2];\n"
                  "gate g a, b { cx a, b; }\ng q[0], q[0];\n", "distinct qubits")
            fails("range.qasm", "OPENQASM 2.0;\nqreg q[1];\nx q[3];\n", "out of range")
            fails("noreg.qasm", "OPENQASM 2.0;\nqreg q[1];\nx z[0];\n", "unknown register")
            fails("noq.qasm", "OPENQASM 2.0;\ncreg c[1];\n", "declares no qubits")
            fails("cond.qasm", "OPENQASM 2.0;\nqreg q[1]; creg c[1];\nif (c = 1) x q[0];\n",
                  "expected '=='")
            fails("redef.qasm", "OPENQASM 2.0;\nqreg q[1];\n"
                  "gate g a { x a; }\ngate g a { x a; }\n", "already defined")
            fails("arity.qasm", "OPENQASM 2.0;\nqreg q[2];\n"
                  "gate g a { x a; }\ng q[0], q[1];\n", "expects 1 qubit")
            fails("recursive.qasm", "OPENQASM 2.0;\nqreg q[1];\n"
                  "gate g a { g a; }\ng q[0];\n", "too deeply")
            return "13 rejected"
        case("diagnostics", case_diag)

        def case_bad_opts():
            r = subprocess.run([str(CFABRIC), "--qasm-shots=0", str(EXAMPLES / "bell.qasm")],
                               capture_output=True, text=True)
            assert r.returncode != 0 and "--qasm-shots" in r.stderr, r.stderr
            r = subprocess.run([str(CFABRIC), "--qasm-seed=xyz", str(EXAMPLES / "bell.qasm")],
                               capture_output=True, text=True)
            assert r.returncode != 0 and "--qasm-seed" in r.stderr, r.stderr
            return "bad option values rejected"
        case("bad_options", case_bad_opts)

        def case_exe():
            if not shutil.which("cc"):
                return "skipped"
            exe = tmp / "ghz_exe"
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
