"""CUDA launch parameters can be copied by value for void output kernels."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

CF = Path(__file__).resolve().parents[3] / "cfabric"


class LaunchArguments(unittest.TestCase):
    def test_signature(self):
        src = "void f(float *out, float a, unsigned b){ out[0] = a + b; }"
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "args.ptx"
            for inline in (False, True):
                flags = ["--gpu-inline-args"] if inline else []
                subprocess.run([CF, "--gpu=cuda", *flags, "-e", src, "-o", path], check=True)
                ptx = path.read_text()
                if inline:
                    self.assertIn(".param .align 8 .b8 cf_args[24]", ptx)
                    self.assertNotIn("[%cf_args", ptx)
                    self.assertIn("ld.param.u64 %slot2, [cf_args + 16]", ptx)
                else:
                    self.assertIn(".param .u64 cf_args,", ptx)
                    self.assertIn("ld.global.u64 %slot2, [%cf_args + 16]", ptx)
                if shutil.which("ptxas"):
                    subprocess.run(["ptxas", "-arch=sm_80", path, "-o", path.with_suffix(".cubin")], check=True)

    def test_entry_after_device_function(self):
        # The last emitted device function has only one slot. The launch
        # signature must use the entry's three slots, including the last.
        source = """
            int recur(int n) { if(n<=0) return 2; return recur(n-1)+recur(n-2); }
            void f(int *out,int a,int b) { out[0]=recur(a)+b; }
        """
        ptx = subprocess.check_output([CF, "--gpu=cuda", "--gpu-inline-args",
                                       "--gpu-kernel=f", "-e", source], text=True)
        self.assertIn(".func ", ptx)
        self.assertIn(".param .align 8 .b8 cf_args[24]", ptx)
        self.assertIn("ld.param.u64 %slot2, [cf_args + 16]", ptx)

    def test_unsupported(self):
        for args in (["--gpu=cuda", "-e", "int f(int x){return x;}"],
                     ["--gpu=cuda", "-e", "void f(void){}"],
                     ["--gpu=cuda", "--gpu-run", "-e", "void f(int x){}"],
                     ["--gpu=hip", "-e", "void f(int x){}"]):
            result = subprocess.run([CF, "--gpu-inline-args", *args], capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("--gpu-inline-args", result.stderr)


if __name__ == "__main__":
    unittest.main()
