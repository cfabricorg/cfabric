"""Cross-target code generation checks for Chapel projections."""
import os
import platform
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
PROJECT = ROOT / "examples/chapel/project.chpl"


class ProjectionCodegen(unittest.TestCase):
    @unittest.skipUnless(platform.machine() in ("arm64", "aarch64", "x86_64"), "native SIMD")
    def test_tails(self):
        with tempfile.TemporaryDirectory() as d:
            obj, exe = Path(d)/"p.o", Path(d)/"probe"
            for fmt in ("FP32", "FP16", "BF16"):
                if fmt == "FP16" and platform.machine() == "x86_64":
                    continue  # Portable x64 has no F16C guarantee.
                subprocess.run([CF, "-sweightFormat="+fmt, "-c", PROJECT, "-o", obj],
                               env=dict(os.environ, CF_SIMD_DOT_TAIL="1"), check=True)
                subprocess.run(["cc", "-O2", "-DPROJECT_TAILS", "-DPROJECT_"+fmt,
                                ROOT/"bench/chapel_project.c", obj, "-o", exe], check=True)
                subprocess.run([exe], check=True, stdout=subprocess.DEVNULL, timeout=30)

    def test_v3_half(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("CF_X64_")}
        with tempfile.TemporaryDirectory() as d:
            args = [CF, "--arch=x64", "-sweightFormat=FP16", "--netlist",
                    "-c", PROJECT, "-o", Path(d)/"half.o"]
            result = subprocess.run(args, env=dict(env, CF_X64_CPU="v3"),
                                    text=True, capture_output=True, check=True)
            self.assertIn("VF16_F32", result.stderr)
            disabled = subprocess.run(args, env=dict(env, CF_X64_CPU="v3", CF_X64_NO_AVX="1"),
                                      text=True, capture_output=True)
            self.assertNotEqual(disabled.returncode, 0)
            self.assertIn("FP16 conversion requires", disabled.stderr)

    def test_explicit_v3(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("CF_X64_")}
        with tempfile.TemporaryDirectory() as d:
            for cpu, disable, features in (("baseline", False, "0x0"),
                                           ("v3", False, "0xf"), ("v3", True, "0x6")):
                options = dict(env, CF_X64_CPU=cpu, CF_X64_VEC8="1", CF_X64_DEBUG="1")
                if disable:
                    options.update(CF_X64_NO_AVX="1", CF_X64_NO_FMA="1")
                result = subprocess.run([CF, "--arch=x64", "-c", PROJECT, "-o", Path(d)/"p.o"],
                                        env=options, text=True, capture_output=True, check=True)
                self.assertIn("features=" + features + " ", result.stderr)


if __name__ == "__main__":
    unittest.main()
