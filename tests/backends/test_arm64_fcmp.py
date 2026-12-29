"""ARM64 selects may consume the flags from a single-use FP comparison."""
from pathlib import Path
import platform
import re
import subprocess
import tempfile

CF = Path(__file__).resolve().parents[2] / "cfabric"

SOURCE = """
float pick(float x, float y) { return x > y ? x : y; }
double positive(double x, double y) { return 0.0 < x ? x : y; }
long which(double x, double y, long a, long b) { return x <= y ? a : b; }
int both(double x, double y, int *out) {
    int c = x < y;
    *out = c ? 7 : 5;
    return c;
}
"""

CHECK = """
#include <math.h>
#include <string.h>
extern float pick(float, float);
extern double positive(double, double);
extern long which(double, double, long, long);
extern int both(double, double, int *);
int main(void) {
    const float values[] = {-INFINITY, -1, -0.0f, 0.0f, 1, INFINITY, NAN};
    for (int i=0; i<7; i++) for (int j=0; j<7; j++) {
        float x=values[i], y=values[j];
        float f=pick(x,y), g=x>y ? x : y;
        double d=positive(x,y), e=0<x ? x : y;
        if (memcmp(&f,&g,sizeof f) || memcmp(&d,&e,sizeof d)) return 1;
        if (which(x,y,13,21) != (x<=y ? 13 : 21)) return 2;
        int out;
        if (both(x,y,&out) != (x<y) || out != (x<y ? 7 : 5)) return 3;
    }
    return 0;
}
"""


def test_arm64_fcmp():
    with tempfile.TemporaryDirectory() as d:
        obj = Path(d) / "select.o"
        r = subprocess.run([CF, "--arch=arm64", "--disasm", "-c", "-o", obj, "-e", SOURCE],
                           text=True, capture_output=True, check=True)
        words = [int(x, 16) for x in re.findall(r": ([0-9a-f]{8})$", r.stderr, re.M)]
        # FCSEL GT (FP32 and swapped FP64 zero), CSEL LS (unordered is false).
        for opcode in (0x1e20cc00, 0x1e60cc00, 0x9a809000):
            assert any(w & 0xffe0fc00 == opcode for w in words), r.stderr
        if platform.machine() in ("arm64", "aarch64"):
            exe = obj.with_suffix("")
            harness = obj.with_suffix(".c")
            harness.write_text(CHECK)
            subprocess.run(["cc", harness, obj, "-o", exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    test_arm64_fcmp()
