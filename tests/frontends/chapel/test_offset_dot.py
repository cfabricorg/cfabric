"""Chapel reductions and scaled updates over slices of one allocation."""
from pathlib import Path
import platform
import subprocess
import tempfile
import unittest

CF = Path(__file__).resolve().parents[3] / "cfabric"


class FixedOffsets(unittest.TestCase):
    def test_scaled_update(self):
        chapel = """use CTypes;
            export proc update(y: c_ptr(real(BITS)), x: c_ptrConst(real(BITS)),
                               a: real(BITS), b: real(BITS), off: int, n: int(32)) {
                foreach i in 0..<n do y[off+i] = b*y[off+i] + a*x[i];
            }"""
        c = """void update(T *y, const T *x, T a, T b, long long off, int n) {
            for (long long i=0; i<n; i++) y[off+i] = b*y[off+i] + a*x[i];
        }"""
        check = """
            extern void update(T *, const T *, T, T, long long, int);
            int main(void) {
                T y[80], ref[80];
                for (int n=0; n<=65; n++) for (int off=0; off<12; off++) {
                    for (int j=0; j<80; j++) ref[j]=y[j]=j%13-6;
                    update(y,y,1,0.5,off,n);
                    for (int i=0; i<n; i++) ref[off+i]=0.5*ref[off+i]+ref[i];
                    for (int i=0; i<80; i++) if (y[i]!=ref[i]) return 1;
                }
                return 0;
            }
        """
        with tempfile.TemporaryDirectory() as d:
            obj = Path(d) / "update.o"
            harness = obj.with_suffix(".c")
            for bits, ty in (("32", "float"), ("64", "double")):
                for lang, src in (("chapel", chapel.replace("BITS", bits)), ("c", c.replace("T", ty))):
                    for mode in ("vector", "scalar", "different row"):
                        code = src.replace("b*y[off+i]", "b*y[i]") if mode == "different row" else src
                        flags = ["--no-simd"] if mode == "scalar" else []
                        result = subprocess.run([CF, *flags, "--lang="+lang, "--netlist",
                                                 "-c", "-o", obj, "-e", code],
                                                text=True, capture_output=True, timeout=20)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        if platform.machine() in ("aarch64", "arm64", "x86_64", "AMD64"):
                            self.assertEqual("VADD" in result.stderr, mode == "vector")
                        if platform.system() == "Linux":
                            expected = check.replace("0.5*ref[off+i]", "0.5*ref[i]") if mode == "different row" else check
                            harness.write_text(expected.replace("T", ty))
                            binary = obj.with_suffix("")
                            subprocess.run([CF, "--link", "-o", binary, harness, obj], check=True, timeout=20)
                            subprocess.run([binary], check=True, timeout=10)

    def test_slices(self):
        src = """use CTypes;
            export proc slices(x: c_ptrConst(real(32)), y: c_ptr(real(32)), n: int(32)) {
                y[0] = + reduce [i in 0..<n] (x[128+i] * x[i+256]);
                y[1] = + reduce [i in 0..<n] (x[i+128] * x[128+i]);
                y[2] = + reduce [i in 0..<n] (x[i] * x[i+128]);
            }"""
        with tempfile.TemporaryDirectory() as d:
            obj = Path(d) / "slices.o"
            harness = obj.with_suffix(".c")
            harness.write_text("""
                extern void slices(const float *, float *, int);
                int main(void) {
                    float x[385], y[3];
                    for (int i=0; i<385; i++) x[i] = i%17-8;
                    for (int n=0; n<=128; n++) {
                        slices(x+1,y,n);
                        int a=0,b=0,c=0;
                        for (int i=1; i<=n; i++) {
                            a+=(int)x[128+i]*(int)x[i+256];
                            b+=(int)x[128+i]*(int)x[i+128];
                            c+=(int)x[i]*(int)x[i+128];
                        }
                        if (y[0]!=a || y[1]!=b || y[2]!=c) return 1;
                    }
                    return 0;
                }
            """)
            for flags in ([], ["--no-simd"], ["--overflow-checks"]):
                result = subprocess.run([CF, *flags, "--lang=chapel", "--netlist",
                                         "-c", "-o", obj, "-e", src],
                                        text=True, capture_output=True, timeout=20)
                self.assertEqual(result.returncode, 0, result.stderr)
                if platform.machine() in ("aarch64", "arm64", "x86_64", "AMD64"):
                    self.assertEqual("VFMA" in result.stderr, not flags)
                if platform.system() == "Linux":
                    binary = obj.with_suffix("")
                    subprocess.run([CF, "--link", "-o", binary, harness, obj], check=True, timeout=20)
                    subprocess.run([binary], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
