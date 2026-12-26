#!/usr/bin/env python3
"""IR invariants, signedness, overflow, and semantic consistency tests."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")


def run_c(code, tmp, name, extra_args=None):
    src = os.path.join(tmp, name + ".c")
    exe = os.path.join(tmp, name)
    with open(src, "w") as f:
        f.write(code)
    cmd = [CFABRIC] + (extra_args or []) + ["-o", exe, src]
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if r.returncode != 0:
        raise AssertionError(f"{name} compile failed: {r.stderr}")
    if "[cfabric IR error]" in r.stderr:
        raise AssertionError(f"{name} triggered IR error: {r.stderr}")
    ex = subprocess.run([exe], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    return ex.returncode, ex.stdout.strip(), r.stderr


def main():
    with tempfile.TemporaryDirectory() as tmp:
        # 1. Signed vs unsigned division and modulo
        rc, out, err = run_c(
            '#include <stdio.h>\n'
            'int main(void) {\n'
            '    int s = -7;\n'
            '    unsigned int u = (unsigned int)-7;\n'
            '    printf("%d %u %d %u\\n", s / 2, u / 2u, s % 2, u % 2u);\n'
            '    return 0;\n'
            '}\n',
            tmp, "div_mod", ["--netlist"]
        )
        assert rc == 0 and out == "-3 2147483644 -1 1", f"unexpected div_mod: {out}"
        print("  [PASS] signed vs unsigned div/mod")

        # 2. Signed (ASR) vs unsigned (LSR) right shift
        rc, out, _ = run_c(
            '#include <stdio.h>\n'
            'int main(void) {\n'
            '    int s = -8;\n'
            '    unsigned int u = 0xFFFFFFF8u;\n'
            '    printf("%d %u\\n", s >> 1, u >> 1);\n'
            '    return 0;\n'
            '}\n',
            tmp, "shift_sign"
        )
        assert rc == 0 and out == "-4 2147483644", f"unexpected shift_sign: {out}"
        print("  [PASS] signed vs unsigned right shift")

        # 3. Floating-point arithmetic & comparison
        rc, out, _ = run_c(
            '#include <stdio.h>\n'
            'int main(void) {\n'
            '    double a = 1.5, b = 2.25;\n'
            '    printf("%.2f %d\\n", a * b + 0.5, (a < b));\n'
            '    return 0;\n'
            '}\n',
            tmp, "fp_ops"
        )
        assert rc == 0 and out == "3.88 1", f"unexpected fp_ops: {out}"
        print("  [PASS] floating-point arithmetic and comparison")

        # 4. Unsigned wraparound
        rc, out, _ = run_c(
            '#include <stdio.h>\n'
            'int main(void) {\n'
            '    unsigned int x = 0xFFFFFFFFu;\n'
            '    printf("%u\\n", x + 1u);\n'
            '    return 0;\n'
            '}\n',
            tmp, "uwrap"
        )
        assert rc == 0 and out == "0", f"unexpected uwrap: {out}"
        print("  [PASS] unsigned wraparound")

        # A single forward guard replaces the back edge. A volatile
        # member and overflow-checked addition still run on each trip.
        source = """
            struct Point { int x; volatile int y; };
            int sum(int n, int v) {
                int s = 7;
                for (int i = 0; i < n; i++) s += v;
                return s;
            }
            unsigned mask(unsigned n, unsigned x, unsigned y) {
                unsigned s = 7;
                for (unsigned i = 0; i < n; i++) s -= x ^ y;
                return s;
            }
            unsigned long long series(unsigned long long start, unsigned long long stop) {
                unsigned long long s = 7;
                for (unsigned long long i = start; i < stop; i++) s += i;
                return s;
            }
            int observed(int n, struct Point *p) {
                int s = 7;
                for (int i = 0; i < n; i++) s += p->y;
                return s;
            }
        """
        for arch in ("arm64", "x64", "rv64"):
            cmd = [CFABRIC, "--arch=" + arch, "--emit-only", "--netlist", "-e", source]
            ir = subprocess.run(cmd, check=True, capture_output=True, text=True).stderr
            for name in ("sum", "mask", "series", "observed"):
                body = ir.split("=== IP Core: " + name + " ", 1)[1].split("=== IP Core:", 1)[0]
                assert any(op in body for op in ("MUL ", "DSP_MADD ", "DSP_MSUB ")) == (name != "observed"), body
            checked = subprocess.run(cmd[:1] + ["--overflow-checks"] + cmd[1:], check=True,
                                     capture_output=True, text=True).stderr
            body = checked.split("=== IP Core: sum ", 1)[1].split("=== IP Core:", 1)[0]
            assert "MUL " not in body and "DSP_MADD " not in body, body
        print("  [PASS] integer range sums and fallbacks")

    print("PASS: all IR invariant and semantic consistency tests passed")


if __name__ == "__main__":
    main()
