"""Independent Chapel reductions on one CUDA warp can reuse input loads."""
from pathlib import Path
import subprocess
import unittest

CF = Path(__file__).resolve().parents[3] / "cfabric"
SOURCE = """use CTypes;
    export proc score(q: c_ptrConst(real(32)), k: c_ptrConst(real(32)),
                      y: c_ptr(real(32)), rows: int(32), n: int(32)) {
        forall r in 0..<rows {
            const base = r*128;
            const a = + reduce [i in 0..<128] (q[i]*k[base+i]);
            const b = + reduce [j in 0..<128] (q[j+128]*k[base+j]);
            y[r] = a+b;
        }
    }
"""


class WarpSums(unittest.TestCase):
    def compile(self, source):
        result = subprocess.run([CF, "--gpu=cuda", "--gpu-auto-loop", "--lang=chapel",
                                 "-e", source], capture_output=True, text=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.count("shfl.sync.bfly"), 10)
        return result.stdout

    def test_shared_column(self):
        for source in (SOURCE, SOURCE.replace("0..<128", "0..<n")):
            ptx = self.compile(source)
            self.assertEqual(ptx.count("ld.global.u32"), 3)
            self.assertEqual(ptx.count("fma.rn.f32"), 2)

    def test_separate_loops(self):
        for source in (SOURCE.replace("j in 0..<128", "j in 0..<127"),
                       SOURCE.replace("q[j+128]", "(q[j+128] + a)"),
                       SOURCE.replace("0..<128", "0..<n").replace("n: int(32)", "n: int(64)")):
            self.assertGreater(self.compile(source).count("ld.global.u32"), 3)


if __name__ == "__main__":
    unittest.main()
