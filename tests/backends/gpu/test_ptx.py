"""Compile kernels and, when available, assemble with NVIDIA ptxas."""
from pathlib import Path
import shutil
import subprocess
import tempfile

CF = Path(__file__).resolve().parents[3] / "cfabric"
cases = {
    "index": ("""#include <stdlib.h>
        int test(int *o, short *x, long n) {
            long i = __cf_tid();
            if (i < n) o[i] = x[i] * 3;
            return 0;
        }""", ["%tid.x", "%ntid.x", "mul.wide.u32", "mad.lo.u64", "ld.global.s16", "st.global.s32"]),
    "shift": ("long f(long x, long n) { return (x >> n) ^ (x % n); }",
              ["shr.s64", "xor.b64", "rem.s64"]),
}


def test_ptx():
    with tempfile.TemporaryDirectory() as temp:
        for name, (source, expected) in cases.items():
            path = Path(temp) / (name + ".ptx")
            subprocess.run([CF, "--gpu=cuda", "-e", source, "-o", path], check=True)
            code = path.read_text()
            for instruction in expected:
                assert instruction in code, (name, instruction, code)
            if shutil.which("ptxas"):
                subprocess.run(["ptxas", "-arch=sm_80", path, "-o", path.with_suffix(".cubin")], check=True)
    print("PTX kernels passed:", len(cases), "(assembled)" if shutil.which("ptxas") else "(ptxas unavailable)")


if __name__ == "__main__":
    test_ptx()
