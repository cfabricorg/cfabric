#!/usr/bin/env python3
"""The --lean output target: generate a checkable Lean mirror of compiled IR.

Covers generation structure, the GENERATED/HUMAN region update protocol,
fail-closed subset rejection, and (when a working Lean is available) the
--lean-check oracle tier including a #eval differential against the JIT.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"

IMAX_C = """\
__attribute__((noinline)) static int imax(int a,int b){return a>b?a:b;}
int main(void){return imax(3,7);}
"""

LOOP_C = """\
int sumto(int n){int s=0; for(int i=1;i<=n;i++) s+=i; return s;}
int main(void){return sumto(4);}
"""

ADD_VALA = """\
int add1 (int a, int b) { return a + b; }
int main () { return add1 (2, 3); }
"""

RFL_HUMAN = """\
theorem cf_target_imax (a b : BitVec 64) : imax a b = imax a b := rfl
theorem cf_target_main_cf : main_cf = main_cf := rfl
"""


def run(args, timeout=180):
    return subprocess.run([str(CFABRIC), *args], capture_output=True,
                          text=True, timeout=timeout)


def check(cond, what):
    if not cond:
        raise AssertionError(what)


def replace_human(text, new_human):
    return re.sub(r"(-- BEGIN HUMAN cfabric:lean\n).*?(-- END HUMAN)",
                  r"\g<1>" + new_human + r"\g<2>", text, flags=re.S)


def main():
    passed = []
    with tempfile.TemporaryDirectory() as td:
        td = Path(td)
        src = td / "imax.c"
        src.write_text(IMAX_C)
        model = td / "imax.lean"

        # 1. Basic generation: markers, header, defs, stub theorems.
        r = run(["--lean", "-o", str(model), str(src)])
        check(r.returncode == 0, f"--lean imax failed: {r.stderr}")
        text = model.read_text()
        for needle in ("[unchecked]", "hash=", "-- BEGIN GENERATED cfabric:lean",
                       "def imax (a0 : BitVec 64)", "def main_cf",
                       "-- BEGIN HUMAN cfabric:lean", "theorem cf_target_imax",
                       "-- END HUMAN cfabric:lean"):
            check(needle in text, f"generated model missing {needle!r}")
        passed.append("generation structure")

        # 2. Update preserves the HUMAN region across a source change.
        model.write_text(replace_human(text, RFL_HUMAN))
        src.write_text(IMAX_C.replace("imax(3,7)", "imax(9,4)"))
        r = run(["--lean", "-o", str(model), str(src)])
        check(r.returncode == 0, f"--lean update failed: {r.stderr}")
        text2 = model.read_text()
        check(RFL_HUMAN.strip() in text2, "HUMAN region was not preserved")
        check("theorem cf_target_imax (a b : BitVec 64) : imax a b = imax a b := rfl" in text2,
              "completed HUMAN theorem lost")
        passed.append("update preserves HUMAN")

        # 3. Manual edit inside GENERATED is refused, file untouched.
        tampered = text2.replace("let w5", "let w5x", 1)
        check(tampered != text2, "tamper did not change the fixture")
        model.write_text(tampered)
        r = run(["--lean", "-o", str(model), str(src)])
        check(r.returncode != 0, "manual GENERATED edit was accepted")
        check("GENERATED region" in r.stderr, f"unexpected refusal: {r.stderr}")
        check(model.read_text() == tampered, "refused update modified the file")
        passed.append("manual GENERATED edit refused")

        # 4. Unsupported control flow fails closed and writes nothing.
        loop_src = td / "loop.c"
        loop_src.write_text(LOOP_C)
        loop_out = td / "loop.lean"
        r = run(["--lean", "-o", str(loop_out), str(loop_src)])
        check(r.returncode != 0, "loop program was accepted by --lean v1")
        check("not in the --lean v1 subset" in r.stderr,
              f"unexpected subset error: {r.stderr}")
        check(not loop_out.exists(), "unsupported program produced an output file")
        passed.append("fail-closed subset")

        # 5. Existing unmarked output is refused without --lean-force.
        plain = td / "plain.lean"
        plain.write_text("-- hand written, no regions\n")
        r = run(["--lean", "-o", str(plain), str(src)])
        check(r.returncode != 0 and "refuses to overwrite" in r.stderr,
              f"unmarked overwrite not refused: rc={r.returncode} {r.stderr}")
        check(plain.read_text() == "-- hand written, no regions\n", "unmarked file modified")
        r = run(["--lean", "--lean-force", "-o", str(plain), str(src)])
        check(r.returncode == 0, f"--lean-force failed: {r.stderr}")
        check("BEGIN GENERATED" in plain.read_text(), "--lean-force did not regenerate")
        passed.append("unmarked output protection")

        # 6. Vala straight-line function generates a model too.
        vsrc = td / "add.vala"
        vsrc.write_text(ADD_VALA)
        vout = td / "add.lean"
        r = run(["--lean", "-o", str(vout), str(vsrc)])
        check(r.returncode == 0, f"--lean Vala failed: {r.stderr}")
        check("def add1 (a0 : BitVec 64)" in vout.read_text(), "Vala model missing add1")
        passed.append("Vala generation")

        # 7. Oracle tier: --lean-check and #eval differential (skips cleanly).
        lean_bin = os.environ.get("CF_LEAN") or shutil.which("lean")
        oracle = None
        if lean_bin:
            probe = td / "probe.lean"
            probe.write_text("theorem t : 2 + 2 = 4 := by decide\n")
            pr = subprocess.run([lean_bin, str(probe)], capture_output=True,
                                text=True, timeout=120)
            if pr.returncode == 0:
                oracle = lean_bin
        if not oracle:
            print("  [SKIP] --lean-check oracle tier (no working lean; set CF_LEAN)")
        else:
            env = dict(os.environ, CF_LEAN=oracle)
            fresh_src = td / "imax_fresh.c"
            fresh_src.write_text(IMAX_C)
            stub_model = td / "stub.lean"
            r = subprocess.run([str(CFABRIC), "--lean", "--lean-check", "-o",
                                str(stub_model), str(fresh_src)],
                               capture_output=True, text=True, timeout=300, env=env)
            check(r.returncode != 0, "--lean-check accepted the sorry stub")
            check("sorryAx" in r.stderr, f"stub rejection lacks sorryAx: {r.stderr}")
            check(not stub_model.exists(), "--lean-check published a rejected model")

            r = run(["--lean", "-o", str(stub_model), str(fresh_src)])
            check(r.returncode == 0, f"regeneration for check failed: {r.stderr}")
            stub_model.write_text(replace_human(stub_model.read_text(), RFL_HUMAN))
            r = subprocess.run([str(CFABRIC), "--lean", "--lean-check", "-o",
                                str(stub_model), str(fresh_src)],
                               capture_output=True, text=True, timeout=300, env=env)
            check(r.returncode == 0, f"--lean-check rejected completed model: {r.stderr}")
            check("[checked: lean " in stub_model.read_text(),
                  "checked header missing after --lean-check")
            passed.append("--lean-check pass/fail")

            # Differential: #eval the model vs the JIT result of the source.
            eval_src = stub_model.read_text() + (
                "\n#eval imax 3 7\n#eval imax 9 4\n#eval imax (-5) 2\n#eval main_cf\n")
            eval_file = td / "eval.lean"
            eval_file.write_text(eval_src)
            er = subprocess.run([lean_bin, str(eval_file)], capture_output=True,
                                text=True, timeout=300)
            check(er.returncode == 0, f"#eval run failed: {er.stderr[-500:]}")
            values = []
            for line in (er.stdout + er.stderr).splitlines():
                m = re.fullmatch(r"0x([0-9a-fA-F]+)#64", line.strip())
                if m:
                    v = int(m.group(1), 16)
                    values.append(v - (1 << 64) if v >= (1 << 63) else v)
            check(values[-4:] == [7, 9, 2, 7],
                  f"#eval differential mismatch: {values[-4:]}")
            jit = run([str(fresh_src)])
            check(jit.returncode == 7, f"JIT main returned {jit.returncode}, expected 7")
            passed.append("#eval differential")

    for name in passed:
        print(f"  [PASS] {name}")
    print(f"test_lean_output: {len(passed)} checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
