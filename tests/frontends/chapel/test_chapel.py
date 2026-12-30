"""Run standard Chapel source through CFabric's dedicated frontend."""
from pathlib import Path
import importlib.util
import json
import platform
import re
import shutil
import sys
import subprocess
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
EXAMPLES = ROOT / "examples/chapel"
REFERENCE = Path(__file__).parent / "reference"


def run(*args):
    return subprocess.run([CF, *args], text=True, capture_output=True, timeout=20)


class Chapel(unittest.TestCase):
    def check(self, source, expected, *flags):
        result = run(*flags, "--lang=chapel", "-e", source)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), expected)
        return result

    def reject(self, source, message):
        result = run("--lang=chpl", "-e", source)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("chapel: column", result.stderr)
        self.assertIn(message, result.stderr)

    def test_examples(self):
        src = ROOT / "examples/chapel/sum_sq.chpl"
        for flags in ([], ["--lang=chpl"], ["--lang=microchapel"]):
            result = run(*flags, src)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.strip(), "385")

    def test_config_params(self):
        src = """
            param base = 4;
            config param width = base * 2;
            config param debug: bool = false;
            config param scale = 1.25;
            param count = width * 3;
            proc main() {
                writeln(count); writeln(debug); writeln(scale);
                { param count = 2; writeln(count); }
            }"""
        self.check(src, "24\nfalse\n1.25\n2")
        self.check(src, "15\ntrue\n-0.5\n2", "-swidth=base+1", "-sdebug", "-s", "scale=-0.5")
        self.check("param n = 9007199254740993; writeln(n > 9007199254740992);", "true")
        self.check("config param n: int(32) = 2; writeln(n);", "-3", "-sn=-3")
        for flags, msg in [
            (["-sbase=1"], "unknown config"), (["-swidth=1", "-swidth=2"], "duplicate"),
            (["-sdebug=2"], "incompatible"), (["-swidth=3; writeln(0)"], "invalid setting"),
            (["-swidth=1/0"], "division by zero"), (["-swidth=9223372036854775807"], "overflow"),
        ]:
            result = run(*flags, "--lang=chapel", "-e", src)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(msg, result.stderr)
        self.reject("proc main() { config param a = 0; }", "config")
        self.reject("param n = 3; n = 4;", "cannot modify")

    def test_param_specializations(self):
        src = """
            config param width = 3;
            proc times(x: int, param n: int): int {
                if n == 4 then return x + x + x + x;
                else return x * n;
            }
            writeln(times(8, width));
            writeln(times(7, 4));
            writeln(times(2, 1+2));
        """
        result = self.check(src, "24\n28\n6", "--netlist")
        cores = re.findall(r"=== IP Core: ch_proc.*?(?==== IP Core:|\Z)", result.stderr, re.S)
        self.assertEqual(len(cores), 2)
        for core in cores:
            self.assertNotIn("slot=1", core)
        self.check(src, "40\n28\n6", "-swidth=5")
        result = self.check("""
            proc plus(x: int, param n: int = 1+2) { return x+n; }
            writeln(plus(1)); writeln(plus(2, 3)); writeln(plus(3, 3:int(32)));
            writeln(plus(4, 4)); writeln(plus(5));
        """, "4\n5\n6\n8\n8", "--netlist")
        self.assertEqual(result.stderr.count("=== IP Core: ch_proc"), 2)
        self.check("""
            proc width() param { return 16; }
            proc twice(param n: int) param { return n * 2; }
            proc copy(param bits, x: int(bits)): int(bits) { return x; }
            proc offset(x: int, param n: int = twice(width())) { return x+n; }
            param size = twice(width());
            writeln(copy(size, 9)); writeln(copy(64, 10));
            writeln(offset(8)); writeln(offset(8, 3));
        """, "9\n10\n40\n11")

    def test_generic_arguments(self):
        self.check("""
            proc scale(type T, x: T, param k) { return (k:T) * x; }
            proc doubleIt(x) { return x + x; }
            proc recur(param n, x: int) {
                if n == 0 then return x;
                else return recur(n-1, doubleIt(x));
            }
            writeln(scale(int, 4, 3));
            writeln(scale(real(32), 0.25:real(32), 7));
            writeln(doubleIt(0.75)); writeln(doubleIt(9));
            writeln(recur(4, 5));
        """, "12\n1.75\n1.5\n18\n80")
        self.check("""
            proc setValue(ref a: [?D] int, param k, x: int) { a[k] = x; }
            var a: [0..<3] int;
            setValue(a, 2, 7); setValue(a, 0, 3); writeln(+ reduce a);
        """, "10")
        for code, message in [
            ("proc f(param n) { return n; } var x = 1; writeln(f(x));", "compile-time value"),
            ("proc f(param n: bool) { return n; } writeln(f(1));", "incompatible"),
            ("proc f(param n) { return n; } writeln(f());", "compile-time value"),
            ("proc f(param n) { return f(n); } writeln(f(1));", "recursive specialization"),
            ("export proc f(param n: int) { return n; }", "concrete entry"),
            ("proc f(x: int) param { return x; }", "compile-time arguments"),
            ("proc f(type T, x:T) {return x;} writeln(f(int, 0.5));", "narrowing"),
            ("proc f(param n, x:int) {return x;} writeln(f(3, 1 2));", "unexpected token"),
        ]:
            self.reject(code, message)

    def test_generic_module_and_reduction(self):
        with tempfile.TemporaryDirectory() as d:
            config = Path(d) / "Scale.chpl"
            config.write_text("""module Scale {
                param k = 3;
                inline proc multiply(param enabled, x) {
                    if enabled then return x*k;
                    else return x;
                }
            }""")
            self.check("""
                use Scale only multiply;
                proc main() {
                    const k = 77;
                    writeln(+ reduce [i in 0..<4] multiply(true, i));
                    writeln(multiply(false, k));
                }
            """, "18\n77", "-M", d)
        src = """use CTypes;
            extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);
            inline proc read(type T, param packed: bool, v: T): real(32) {
                if packed then return __builtin_cfabric_bf16(v); else return v;
            }
            export proc dot(x: c_ptrConst(real(32)), w: c_ptrConst(uint(16)),
                            y: c_ptr(real(32)), n: int(32)) {
                forall r in 0..<n {
                    y[r] = + reduce [i in 0..<32]
                        (read(real(32), false, x[i]) * read(uint(16), true, w[r*32+i]));
                }
            }
        """
        for target, marker in [("metal", "// cf_arg in w bf16"), ("cuda", "shfl.sync.bfly")]:
            result = run("--gpu=" + target, "--gpu-auto-loop", "--lang=chapel", "-e", src)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(marker, result.stdout)

    def test_for_param(self):
        src = """
            config param width = 4;
            proc step(param i: int, x: int) {
                if i == 0 then return x;
                else return (i+1)*x;
            }
            proc sum(param n, x: int) {
                var total = 0;
                for param i in 0..<n {
                    const value = step(i, x);
                    total += value;
                }
                return total;
            }
            writeln(sum(width, 3));
            writeln(sum(0, 3));
        """
        result = self.check(src, "30\n0", "--netlist")
        self.assertNotIn("BRANCH", result.stderr)
        self.check(src, "45\n0", "-swidth=5")
        self.check("""
            param j = 100;
            for param j in 1..3 {
                var a: [0..<3] int;
                for param k in 0..<3 {
                    param idx = k;
                    if j == k+1 then a[idx] = j*10+k;
                }
                writeln(+ reduce a);
            }
            writeln(j);
            for param x in 3..<3 do writeln(undefined);
            for param x in 3..2 do writeln(undefined);
        """, "10\n21\n32\n100")
        self.check("""
            param step = 2;
            for param j in -2..2 by step do writeln(j);
            for param j in 0..<8 by -step do writeln(j);
            for param j in 9223372036854775806..9223372036854775807 do writeln(j);
            param low = -9223372036854775807 - 1;
            for param j in low..low+1 by -1 do writeln(j);
            for param j in low..0 by low do writeln(j);
        """, "-2\n0\n2\n7\n5\n3\n1\n9223372036854775806\n9223372036854775807"
             "\n-9223372036854775807\n-9223372036854775808\n0\n-9223372036854775808")

    def test_for_param_diagnostics(self):
        for code, message in [
            ("var n = 4; for param i in 0..<n do writeln(i);", "integer parameter"),
            ("for param i in 1.5..3 do writeln(i);", "integer parameter"),
            ("for param i in 0..1 by 0 do writeln(i);", "stride cannot be zero"),
            ("for param i in 1..1 { i = 3; }", "cannot modify"),
            ("for param i in 1..2 {} writeln(i);", "unknown"),
            ("forall param i in 1..2 {}", "serial for param"),
            ("for param i in -1..9223372036854775807 {}", "expansion limit"),
            ("for param i in 0..<5 do for param j in 1..4096 {}", "expansion limit"),
        ]:
            self.reject(code, message)

    def test_param_branches(self):
        src = """
            config param width = 8;
            proc value(): int {
                if width > 8 then return 42;
                else if width == 8 {
                    param enabled = true;
                    if enabled then return 23;
                } else return -1;
            }
            if false { var bad = missing(); }
            if width == 8 then writeln(0);
            writeln(value());
            writeln(if width < 16 then 1 else if width == 16 then 2 else 3);
            if true { var a: [0..<3] int; writeln(a.size); }
        """
        self.check(src, "0\n23\n1\n3")
        self.check(src, "42\n2\n3", "-swidth=16")
        self.check(src, "-1\n1\n3", "-swidth=4")
        self.check("param a = false; if a && 1/0 == 0 then writeln(1); writeln(2);", "2")
        self.check("var b = true; if b then writeln(42); else writeln(0);", "42")
        self.reject("if true then writeln(bad);", "unknown")
        self.reject("if false { writeln(1);", "inactive branch")
        self.reject("if true { const k = 3; } writeln(k);", "unknown")

    def test_gfx1030_object(self):
        import struct
        flags = ["--gpu=gfx1030", "--gpu-auto-loop"]
        src = EXAMPLES / "project_batch.chpl"
        with tempfile.TemporaryDirectory() as d:
            obj = Path(d)/"batch.hsaco"
            result = run(*flags, src, "-o", obj)
            self.assertEqual(result.returncode, 0, result.stderr)
            data = obj.read_bytes()
            self.assertEqual(data[:9], b"\x7fELF\x02\x01\x01\x40\x02")
            self.assertEqual(struct.unpack_from("<HH", data, 16), (3, 224))
            self.assertEqual(struct.unpack_from("<I", data, 48)[0], 0x36)
            self.assertIn(b"amdhsa.kernels", data)
            self.assertIn(b"cf_k_0.kd", data)
            sh = struct.unpack_from("<Q", data, 40)[0]
            desc = struct.unpack_from("<Q", data, sh+2*64+24)[0]
            text, size = struct.unpack_from("<QQ", data, sh+3*64+24)
            self.assertEqual(struct.unpack_from("<I", data, desc+8)[0], 192)
            self.assertEqual(desc+struct.unpack_from("<q", data, desc+16)[0], text)
            self.assertEqual(data[text+size-4:text+size], bytes.fromhex("000081bf"))
            code = data[text:text+size]
            self.assertEqual(data[448:456], b"CFQLUT01")
            # One cross-row exchange per accumulator for tiles 1..4.
            self.assertEqual(code.count(bytes.fromhex("0000ccda")), 10 + 2*4)  # plus codebook reads
            for mask in (8, 4, 2, 1):
                self.assertEqual(code.count(struct.pack("<I", 0xff016004 | mask << 8)), 4)
            for step, machine in enumerate((0x36, 0x37, 0x38, 0x39, 0x3e, 0x3d, 0x45)):
                target = f"gfx103{step}"
                result = run("--gpu="+target, "--gpu-auto-loop", src, "-o", obj)
                self.assertEqual(result.returncode, 0, result.stderr)
                variant = obj.read_bytes()
                self.assertIn(b"amdgcn-amd-amdhsa--"+target.encode(), variant)
                self.assertEqual(struct.unpack_from("<I", variant, 48)[0], machine)
                self.assertEqual(variant[text:text+size], code)
            for opt in ("-sweightFormat=FP32", "--gpu-run"):
                self.assertNotEqual(run(*flags, opt, src, "-o", obj).returncode, 0)

    def test_hip_matrix(self):
        opts = ["--gpu=hip", "--gpu-auto-loop"]
        for fmt in ("BF16", "FP32"):
            result = run(*opts, "-sweightFormat=" + fmt, EXAMPLES / "project_batch.chpl")
            self.assertEqual(result.returncode, 0, result.stderr)
            src = result.stdout
            self.assertIn('extern "C" __global__ void cf_k_0', src)
            self.assertIn("#pragma unroll 4\nfor (long long k", src)
            self.assertIn("__shfl_down(acc[j], d, 32)", src)
            self.assertIn("(blockDim.x & 31) ? 1 : 32", src)
            self.assertIn("t+j < batch", src)
            self.assertEqual("__uint_as_float" in src, fmt == "BF16")
            self.assertNotIn("switch (pc)", src)

    def test_hip_wmma(self):
        opts = ["--gpu=hip", "--gpu-auto-loop", "--gpu-wmma"]
        for fmt, name in (("FP16", "f16"), ("BF16", "bf16")):
            result = run(*opts, "-sinputFormat="+fmt, "-sweightFormat="+fmt, EXAMPLES/"project_batch.chpl")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f"__builtin_amdgcn_wmma_f32_16x16x16_{name}_w32", result.stdout)
            self.assertIn("token+parity+2*j", result.stdout)
            self.assertIn("!((rows|batch|cols)&15)", result.stdout)
            self.assertIn("__shfl_down", result.stdout)
        for flags in ([], ["-sinputFormat=FP16"], ["--gpu-schedule=auto"]):
            result = run(*opts, *flags, EXAMPLES/"project_batch.chpl")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("--gpu-wmma", result.stderr)

    def test_hip_tiles(self):
        opts = ["--gpu=hip", "--gpu-auto-loop"]
        for n in (4, 8, 16):
            src = run(*opts, f"--gpu-row-lanes={n}", "-sweightFormat=FP16",
                      EXAMPLES/"project_batch.chpl")
            self.assertEqual(src.returncode, 0, src.stderr)
            self.assertIn(f"__shfl_down(acc[j], d, {n})", src.stdout)
            self.assertIn("__builtin_bit_cast(_Float16", src.stdout)
        for tile in (1, 2, 4, 8):
            src = run(*opts, "--gpu-schedule=auto", f"--gpu-token-tile={tile}",
                      "-sactivation=RELU", EXAMPLES/"project_residual.chpl")
            self.assertEqual(src.returncode, 0, src.stderr)
            self.assertIn(f"float acc[{tile}]", src.stdout)
            self.assertEqual(src.stdout.count("__shfl_down"), 3)
            self.assertIn("ch_max", src.stdout)
        # Execute the generated single-thread path as ordinary C++.
        src = run(*opts, "--gpu-schedule=thread", "--gpu-token-tile=2",
                  "-sweightFormat=FP32", "-sactivation=RELU", EXAMPLES/"project_stages.chpl")
        self.assertEqual(src.returncode, 0, src.stderr)
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d)/"hip"
            probe = """
                #define __device__
                #define __global__
                struct Dim { unsigned x; } blockIdx{}, threadIdx{}, blockDim{1}, gridDim{1};
            """ + src.stdout + """
                int main() {
                    float x[]={1,2,-1,-2,3,4}, w[]={1,1,1,-1}, scale[]={2,3,1};
                    float skip[]={1,2,3,4,5,6}, out[6]={};
                    unsigned long long args[]={(unsigned long long)x,(unsigned long long)w,
                        (unsigned long long)scale,(unsigned long long)skip,(unsigned long long)out,2,2,3};
                    cf_chapel_grid(args);
                    float expected[]={7,2,3,7,12,6};
                    for(int i=0;i<6;i++) if(out[i]!=expected[i]) return 1;
                }
            """
            subprocess.run(["c++", "-std=c++14", "-x", "c++", "-", "-o", exe],
                           input=probe, text=True, check=True)
            subprocess.run([exe], check=True, timeout=5)

    def test_param_gpu(self):
        src = """use CTypes;
            config param add = false;
            export proc f(x: c_ptrConst(real(32)), y: c_ptr(real(32)), n: int(32)) {
                forall i in 0..<n {
                    param yes = add;
                    if yes then y[i] = x[i] + x[i]; else y[i] = x[i];
                }
            }"""
        for backend in ("cuda", "metal"):
            opts = ["--gpu=" + backend, "--gpu-auto-loop", "--lang=chapel"]
            for flag, body in [("true", "y[i] = x[i] + x[i];"), ("false", "y[i] = x[i];")]:
                result = run(*opts, "-sadd=" + flag, "-e", src)
                direct = run(*opts, "-e", src.replace("if yes then y[i] = x[i] + x[i]; else y[i] = x[i];", body))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(direct.returncode, 0, direct.stderr)
                self.assertEqual(result.stdout, direct.stdout)

    def test_config_types(self):
        src = """
            config param bits = 32;
            config type Element = int(bits);
            type T = Element;
            proc half(x: T): T { return x / (2:T); }
            proc main() {
                { type T = bool; var flag: T = true; writeln(flag); }
                writeln(half(5:T));
            }"""
        self.check(src, "true\n2")
        self.check(src, "true\n2.5", "-sElement=real(bits)")
        self.check(src, "true\n2.5", "-sbits=64", "-sElement=if bits == 64 then real else int")
        self.reject("type T = real(16);", "unsupported type")
        self.reject("type T = uint(16); var x: T;", "packed storage")
        self.reject("type T = int; writeln(T);", "used as a value")
        self.reject("var bits = 32; var x: real(bits);", "integer param")
        self.reject("type T = int; type T = real;", "duplicate")
        self.reject("type T = int; use CTypes; export proc f(y: c_ptr(uint(16))) {}", "packed storage")
        result = run("--lang=chapel", "-sElement=int; writeln(3)", "-e", src)
        self.assertIn("invalid type setting", result.stderr)

    def test_conditional_weight_type(self):
        src = """
            use CTypes;
            config param packed = false;
            type Weight = if packed then uint(16) else real(32);
            extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);
            export proc convert(w: c_ptrConst(Weight), y: c_ptr(real(32)), n: int(32)) {
                forall i in 0..<n {
                    y[i] = if packed then __builtin_cfabric_bf16(w[i]) else w[i];
                }
            }"""
        for packed, dtype in [("false", "f32"), ("true", "bf16")]:
            result = run("--gpu=metal", "--gpu-auto-loop", "-spacked=" + packed, "--lang=chapel", "-e", src)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("// cf_arg in w " + dtype, result.stdout)

    def test_config_modules(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            first, second = root / "small", root / "large"
            first.mkdir()
            second.mkdir()
            (first / "Sizes.chpl").write_text("config param width = 8;")
            (second / "Sizes.chpl").write_text("module Sizes { config param width = 32; }")
            config = root / "KernelConfig.chpl"
            config.write_text("""module KernelConfig {
                use Sizes;
                param n = width * 2;
                config type Element = int(32);
            }""")
            src = root / "kernel.chpl"
            src.write_text("""module Kernel {
                use KernelConfig only Element, n;
                use KernelConfig;
                proc main() { writeln((n:Element) / (3:Element)); }
            }""")
            for flags, value in [(["-M", first, "-M", second], "5"),
                                 (["-M" + str(second), "-M", first], "21"),
                                 (["-M", first, "-sSizes.width=6"], "4"),
                                 (["-M", first, "-swidth=3", "-sElement=real(32)"], "2")]:
                result = run(*flags, src)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.strip(), value)
            (root / "Sizes.chpl").write_text("config param width = 9;")
            result = run("-M", first, src)
            self.assertEqual(result.stdout.strip(), "6", result.stderr)
            result = run("--safe", "-M", first, "-c", "-o", root / "kernel.o", src)
            self.assertEqual(result.returncode, 0, result.stderr)
            for code, error in [("use Missing;", "cannot find module"),
                                ("use KernelConfig; writeln(width);", "unknown"),
                                ("use KernelConfig only width;", "has no"),
                                ("param n = 2; use KernelConfig;", "conflicting import")]:
                src.write_text(code)
                self.assertIn(error, run(src).stderr)
            src.write_text("use KernelConfig;")
            for code, error in [("use KernelConfig;", "cyclic use"),
                                ("module Wrong {}", "expected 'KernelConfig'"),
                                ("param n = bad;", "unknown")]:
                config.write_text(code)
                result = run(src)
                self.assertIn(str(config), result.stderr)
                self.assertIn(error, result.stderr)
            cfile = root / "plain.c"
            cfile.write_text("int main(void) { return 0; }")
            result = run("-M", cfile)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("plain.c", result.stdout)

    def test_inline_helpers(self):
        self.check("""
            inline proc square(x: int) do return x*x;
            inline proc shifted(x: int, y: int) { return square(y + x) - x; }
            inline proc half(x: real) { return x/2; }
            proc main() {
                const x = 2;
                writeln(shifted(x, 3));
                writeln(half(5));
                writeln(+ reduce [i in 0..<4] square(i));
            }
        """, "23\n2.5\n14")
        self.reject("inline proc bad(x:int) { writeln(x); return x; }", "single return")
        self.reject("inline proc bad(x:int) { return bad(x); }", "recursive")
        self.reject("use CTypes; inline proc bad(w:c_ptr(int)) { return w[0]; }", "read-only")
        self.reject("""proc f() { return 1; }
                       inline proc twice(x:int) { return x+x; }
                       writeln(twice(f()));""", "cannot contain calls")

    def test_inline_weight_load(self):
        with tempfile.TemporaryDirectory() as d:
            config = Path(d) / "Convert.chpl"
            config.write_text("""module Convert {
                use CTypes;
                config param half = false;
                type Weight = uint(16);
                extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);
                extern proc __builtin_cfabric_fp16(bits: uint(16)): real(32);
                inline proc decode(bits: Weight): real(32) {
                    if half then return __builtin_cfabric_fp16(bits);
                    else return __builtin_cfabric_bf16(bits);
                }
                inline proc readAt(w: c_ptrConst(Weight), i: int) {
                    return decode(w[i]);
                }
            }""")
            source = """use CTypes;
                use Convert only Weight, readAt;
                export proc project(x: c_ptrConst(real(32)), w: c_ptrConst(Weight),
                                    y: c_ptr(real(32)), rows: int(32), cols: int(32)) {
                    forall row in 0..<rows {
                        const base = row * cols;
                        y[row] = + reduce [i in 0..<cols] (x[i] * readAt(w, base + i));
                    }
                }"""
            for flag, dtype, op in [("false", "bf16", "shl.b32"), ("true", "f16", "cvt.f32.f16")]:
                opts = ["--gpu-auto-loop", "-M", d, "-shalf=" + flag, "--lang=chapel", "-e", source]
                metal = run("--gpu=metal", *opts)
                self.assertEqual(metal.returncode, 0, metal.stderr)
                self.assertIn("// cf_arg in w " + dtype, metal.stdout)
                self.assertIn("// cf_row_tile 4 cols", metal.stdout)
                ptx = run("--gpu=cuda", *opts)
                self.assertEqual(ptx.returncode, 0, ptx.stderr)
                self.assertIn(op, ptx.stdout)
                self.assertIn("shfl.sync.bfly", ptx.stdout)
            bad = source.replace("use Convert only Weight, readAt;", "use Convert;").replace(
                "x[i] *", "__builtin_cfabric_fp16(w[i]) *")
            result = run("-M", d, "--lang=chapel", "-e", bad)
            self.assertIn("conflicting packed formats", result.stderr)

    def test_scalars(self):
        self.check("""
            proc square(x: int): int { return x * x; }
            var sum: int;
            /* nested /* comment */ */ for i in 0..<11 do sum += square(i);
            for i in 5..<5 do sum += 1;
            { const sum = 2; writeln(sum); }
            writeln(sum); // trailing comment
        """, "2\n385")
        self.check("forall i in 1..4 do writeln(i*i);", "1\n4\n9\n16")
        self.check("var n = 3; while n > 0 do n -= 1; writeln(n == 0);", "true")
        self.check("""proc magnitude(x: real(32)): real(32) {
                         if x > 0 then return x; else return -x;
                      }
                      writeln(magnitude(-2.5:real(32)));""", "2.5")

    def test_diagnostics(self):
        self.reject("const x = 1;\nx = 2;", "cannot modify")
        self.reject("var a = 0; var a = 1;", "duplicate")
        self.reject("var x = 1; printf(x);", "unknown or unsupported")
        self.reject("for i in 1..3 { } writeln(i);", "unknown")
        self.reject("/* comment", "unterminated")
        self.reject("var x: int = 1.5;", "narrowing")
        self.reject("var x = " + "(" * 200 + "1" + ")" * 200 + ";", "nesting limit")

    def test_rectangular_views(self):
        self.check("""
            proc sum(const ref x: [?D] int) { return + reduce x; }
            proc bump(ref x: [?D] int) { forall i in D do x[i] += 2; }
            const D = {-1..1, 4..7};
            var w: [D] int;
            forall (i,j) in D do w[i,j]=10*i+j;
            ref row = w[1, ..];
            ref col = w[.., 5];
            const ref tile = w[0..1, 5..<7];
            writeln(row.size); writeln(sum(row)); writeln(sum(col));
            writeln(sum(w[0, 5..6])); bump(col);
            writeln(w[1,5]); writeln(+ reduce tile);
            ref sub = row[5..6]; sub[5] = 33; writeln(tile[1,5]);
            writeln(sum(col[0..<0]));
        """, "4\n62\n15\n11\n17\n46\n33\n0")
        self.check("""
            var x: [1..5] int;
            for i in 1..5 do x[i]=i;
            x[2..5] = x[1..4]; writeln(+ reduce x);
            var w: [0..<3,0..<4] int; w=2;
            var y: [0..<3] int;
            forall row in 0..<3 do y[row] = + reduce (w[row,..] * x[1..4]);
            writeln(+ reduce y);
        """, "11\n42")
        self.reject("var a: [1..4] int; const ref b = a[..]; b[1]=0;", "cannot modify")
        for code, msg in (("ref b = a[1..5];", "out of bounds"),
                          ("a[1..2] = a[1..3];", "shape mismatch")):
            result = run("--lang=chapel", "-e", "var a: [1..4] int; " + code)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(msg, result.stdout)

    def test_where_overloads(self):
        self.check("""
            proc choose(x, param n: int) where n <= 4 && x.type == int do return x+1;
            proc choose(x, param n: int) where n > 4 do return x+2;
            proc choose(x, param n: int) do return 0;
            proc bits(type T) param where T == real(32) do return 32;
            proc bits(type T) param where T != real(32) do return 64;
            writeln(choose(2, 4)); writeln(choose(3, 5));
            writeln(choose(1.0, 4)); writeln(choose(6, 4));
            writeln(bits(real(32))); writeln(bits(int));
        """, "3\n5\n0\n7\n32\n64")
        self.check("""
            proc dot(const ref x: [?D] int, const ref w: [D] int, param width: int)
                where width <= 4 {
                var sum: int;
                for param i in 0..<width do sum += x[i] * w[i];
                return sum;
            }
            proc dot(const ref x: [?D] int, const ref w: [D] int, param width: int)
                where width > 4 do return + reduce (x*w);
            var a: [0..<6] int;
            var b: [0..<2,0..<6] int;
            a=2; b=4;
            writeln(dot(a[0..<4], b[0,0..<4],4));
            writeln(dot(a,b[1,..],6));
        """, "32\n48")
        self.reject("proc f(param n) where n>0 do return n; writeln(f(0));", "no matching where")
        self.reject("proc f(x) where x>0 do return x; writeln(f(1));", "param condition")
        self.reject("""proc f(param n) where n>0 do return 1;
                       proc f(param n) where n<3 do return 2; writeln(f(1));""", "ambiguous where")

    def test_zip_iteration(self):
        self.check("""
            const D = {2..5};
            var x: [D] int;
            var w: [0..<4, 1..3] int;
            forall (i,j) in w.domain do w[i,j] = i+j;
            foreach (a,i) in zip(x,D) do a = i;
            forall (a,b,y) in zip(x, w[..,1], w[..,3]) do y = a*b;
            writeln(+ reduce w[..,3]);
            ref last = w[3,..];
            for v in last do v += 2;
            writeln(w[3,3]);
            forall (i,j) in {0..<4,1..3} do w[i,j]=0;
            writeln(+ reduce w);
        """, "40\n22\n0")
        self.reject("var a: [0..<2] int; const ref b=a[..]; for x in b do x=1;", "cannot modify")
        result = run("--lang=chapel", "-e",
                     "var x:[0..<2] int; var y:[0..<3] int; forall (a,b) in zip(x,y) do a=b;")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("shape mismatch", result.stdout)

    def test_numeric_reductions(self):
        self.check("""
            const D = {-3..0};
            var x: [D] int;
            x[-3]=4; x[-2]=-1; x[-1]=4; x[0]=2;
            writeln(min reduce x); writeln(max reduce x[-2..0]); writeln(* reduce x);
            writeln(max reduce [i in 0..<4] x[i-3]*2);
            const (high, first) = maxloc reduce zip(x,D);
            var (low, last) = minloc reduce zip(x, x.domain);
            writeln(high); writeln(first); writeln(low); writeln(last);
            var b: [D] bool;
            b[-1]=true; writeln(|| reduce b); writeln(&& reduce b);
            var empty: [0..<0] int(32);
            writeln(* reduce empty); writeln(min reduce empty); writeln(max reduce empty);
        """, "-1\n4\n-32\n8\n4\n-3\n-1\n-2\ntrue\nfalse\n1\n2147483647\n-2147483648")
        gpu = run("--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e", """
            use CTypes;
            export proc peak(x:c_ptrConst(real(32)), y:c_ptr(real(32)), n:int(32)) {
                forall row in 0..<n do y[row]=max reduce [i in 0..<n] x[row*n+i];
            }
        """)
        self.assertEqual(gpu.returncode, 0, gpu.stderr)
        self.assertNotIn("shfl.sync", gpu.stdout)

    def test_scans(self):
        self.check("""
            var a,b: [-2..2] int;
            for i in a.domain do a[i]=i;
            b = + scan (a*a);
            writeln(b[-2]); writeln(b[0]); writeln(b[2]);
            a = max scan a; writeln(a[-2]); writeln(a[2]);
            a[-1..2] = + scan a[-2..1]; writeln(a[2]);
            var empty: [0..<0] int; empty = * scan empty; writeln(empty.size);
        """, "4\n5\n10\n-2\n2\n-2\n0")
        self.reject("var a: [1..4] int; a = + scan 2;", "scan operand")

    def test_forall_reduce_intents(self):
        self.check("""
            var total = 10; var peak = -99;
            forall i in 1..5 with (+ reduce total, max reduce peak) {
                total += i; peak reduce= i*2;
            }
            forall i in 0..<0 with (+ reduce total) do total reduce= i;
            writeln(total); writeln(peak);
        """, "25\n10")
        self.reject("var a=0; forall i in 1..4 with (+ reduce a) do a=i;", "expected reduce=")
        self.reject("var a=0; forall i in 1..4 with (+ reduce a, * reduce a) do a+=i;", "unique mutable")

    def test_promoted_initializers(self):
        self.check("""
            inline proc sq(x) do return x*x;
            var a: [1..4] int = 2;
            var b: [3..6] int = 3;
            const y = sq(a + b) - a;
            var z = + scan y;
            var copy = z[2..3];
            z[2]=0;
            writeln(y.size); writeln(y[4]); writeln(copy[2]); writeln(z[4]);
            const other: [0..<4] int = b+1;
            writeln(+ reduce other);
        """, "4\n23\n46\n92\n16")

    @unittest.skipUnless(platform.machine() in ("arm64", "aarch64", "x86_64", "AMD64"), "requires SIMD")
    def test_zip_simd(self):
        for bits in (32, 64):
            for op, instruction, expected in (("*", "VMUL", "114"), ("+", "VADD", "95"), ("-", "VSUB", "-19")):
                src = """
                    proc mapPair(const ref x: [?D] real(BITS), const ref y: [D] real(BITS), ref z: [D] real(BITS)) {
                        foreach (a,b,c) in zip(x,y,z) do c = a OP b;
                    }
                    const D = {0..<19};
                    var x,y,z: [D] real(BITS);
                    x=2.0:real(BITS); y=3.0:real(BITS);
                    mapPair(x,y,z);
                    writeln(+ reduce z);
                """.replace("BITS", str(bits)).replace("OP", op)
                for flags in ([], ["--no-simd"]):
                    result = self.check(src, expected, "--netlist", *flags)
                    self.assertEqual(instruction in result.stderr, not flags)

    def test_rectangular_gpu(self):
        src = EXAMPLES / "transpose.chpl"
        for target in ("cuda", "metal", "hip"):
            opts = ["--gpu="+target, "--gpu-auto-loop"]
            result = run(*opts, src)
            self.assertEqual(result.returncode, 0, result.stderr)
            code = src.read_text().replace("i*cols+j", "i*rows+j")
            self.assertNotEqual(run(*opts, "--lang=chapel", "-e", code).returncode, 0)

    def test_gpu_loop_attributes(self):
        code = """use CTypes; use GPU;
            config param threads = 128;
            export proc map(x:c_ptrConst(real(32)), y:c_ptr(real(32)), n:int(32)) {
                @gpu.blockSize(threads)
                @gpu.itersPerThread(3)
                foreach i in 0..<n do y[i]=x[i]+1.0:real(32);
            }"""
        flags = ["--gpu=cuda", "--gpu-auto-loop", "--lang=chapel"]
        for n in (32, 96, 512):
            result = run(*flags, f"-sthreads={n}", "-e", code)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f".reqntid {n}, 1, 1", result.stdout)
        for n in (0, 1025):
            self.assertIn("invalid GPU attribute", run(*flags, f"-sthreads={n}", "-e", code).stderr)
        self.reject(code.replace("itersPerThread(3)", "blockSize(3)"), "duplicate GPU")

    def test_block_shared_memory(self):
        src = EXAMPLES / "shared_delta.chpl"
        flags = ["--gpu=cuda", "--gpu-auto-loop"]
        result = run(*flags, "-swidth=128", src)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("cf_scratch[512]", result.stdout)
        self.assertEqual(result.stdout.count("bar.sync"), 2)
        code = src.read_text()
        for bad, msg in ((code.replace("syncThreads();", ""), "syncThreads"),
                         (code.replace("@gpu.blockSize(width)", ""), "fixed @gpu.blockSize"),
                         (code.replace("real(32), width", "real(32), n"), "integer param")):
            result = run(*flags, "--lang=chapel", "-e", bad)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(msg, result.stderr)

    def test_range_iterators(self):
        self.check("""
            iter evens(n: int) { for i in 0..<n do yield 2*i; }
            iter evens(n: int, param tag: iterKind) where tag == iterKind.standalone {
                forall i in 0..<n { yield 2*i; }
            }
            var a: [0..<11] int;
            var n = 6;
            for k in evens(n) { a[k] = 1; n=0; }
            forall k in evens(6) do a[k] += k;
            writeln(+ reduce a);
        """, "36")
        self.reject("iter s(n:int){for i in 1..n do yield i;} forall j in s(2) do writeln(j);",
                    "missing standalone")

    def test_gpu_locale_validation(self):
        src = EXAMPLES / "resident.chpl"
        args = ("--gpu=cuda", "--gpu-auto-loop", "--gpu-run")
        self.assertIn("requires --gpu=cuda", run(src).stderr)
        self.assertIn("--safe", run("--safe", *args, src).stderr)
        self.assertIn("supply their own", run(*args, "--gpu-threads=64", src).stderr)
        if not sys.platform.startswith("linux"):
            return
        for flag, error in (("-sn=0", "outside array bounds"), ("-sdevice=-1", "nonnegative GPU ordinal")):
            result = run(*args, flag, src)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)
        code = "on here.gpus[0] {const D={0..<0}; var x:[D] real; forall i in D do x[i]=1;}"
        empty = run(*args, "--lang=chpl", "-e", code)
        self.assertEqual(empty.returncode, 0, empty.stderr)
        for actual, error in (("x[i+1]=1", "pointwise"), ("x[i]=x[0]+x[i]", "pointwise")):
            result = run(*args, "--lang=chpl", "-e", code.replace("x[i]=1", actual))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)

    def test_where_type_queries(self):
        self.check("""
            use Types;
            proc total(const ref x: [?D] ?T) where isRealType(T) && numBits(x.eltType) == 32
                do return + reduce x;
            proc total(const ref x: [?D] ?T) where isIntegralType(T) && x.rank == 1
                do return max reduce x;
            proc total(const ref x: [?D] ?T) do return 0;
            proc width(x: ?T) where isNumericType(T) do return numBits(x.type);
            var a: [1..4, 1..3] real(32);
            var b: [1..4] int;
            var c: [1..4] real(64);
            a=2; b=3; c=4;
            writeln(total(a[.., 2])); writeln(total(b)); writeln(total(c));
            writeln(total(a[1,..])); writeln(width(1.0)); writeln(width(b[2]:int(32)));
            writeln(a.rank); writeln(isIntType(b.eltType)); writeln(isBoolType(bool));
            writeln(isUintType(uint(16))); writeln(b.eltType == int);
        """, "8\n3\n0\n6\n64\n32\n2\ntrue\ntrue\ntrue\ntrue")
        self.reject("proc f(x:?T) where isRealType(T) do return x; writeln(f(2));", "no matching where")
        self.reject("proc f(const ref x:[?D] ?T) do return x.size; writeln(f(2));", "expected array")

    def test_generic_array_rank_and_layout(self):
        self.check("""
            proc total(const ref x: [?D] ?T) do return + reduce x;
            proc update(ref x: [?D] ?T) where x.rank == 2 {
                forall (i,j) in D do x[i,j] += i+j;
            }
            proc update(ref x: [?D] ?T) where x.rank == 1 {
                forall i in D do x[i] += i;
            }
            proc forward(ref tile: [?D] ?T) { update(tile); }
            var m: [-1..2, 1..5] int;
            m=1;
            writeln(total(m));
            forward(m[0..1,2..4]);
            writeln(total(m[0..1,2..4]));
            writeln(total(m));
            update(m[..,3]);
            writeln(total(m[..,3]));
            writeln(m[1,3]); writeln(m[0,1]);
            update(m);
            writeln(total(m));
        """, "20\n27\n41\n13\n6\n1\n113")
        self.reject("""proc f(ref x:[?D] ?T, const ref y:[D] T) { x = y; }
                       var a:[1..2,1..2] int; f(a,a[1,..]);""", "rank-two array")

    def test_reindex_views(self):
        self.check("""
            var a: [1..3, 5..8] int;
            ref whole = a;
            const B = {0..<3};
            ref x = whole[..,6].reindex(B);
            forall i in B do x[i]=i+1;
            ref tile = a[1..3, 6..7].reindex(-2..0, 0..1);
            tile[-1,0] += 8;
            const ref read = tile.reindex({1..3, 1..2});
            writeln(read[2,1]); writeln(+ reduce a);
            writeln(a[1..2, ..].size); writeln(a[..,6].rank);
            for i in a[1..2,6].domain do writeln(a[i,6]);
            for i in x[0]..<3 do writeln(i);
        """, "10\n14\n8\n1\n1\n10\n1\n2")
        self.reject("var a:[0..<2] int; ref x=a.reindex(1..1,1..2);", "same rank")
        bad = run("--lang=chpl", "-e", "var a:[0..<2] int; ref x=a.reindex(0..2);")
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("shape mismatch", bad.stdout)

    def test_fixed_block_specialization_replay(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        flags = ["--gpu=cuda", "--gpu-auto-loop", "-M"+str(EXAMPLES)]
        with tempfile.TemporaryDirectory() as d:
            src = Path(d)/"fixed.chpl"
            src.write_text((EXAMPLES/"project.chpl").read_text().replace(
                "forall row", "@gpu.blockSize(64) forall row"))
            code = {}
            for name, args in tuner.vector_sources(8).items():
                result = run(*flags, *args, src)
                self.assertEqual(result.returncode, 0, result.stderr)
                code[name] = result.stdout
            key = dict(version=7, rows=131, cols=8, features="FP32", weights="FP32", repeats=5,
                       trials=7, threads=[64]*len(code), ptx=tuner._ptx_hashes(code),
                       gpu=dict(name="Test GPU", uuid="ab"*16, sm=90, driver=12000))
            for winner in ("fixed-warp", "unrolled-thread"):
                samples = {name+"-64": [50 if name == winner else 100]*7 for name in code}
                selected = winner+"-64"
                path = Path(d)/"fixed.json"
                path.write_text(json.dumps(dict(key=key, samples_ns=samples, selected=selected,
                                               checksum=tuner._digest([key, samples, selected]))))
                result = run(*flags, "--gpu-profile="+str(path), src)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, code[winner])

    def test_tile_view_example(self):
        for opts in ([], ["--parallel=4"], ["--no-simd"]):
            result = run(*opts, EXAMPLES / "tile_views.chpl")
            self.assertEqual(result.returncode, 0, result.stderr)
            # [3, 8, 10, 6] dotted with [4, 10, 12, 7] after scaling.
            self.assertEqual(result.stdout.strip(), "254")

    def test_tuned_rows_default(self):
        for opts, threads in (([], 128), (["-sthreads=64", "-srowsPerThread=2"], 64)):
            result = run("--gpu=cuda", "--gpu-auto-loop", *opts, EXAMPLES / "tuned_rows.chpl")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f".reqntid {threads}, 1, 1", result.stdout)
            self.assertNotIn("Chapel CUDA tune", result.stderr)

    def test_small_array_storage(self):
        src = """
            proc count(n:int) {
                var total = 0;
                for i in 0..<n {
                    var hist: [1..9] int(32);
                    hist[1+i%9] += 1;
                    if i==12 then return total;
                    total += hist[1+i%9];
                }
                return total;
            }
            writeln(count(20)); writeln(count(10));
        """
        result = self.check(src, "12\n10", "--netlist")
        self.assertNotIn("extern=calloc", result.stderr)
        self.assertNotIn("extern=free", result.stderr)
        self.check("""
            proc mixed(n:int) {
                var a,b: [0..<96] int;
                var c: [0..<n] int;
                ref view = a[1..3];
                view=2; b=4; c=5;
                return b[95]+c[1]+a[2];
            }
            writeln(mixed(3));
        """, "11")

    @unittest.skipUnless(platform.machine() in ("arm64", "aarch64", "x86_64", "AMD64"), "requires SIMD")
    def test_domain_pointer_simd(self):
        src = """
            use CTypes;
            export proc update(x: c_ptrConst(real(32)), y: c_ptr(real(32)), scale: real(32)) {
                const D = {0..<35};
                foreach i in D do y[i] += scale*x[i];
            }
        """
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "update.chpl"
            path.write_text(src)
            for flags in ([], ["--no-simd"]):
                result = run("--netlist", *flags, "-c", path, "-o", path.with_suffix(".o"))
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(bool(re.search("VFMA|VMUL", result.stderr)), not flags)
        self.check("""
            const D = {7..<11};
            var x: [D] int;
            foreach i in D do x[i] = i;
            writeln(+ reduce x);
        """, "34")

    @unittest.skipUnless(sys.platform.startswith("linux"), "requires CUDA frontend")
    def test_gpu_locale_loop_limit_before_fusion(self):
        src = "on here.gpus[0] {const D={0..<0}; var x:[D] int; "
        args = ("--gpu=cuda", "--gpu-auto-loop", "--gpu-run", "--lang=chpl", "-e")
        for count in (64, 65):
            result = run(*args, src + "forall i in D do x[i]+=i; " * count + "}")
            if count == 64:
                self.assertEqual(result.returncode, 0, result.stderr)
            else:
                self.assertIn("up to 64", result.stderr)

    def test_writable_export_views(self):
        src = """
            export proc adjust(rows: int(32), cols: int(32),
                               ref x: [0..<rows] real(32),
                               ref y: [0..<rows, 0..<cols] real(32)) {
                forall i in 0..<rows {
                    x[i] += 1.0:real(32);
                    foreach j in 0..<cols do y[i,j] = x[i] + j:real(32);
                }
            }
        """
        self.reject(src.replace("ref x", "const ref x"), "cannot modify")
        with tempfile.TemporaryDirectory() as d:
            obj = Path(d) / "adjust.o"
            result = run("-c", "-o", obj, "--lang=chapel", "-e", src)
            self.assertEqual(result.returncode, 0, result.stderr)
            harness = obj.with_suffix(".c")
            harness.write_text("""
                typedef long long I;
                extern void adjust(int,int,float*,I,I,float*,I,I,I);
                int main(void) {
                    float x[]={-1,7,-1,3,-1}, y[15];
                    for(int i=0;i<15;i++) y[i]=-1;
                    adjust(0,3,x,3,-2,y,1,1,5);
                    adjust(2,3,x,3,-2,y,1,1,5);
                    if (x[1]!=8 || x[3]!=4 || x[0]!=-1 || x[2]!=-1 || x[4]!=-1) return 1;
                    for(int i=0;i<15;i++) {
                        int r=i%5;
                        if(y[i]!=(r==1 || r==2 ? 4*r+i/5 : -1)) return 2;
                    }
                    return 0;
                }
            """)
            binary = obj.with_suffix("")
            subprocess.run(["cc", harness, obj, "-o", binary], check=True)
            subprocess.run([binary], check=True, timeout=10)
        vector = """
            export proc inc(n: int(32), m: int(32), ref y: [0..<n] real(32)) {
                forall i in 0..<n do y[i] = y[i] + 1.0:real(32);
            }
        """
        flags = ["--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e"]
        self.assertEqual(run(*flags, vector).returncode, 0)
        self.assertIn("loop extent", run(*flags, vector.replace("0..<n do", "0..<m do")).stderr)
        self.assertIn("require CUDA", run("--gpu=metal", *flags[1:], vector).stderr)

    def test_auto_fuse_projection_stages(self):
        src = EXAMPLES / "project_stages.chpl"
        code = src.read_text()
        for target, marker in (("cuda", "ex2.approx.f32"), ("hip", "expf("), ("metal", "metal::exp(")):
            result = run("--gpu="+target, "--gpu-auto-loop", "-sactivation=SILU", src)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(marker, result.stdout)
        for bad in (code.replace("0..<rows do", "0..<cols do", 1),
                    code.replace("= y[b*rows+r] *", "= y[b*rows+r+1] *"),
                    code.replace("0..<batch do", "0..<cols do", 1),
                    code.replace("invRms[b]", "invRms[r]"),
                    code.replace("activate(y[b*rows+r])", "+ reduce [i in 0..<rows] y[b*rows+i]"),
                    code.replace("y[b*rows+r] = activate", "y[b*cols+r] = activate")):
            result = run("--gpu=cuda", "--gpu-auto-loop", "-M", EXAMPLES, "--lang=chapel", "-e", bad)
            self.assertNotEqual(result.returncode, 0, bad)
        vector = """use CTypes;
            export proc rect(x: c_ptrConst(real(32)), y: c_ptr(real(32)), n: int(32)) {
                forall i in 0..<n do y[i] = x[i];
                forall j in 0..<n do y[j] = max(y[j], 0.0:real(32));
            }"""
        flags = ["--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e"]
        result = run(*flags, vector)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.count("st.global"), 1)
        self.assertIn("same output", run(*flags, vector.replace("max(y[j]", "max(y[0]")).stderr)

    def test_domain_relu(self):
        src = ROOT / "examples/chapel/relu.chpl"
        for flags in ([], ["--parallel=4", "--explain-parallel"]):
            result = run(*flags, src)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.strip(), "0")
            if flags:
                self.assertIn("arrays=2", result.stderr)
                self.assertIn("1 integer reduction worker", result.stderr)
                self.assertGreaterEqual(result.stderr.count("[dispatch] chunks=32"), 3)
        for n in (0, 1, 31, 32, 33):
            result = run(f"-sn={n}", src)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.strip(), "0")

    def test_rectangles(self):
        self.check("""
            const D = {-1..1, 2..<6};
            var x: [D] int;
            forall (i,j) in D do x[i,j] = i*10+j;
            writeln(x[-1,2]); writeln(x[1,5]); writeln(+ reduce x);
        """, "-8\n15\n42")
        self.check("var a: [4..<4] int; writeln(+ reduce a);", "0")
        self.check("""
            proc dot(n: int): int {
                const D = {1..n};
                var x, y: [D] int;
                forall i in D { x[i] = i; y[i] = 2*i; }
                const z = + reduce (x * y);
                return z;
            }
            writeln(dot(0)); writeln(dot(1)); writeln(dot(17));
        """, "0\n2\n3570")

    def test_array_formals(self):
        self.check("""
            proc dot(const ref x: [?D] int, const ref y: [D] int): int {
                return + reduce (x * y);
            }
            const D = {-2..2};
            var x,y: [D] int;
            forall i in D do x[i] = i;
            y = x;
            writeln(dot(x,y));
            writeln(dot(y,x));
        """, "10\n10")
        self.reject("proc f(const ref x: [?D] int) { x[0] = 2; }", "cannot modify")
        self.reject("""proc f(ref x: [?D] int) { x = 1; }
                       var a: [0..<3] real; f(a);""", "rank-one array")
        self.reject("""proc f(ref x: [?D] int, ref y: [D] int) { y = x; }
                       var a: [0..<3] int; var b: [0..<4] int; f(a,b);""", "different domains")

    def test_promotion(self):
        self.check("""
            proc energy(n: int): int {
                const D = {0..<n};
                var x, y: [D] int;
                x = 2;
                y = x * x + 3;
                y += x;
                return + reduce (y*y);
            }
            param n = 2*8+1;
            var z: [0..<n] int;
            writeln(z.size);
            writeln(energy(n));
        """, "17\n1377")
        self.reject("var n = 1; param k = n;", "param expression")
        self.reject("var a: [1..4] int; a = a[1];", "indexed operand")
        self.reject("var a: [1..4] int; a.size = 3;", "array size")

    def test_array_checks(self):
        self.check("var a: [1..3] int = [4, 5, 6]; writeln(a);", "4 5 6")
        self.reject("const D = {1..2,1..2}; forall i in D do writeln(i);", "rank")
        self.reject("var a = 0; forall i in 1..5 do a += i;", "capture")
        self.reject("proc f(): int { var x = 1; }", "without returning")
        for source, msg in [
            ("var a: [1..3] int; writeln(a[0]);", "out of bounds"),
            ("var a: [1..3] int; a[4] = 1;", "out of bounds"),
            ("var a: [0..2147483647] int;", "domain too large"),
        ]:
            result = run("--lang=chapel", "-e", source)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(msg, result.stdout + result.stderr)

    def test_numeric_interop(self):
        self.check("""use Math;
            var a: [0..<17] int;
            for i in 0..<17 do a[i] = i;
            writeln(+ reduce [i in 0..<17] a[i] * a[i]);
            writeln(+ reduce [i in 0..<0] i);
            writeln(sqrt(16.0) + exp(0.0));
        """, "1496\n0\n5")
        self.reject("use CTypes; export proc f(x: c_ptrConst(real(32))) { x[0] = 0; }",
                    "cannot modify")
        self.reject("use CTypes; export proc f(x: c_ptr(int)) { x[1.5] = 0; }",
                    "narrowing")
        src = """use CTypes;
            export proc dot(x: c_ptrConst(real(32)), y: c_ptrConst(real(32)),
                            n: int(32)): real(32) {
                return + reduce [i in 0..<n] x[i] * y[i];
            }"""
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "dot.chpl"
            path.write_text(src)
            result = run("--netlist", "-c", "-o", path.with_suffix(".o"), path)
            self.assertEqual(result.returncode, 0, result.stderr)
            if platform.machine() in ("aarch64", "arm64"):
                self.assertIn("VLOAD", result.stdout + result.stderr)

    @unittest.skipUnless(platform.machine() in ("aarch64", "arm64", "x86_64", "AMD64"),
                         "native SIMD")
    def test_square_loads(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "square.chpl"
            for left, right, loads in [("i", "i", 2), ("base+i", "i+base", 2),
                                       ("i", "base+i", 4), ("base+i", "other+i", 4)]:
                with self.subTest(left=left, right=right):
                    path.write_text(f"""use CTypes;
                        export proc energy(x: c_ptrConst(real(32)), base: int,
                                           other: int, n: int(32)): real(32) {{
                            return + reduce [i in 0..<n] x[{left}] * x[{right}];
                        }}""")
                    result = run("--netlist", "-c", "-o", path.with_suffix(".o"), path)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stderr.count("VLOAD"), loads, result.stderr)

    @unittest.skipUnless(platform.machine() in ("aarch64", "arm64", "x86_64", "AMD64"),
                         "native SIMD")
    def test_scaled_residual(self):
        with tempfile.TemporaryDirectory() as directory:
            src = Path(directory) / "residual.chpl"
            src.write_text("""use CTypes;
                export proc residual(x: c_ptrConst(real(32)), w: c_ptrConst(real(32)),
                                     y: c_ptr(real(32)), scale: real(32), n: int(32)) {
                    forall i in 0..<n {
                        const z = x[i] * scale;
                        y[i] = z + z*w[i];
                    }
                }""")
            obj = src.with_suffix(".o")
            for flags in ([], ["--no-simd"], ["--overflow-checks"]):
                result = run(*flags, "--netlist", "-c", "-o", obj, src)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual("VFMA" in result.stderr, not flags)
                if platform.system() != "Linux" or platform.machine() != "aarch64":
                    continue
                harness = src.with_suffix(".c")
                harness.write_text("""
                    extern void residual(const float*, const float*, float*, float, int);
                    int main(void) {
                        float a[128], ref[128];
                        int offsets[] = {1, 2, 45, 46, 89};
                        for (int n=-1; n<=33; n++) for (int j=0; j<5; j++) {
                            int d=offsets[j];
                            for (int i=0; i<128; i++) a[i]=ref[i]=(i%7-3)*0.125f;
                            for (int i=0; i<n; i++) {
                                float z=ref[1+i]*0.5f;
                                ref[d+i]=z+z*ref[45+i];
                            }
                            residual(a+1,a+45,a+d,0.5f,n);
                            for (int i=0; i<128; i++) if (a[i]!=ref[i]) return 1;
                        }
                        return 0;
                    }
                """)
                binary = obj.with_suffix("")
                result = run("--link", "-o", binary, harness, obj)
                self.assertEqual(result.returncode, 0, result.stderr)
                subprocess.run([binary], check=True, timeout=10)

    def test_cuda_vector_candidates(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        with tempfile.TemporaryDirectory() as d:
            for cols in (1, tuner.UNROLL_LIMIT, tuner.UNROLL_LIMIT+1):
                sources = tuner.vector_sources(cols)
                self.assertEqual(set(tuner.vector_sources(cols, False)), {"thread", "warp"})
                expected = {"thread", "warp", "fixed-thread", "fixed-warp"}
                if cols <= tuner.UNROLL_LIMIT:
                    expected.add("unrolled-thread")
                self.assertEqual(set(sources), expected)
                key = dict(features="FP16", weights="BF16")
                kernels = tuner._vector_kernels(tuner.ROOT/"cfabric", Path(d), key, sources)
                cases = tuner.vector_cases(kernels)
                self.assertEqual(len(cases), 3*len(expected))
                for name, ptx, size, lanes in cases:
                    self.assertIn(".entry cf_k_0", ptx)
                    self.assertEqual(lanes, 32 if name.endswith("warp") else 1)
                    self.assertIn(size, tuner.THREADS)
                    self.assertEqual(f"-sfixedCols={cols}" in sources[name], name not in tuner.LANES)
                    self.assertEqual("-sunroll" in sources[name], name == "unrolled-thread")

    def test_cuda_specialized_profiles(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device, \
                mock.patch.object(tuner, "measure_projections") as measure:
            device.return_value.identity.return_value = dict(name="Test GPU", uuid="ab"*16, sm=90, driver=12000)
            path = Path(d)/"specialized.json"

            def tune(**opts):
                return tuner.compile_projection(131, 17, weights="BF16", cache_dir=d, **opts)

            def rebuild(plan, *settings):
                result = run("--gpu=cuda", "--gpu-auto-loop", "--gpu-profile="+str(plan.profile_path),
                             "--gpu-cache="+str(Path(d)/"native"), *settings, EXAMPLES/"project.chpl")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, plan.ptx)
                self.assertIn(f"specialization={plan.specialization}", result.stderr)
                self.assertIn(f"schedule={plan.schedule} blocks={plan.blocks} threads={plan.threads}", result.stderr)

            base = {name: [100]*7 for name in tuner._vector_samples(tuner.vector_sources(17))}
            # The fastest median only wins five times. Fixed warp wins six
            # at its selected block size, including against tuned dynamic.
            times = {**base, "fixed-warp-256": [80]*6+[110], "unrolled-thread-128": [50]*5+[100, 120]}
            measure.return_value = times
            first = tune(profile_out=path)
            self.assertEqual((first.specialization, first.fixed_cols, first.schedule, first.threads),
                             ("fixed", 17, "warp", 256))
            self.assertEqual(first.comparison.specialization_wins, {"fixed": 6, "unrolled": 5})
            self.assertEqual(first.comparison.candidates["dynamic"], "thread-128")
            self.assertEqual(first.comparison.candidates["fixed"], "fixed-warp-256")
            self.assertEqual(first.blocks, 17)
            rebuild(first)
            rebuild(first, "-sfixedCols=17")
            self.assertEqual(len(first.median_us), 15)
            self.assertEqual(tune().steps, first.steps)
            self.assertEqual(tune(profile_in=path).steps, first.steps)
            args = ["project_cuda", "--rows", "131", "--cols", "17", "--weights", "BF16", "--cache-dir", d]

            def invoke(*extra):
                with mock.patch.object(sys, "argv", [*args, *extra]), mock.patch("builtins.print") as out:
                    tuner.main()
                return json.loads(out.call_args.args[0])

            summary = invoke()
            self.assertTrue(summary["cached"])
            self.assertEqual((summary["specialization"], summary["fixed_cols"]), ("fixed", 17))
            self.assertEqual(summary["comparison"]["specialization_wins"], {"fixed": 6, "unrolled": 5})
            with mock.patch.object(sys, "stderr"), self.assertRaises(SystemExit):
                invoke("--activation", "RELU", "--no-specialize")
            measure.assert_called_once()
            self.assertEqual(len(measure.call_args.args[1]), 15)
            self.assertEqual(len(list((Path(d)/"profiles").iterdir())), 1)
            record = json.loads(path.read_bytes())
            self.assertEqual(record["selected"], "fixed-warp-256")
            bad = Path(d)/"changed.json"
            record["selected"] = "fixed-warp-128"
            record["checksum"] = tuner._digest([record["key"], record["samples_ns"], record["selected"]])
            tuner._write_json(bad, record)
            with self.assertRaisesRegex(ValueError, "selection does not match"):
                tune(profile_in=bad)
            result = run("--gpu=cuda", "--gpu-auto-loop", "--gpu-profile="+str(bad), EXAMPLES/"project.chpl")
            self.assertIn("selection does not match", result.stderr)
            measure.assert_called_once()

            # Compare unrolling with the selected dynamic kernel. A tied
            # median keeps dynamic and a tie between specialists keeps fixed.
            measure.return_value = {**times, "unrolled-thread-128": [80]*7}
            self.assertEqual(tune(retune=True).specialization, "fixed")
            measure.return_value = {**times, "thread-64": [70]*7, "unrolled-thread-128": [70]*7}
            dynamic = tune(retune=True)
            self.assertEqual((dynamic.specialization, dynamic.fixed_cols, dynamic.threads), ("dynamic", None, 64))
            rebuild(dynamic)
            measure.return_value = {**times, "unrolled-thread-64": [40]*7}
            short = tune(retune=True)
            self.assertEqual((short.specialization, short.schedule, short.threads), ("unrolled", "thread", 64))
            self.assertEqual(short.blocks, 3)
            rebuild(short)
            rebuild(short, "-sunroll")
            for flag in ("-sfixedCols=16", "-sunroll=false"):
                result = run("--gpu=cuda", "--gpu-auto-loop", "--gpu-profile="+str(short.profile_path),
                             flag, EXAMPLES/"project.chpl")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("requires -s", result.stderr)
            self.assertEqual(short.steps, tune().steps)
            self.assertEqual(tune(profile_in=path).steps, first.steps)
            package = Path(d)/"short.pkg"
            tuner.save_package(package, short)
            restored, = tuner.load_package(package).plans
            self.assertEqual((restored.specialization, restored.steps), ("unrolled", short.steps))
            self.assertEqual(list(json.loads(package.read_bytes())["package"]["ptx"].values()), [short.ptx])

            # Reject an incomplete measurement without replacing a valid profile.
            measure.return_value = {k: v for k, v in times.items() if k != "fixed-thread-64"}
            with self.assertRaisesRegex(RuntimeError, "incomplete"):
                tune(retune=True)
            self.assertEqual(tune().steps, short.steps)
            measure.return_value = {name: [100]*7 for name in tuner.VECTOR_SAMPLES}
            original = tuner.compile_projection(131, 17, weights="BF16", cache_dir=d, specialize=False)
            self.assertFalse(original.cached)
            self.assertEqual(tune(profile_in=original.profile_path).steps, original.steps)
            summary = invoke("--no-specialize")
            self.assertTrue(summary["cached"])
            self.assertEqual((summary["specialization"], summary["fixed_cols"]), ("dynamic", None))
            self.assertEqual(len(summary["median_us"]), 6)
            self.assertEqual(tune().steps, short.steps)

    def test_tune_declarations(self):
        src = """param base = 4;
            @tune(base, 2*base) config param width = 16;
            @cfabric.tune(false, true) config param debug = false;
            writeln(width); writeln(debug);"""
        self.check(src, "16\nfalse")
        self.check(src, "8\ntrue", "-swidth=8", "-sdebug")
        self.reject("@tune() config param x=1;", "expected @tune value")
        self.reject("@tune(1,1) config param x=1;", "duplicate @tune")
        self.reject("@tune(1) var x=1;", "requires a config param")
        self.reject("@tune(1,true) config param x=1;", "incompatible value")
        self.reject("@tune(1,2) config type T=int;", "requires a config param")

    def test_native_search_primitives(self):
        with tempfile.TemporaryDirectory() as d:
            probe = Path(d)/"autotune"
            subprocess.run(["cc", "-std=c99", "-Wall", "-Wextra", "-Werror", "-Isrc",
                            "tests/backends/gpu/autotune_probe.c", "-o", probe], cwd=ROOT, check=True)
            subprocess.run([probe], check=True)

    def test_native_tune_options(self):
        src = EXAMPLES / "project.chpl"
        flags = ["--gpu=cuda", "--gpu-auto-loop"]
        shape = ["--gpu-rows=131", "--gpu-cols=8"]
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)/"unchanged"
            path.write_text("unchanged")
            cache = "--gpu-cache=" + str(Path(d)/"cache")
            plain = run(*flags, src)
            self.assertEqual(plain.returncode, 0, plain.stderr)
            self.assertNotIn("Chapel CUDA tune", plain.stderr)
            for args in (shape, ["--gpu-batch=2"], ["--gpu-device=0"], ["--gpu-retune"], ["--gpu-profile-out=" + str(path)],
                         ["--gpu-tune-param=fixedCols=0,8"]):
                result = run(*flags, *args, src)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("require --gpu-tune", result.stderr)
            self.assertIn("requires --gpu-rows", run(*flags, "--gpu-tune", src).stderr)
            self.assertIn("requires Chapel", run("--gpu-tune", *shape, src).stderr)
            failures = [
                (["--safe"], "--safe"),
                (["--gpu-profile=" + str(path)], "conflicts"),
                (["--gpu-profile-out=" + str(path)], "separate"),
                (["--gpu-profile-out=" + str(src)], "separate"),
                (["--gpu-rows=0"], "invalid GPU tuning"),
                (["--gpu-batch=0"], "invalid GPU tuning"),
                (["--gpu-batch=2147483647"], "indexing limits"),
                (["--gpu-batch=2", "--gpu-schedule=warp"], "thread schedule"),
                (["--gpu-cols=-1"], "invalid GPU tuning"),
                (["--gpu-device=-1"], "invalid GPU tuning"),
                (["--gpu-repeats=3x"], "invalid GPU tuning"),
                (["--gpu-rows=2147483647"], "indexing limits"),
                (["--gpu-inline-args"], "standard vector"),
                (["--gpu-tensor-cores=packed"], "--gpu-batch"),
                (["--gpu-tensor-cores=packed", "--gpu-batch=3"], "multiple of 16"),
                (["--gpu-tensor-cores", "--gpu-batch=3", "--gpu-cols=16"], "packed"),
                (["--gpu-tensor-cores=packed", "--gpu-batch=3", "--gpu-cols=16",
                  "--gpu-rows=134217729"], "indexing limits"),
                (["--gpu-threads=128"], "launch geometry"),
                (["--gpu-schedule=auto"], "selects the schedule"),
            ]
            if sys.platform.startswith("linux"):
                failures += [
                    (["--gpu-batch=2"], "--gpu-batch expects"),
                    (["-sColumnCount=int(64)"], "expects a vector projection"),
                    (["-sunroll"], "controls -sunroll"),
                    (["--gpu-tune-param=unroll=true,"], "invalid --gpu-tune-param"),
                    (["--gpu-tune-param=fixedCols=8,9"], "fixedCols must be"),
                    (["--gpu-tune-param=weightFormat=FP16,BF16"], "storage formats"),
                    (["--gpu-tune-param=x=1,2,3,4,5", "--gpu-tune-param=y=1,2,3,4"], "at most 16"),
                    (["--gpu-tune-param=x=1", "--gpu-tune-param=x=2"], "duplicate tuning"),
                ]
            for args, reason in failures:
                with self.subTest(args=args):
                    result = run(*flags, "--gpu-tune", cache, *shape, *args, "-o", path, src)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(reason, result.stderr)
                    self.assertEqual(path.read_text(), "unchanged")
            result = run(*flags, "--gpu-tune", *shape, "--gpu-profile-out=" + d + "/./alias",
                         "-o", Path(d)/"alias", src)
            self.assertIn("separate", result.stderr)
            self.assertFalse(list(Path(d).rglob("tune-*.json")))

    def test_native_parameter_profile(self):
        # Use real PTX with synthetic trials so custom selection and replay
        # are covered on build hosts without a CUDA device.
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        src = EXAMPLES / "project.chpl"
        flags = ["--gpu=cuda", "--gpu-auto-loop"]
        params = [["fixedCols=8", "unroll=false"], ["fixedCols=8", "unroll=true"]]
        code = {}
        for k, settings in enumerate(params):
            result = run(*flags, "--gpu-schedule=thread", *("-s" + s for s in settings), src)
            self.assertEqual(result.returncode, 0, result.stderr)
            code[f"case{k}"] = result.stdout
        self.assertNotEqual(code["case0"], code["case1"])
        key = dict(version=6, rows=131, cols=8, features="FP32", weights="FP32", repeats=5,
                   trials=7, threads=[64, 128, 256], schedule="thread", params=params,
                   gpu=dict(name="Test GPU", uuid="ab"*16, sm=90, driver=12000), ptx=tuner._ptx_hashes(code))
        samples = {f"{name}-{b}": [100]*7 for name in code for b in key["threads"]}
        with tempfile.TemporaryDirectory() as d:
            path = Path(d)/"params.json"
            for wins, selected in ((5, "case0-128"), (6, "case1-64"), (6, "case0-128")):
                samples["case1-64"] = [70]*wins + [120]*(7-wins)
                record = dict(key=key, samples_ns=samples, selected=selected,
                              checksum=tuner._digest([key, samples, selected]))
                path.write_text(json.dumps(record))
                result = run(*flags, "--gpu-profile=" + str(path), src)
                if wins == 6 and selected == "case0-128":
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("selection does not match", result.stderr)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    name, threads = selected.split("-")
                    self.assertEqual(result.stdout, code[name])
                    self.assertIn(f"threads={threads}", result.stderr)

    def test_native_cuda_profile(self):
        # Use the real compiler and profile writer with synthetic timing
        # data so this cross-compilation test also runs without a GPU.
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device, \
                mock.patch.object(tuner, "measure_projections") as measure:
            device.return_value.identity.return_value = dict(name="Test GPU", uuid="ab"*16, sm=90, driver=12000)
            path = Path(d)/"winner.json"
            src = EXAMPLES / "project.chpl"
            flags = ["--gpu=cuda", "--gpu-auto-loop", "--gpu-profile=" + str(path)]
            cached = [*flags, "--gpu-cache=" + str(Path(d)/"native")]
            for winner, threads in (("warp", 64), ("thread", 256), ("warp", 128)):
                times = {f"{s}-{t}": [9000]*7 for s in tuner.LANES for t in tuner.THREADS}
                times[f"{winner}-{threads}"] = [8000]*6 + [1000000]
                measure.return_value = times
                plan = tuner.compile_projection(131, 37, features="FP16", weights="BF16",
                                                cache_dir=d, profile_out=path, retune=True, specialize=False)
                self.assertEqual((plan.schedule, plan.threads), (winner, threads))
                for opts in (cached, cached, [*flags, "--safe"], [*flags, "-sProjectionConfig.weightFormat=BF16"]):
                    result = run(*opts, src)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, plan.ptx)
                    self.assertIn(f"schedule={winner} blocks={plan.blocks} threads={threads}", result.stderr)
                    self.assertIn("features=FP16 weights=BF16", result.stderr)
                self.assertIn("cache hit", run(*cached, src).stderr)
            # A tie keeps the automatic schedule even at the largest row count.
            measure.return_value = {name: [1000]*7 for name in times}
            plan = tuner.compile_projection(2**31-1, 17, cache_dir=d, profile_out=path, specialize=False)
            result = run(*cached, src)
            self.assertEqual(result.stdout, plan.ptx)
            self.assertIn("schedule=warp blocks=536870912 threads=128", result.stderr)

            # Reject mismatched code before overwriting an existing output.
            out = Path(d)/"out.ptx"
            out.write_text("unchanged")
            for flag, msg in (("-sweightFormat=BF16", "requires -sweightFormat"),
                              ("-sfixedCols=8", "does not match"),
                              ("--gpu-sm=110a", "does not match"),
                              ("--gpu-schedule=auto", "selects the schedule")):
                bad = run(*cached, flag, "-o", out, src)
                self.assertNotEqual(bad.returncode, 0)
                self.assertIn(msg, bad.stderr)
                self.assertEqual(out.read_text(), "unchanged")
            bad = run(*flags, "-o", path, src)
            self.assertNotEqual(bad.returncode, 0)
            self.assertIn("different files", bad.stderr)
            record = json.loads(path.read_text())
            # Reordering JSON fields leaves the canonical checksum unchanged.
            record["key"] = dict(reversed(list(record["key"].items())))
            path.write_text(json.dumps(record))
            self.assertEqual(run(*cached, src).stdout, plan.ptx)
            record["key"]["cols"] += 1
            path.write_text(json.dumps(record))
            self.assertIn("checksum mismatch", run(*cached, src).stderr)
            record["samples_ns"]["thread-128"].pop()
            tuner._save(path, record["key"], record["samples_ns"])
            self.assertIn("invalid --gpu-profile", run(*cached, src).stderr)
            record["samples_ns"]["thread-128"].append(1000)
            record["samples_ns"]["thread-512"] = [1000]*7
            tuner._save(path, record["key"], record["samples_ns"])
            self.assertIn("invalid --gpu-profile", run(*cached, src).stderr)
            path.write_text("invalid")
            self.assertIn("expected JSON", run(*flags, src).stderr)

    def test_cuda_paired_vector_choices(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device, \
                mock.patch.object(tuner, "measure_projections") as measure:
            device.return_value.identity.return_value = dict(name="Test GPU", uuid="ab"*16, sm=90, driver=12000)
            profile = Path(d)/"vector.json"
            base = {name: [9]*7 for name in tuner.VECTOR_SAMPLES}

            def check(cols, weights, changes, expected):
                measure.return_value = {**base, **changes}
                plan = tuner.compile_projection(131, cols, weights=weights, retune=True, specialize=False,
                                                cache_dir=d, profile_out=profile)
                self.assertEqual((plan.schedule, plan.threads), expected)
                result = run("--gpu=cuda", "--gpu-auto-loop", "--gpu-profile="+str(profile),
                             EXAMPLES/"project.chpl")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, plan.ptx)
                self.assertIn(f"schedule={plan.schedule} blocks={plan.blocks} threads={plan.threads}", result.stderr)
                return plan.comparison

            for fmt, cutoff in (("FP32", 16), ("BF16", 32), ("FP16", 32)):
                check(cutoff, fmt, {}, ("thread", 128))
                check(cutoff+1, fmt, {}, ("warp", 128))

            # A faster but noisy block size loses to the consistent alternative.
            # The selected warp block then beats the thread block just five times.
            times = {"thread-64": [4]*5+[9, 12], "thread-256": [7]*6+[12],
                     "warp-128": [8]*7, "warp-64": [6]*5+[7, 12]}
            choice = check(16, "FP32", times, ("thread", 256))
            self.assertEqual(choice.block_wins, {"thread-64": 5, "thread-256": 6,
                                                 "warp-64": 6, "warp-256": 0})
            self.assertEqual(choice.threads, {"thread": 256, "warp": 64})
            self.assertEqual(choice.schedule_wins, {"thread": 0, "warp": 5})
            times["warp-64"][-1] = 11
            choice = check(16, "FP32", times, ("warp", 64))
            self.assertEqual(choice.schedule_wins["warp"], 6)
            args = ["project_cuda", "--rows", "131", "--cols", "16", "--profile-in", str(profile),
                    "--cache-dir", d]
            with mock.patch.object(sys, "argv", args), mock.patch("builtins.print") as out:
                tuner.main()
            result = json.loads(out.call_args.args[0])
            self.assertEqual((result["schedule"], result["threads"]), ("warp", 64))
            self.assertEqual(result["comparison"]["auto_schedule"], "thread")
            self.assertEqual(result["comparison"]["block_wins"], choice.block_wins)
            self.assertEqual(result["comparison"]["schedule_wins"], choice.schedule_wins)
            # A tied median cannot be displaced even with six strict wins.
            tie = [1]*3+[3]*4
            check(16, "FP32", {"thread-128": [2]*3+[3]+[4]*3,
                               "thread-64": tie, "warp-128": tie}, ("thread", 128))
            # Both alternatives beat 128. Equal medians use the lexical key.
            check(33, "BF16", {"warp-64": [6]*7, "warp-256": [6]*7}, ("warp", 256))

    def test_cuda_tuning_profiles(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        # Exercise selection and persistent invalidation without a CUDA device.
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device, \
                mock.patch.object(tuner.subprocess, "check_output") as compile_ptx, \
                mock.patch.object(tuner, "measure_projections") as measure:
            identity = dict(name="test", uuid="first", sm=90, driver=12000)
            device.return_value.identity.return_value = identity
            compile_ptx.side_effect = lambda cmd, **kw: cmd[-2]
            times = {f"{s}-{t}": [9000]*7 for s in tuner.LANES for t in tuner.THREADS}
            times["warp-64"] = [8000]*6 + [1000000]
            measure.return_value = times
            def tune(rows=65, cols=13, **kwargs):
                return tuner.compile_projection(rows, cols, cache_dir=d, repeats=2, specialize=False, **kwargs)
            first = tune(device=2)
            device.assert_called_once_with(ordinal=2)
            self.assertFalse(first.cached)
            self.assertEqual((first.schedule, first.threads, first.blocks), ("warp", 64, 33))
            self.assertEqual(first.ptx, "--gpu-schedule=warp")
            self.assertEqual(first.median_us["warp-64"], 4)
            self.assertEqual(first.comparison.schedule_wins, {"thread": 1, "warp": 6})
            export = Path(d)/"selected.json"
            reused = tune(profile_out=export)
            self.assertTrue(reused.cached)
            self.assertEqual(reused.profile_path, export)
            self.assertEqual(export.read_bytes(), first.profile_path.read_bytes())
            measure.assert_called_once()
            # A named input is authoritative even when a valid local cache exists.
            with self.assertRaisesRegex(ValueError, "cannot read CUDA profile"):
                tune(profile_in=Path(d)/"missing.json")
            with self.assertRaisesRegex(ValueError, "does not match rows"):
                tune(rows=64, profile_in=export)
            for conflict in (dict(retune=True), dict(profile_out=export)):
                with self.assertRaisesRegex(ValueError, "profile_in"):
                    tune(profile_in=export, **conflict)
            offline = tuner.compile_projection(65, 13, repeats=2, cache_dir=Path(d)/"fresh",
                                               profile_in=export)
            self.assertTrue(offline.cached)
            self.assertEqual(offline.profile_path, export)
            self.assertEqual(offline.steps, first.steps)
            self.assertEqual(offline.comparison, first.comparison)
            self.assertFalse((Path(d)/"fresh"/"profiles").exists())
            measure.assert_called_once()
            profile, = (Path(d)/"profiles").iterdir()
            profile.write_text("{truncated")
            self.assertFalse(tune().cached)
            self.assertEqual(export.read_bytes(), profile.read_bytes())
            self.assertTrue(tune().cached)
            for args in (dict(rows=64), dict(cols=14), dict(features="FP16"), dict(weights="BF16")):
                self.assertFalse(tune(**args).cached)
            identity["uuid"] = "second"
            self.assertFalse(tune().cached)
            identity["driver"] += 1
            self.assertFalse(tune().cached)
            compile_ptx.side_effect = lambda cmd, **kw: cmd[-2] + " changed"
            self.assertFalse(tune().cached)
            times["thread-256"] = [1000]*7
            self.assertEqual(tune().schedule, "warp")
            refreshed = tune(retune=True)
            self.assertEqual((refreshed.schedule, refreshed.blocks), ("thread", 1))
            self.assertEqual(reused._profile.medians["thread-256"], 9000)
            self.assertEqual(refreshed._profile.medians["thread-256"], 1000)
            self.assertEqual(tune().schedule, "thread")
            with self.assertRaises(TypeError):
                refreshed([], [])
            with self.assertRaises(ValueError):
                tune(cols=0)

    def test_cuda_tuning_rejects_bad_results(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device, \
                mock.patch.object(tuner.subprocess, "check_output", return_value="ptx"):
            device.return_value.identity.return_value = {"uuid": "test"}
            args = dict(rows=3, cols=4, repeats=1, cache_dir=d, specialize=False)
            times = {f"{s}-{t}": [1000]*7 for s in tuner.LANES for t in tuner.THREADS}
            with mock.patch.object(tuner, "measure_projections", return_value=times):
                tuner.compile_projection(**args)
            # This fake launcher leaves the output untouched. A failed
            # refresh must not replace the previously verified timings.
            with self.assertRaisesRegex(RuntimeError, "incorrect"):
                tuner.compile_projection(**args, retune=True)
            self.assertTrue(tuner.compile_projection(**args).cached)
            with self.assertRaisesRegex(RuntimeError, "incorrect"):
                tuner.compile_projection(**args, weights="FP16")
            self.assertEqual(len(list((Path(d)/"profiles").iterdir())), 1)

    def test_cuda_fusion_profiles(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device, \
                mock.patch.object(tuner.subprocess, "check_output") as compile_ptx, \
                mock.patch.object(tuner, "measure_fusion") as measure:
            gpu = device.return_value
            gpu.sm = 90
            gpu.identity.return_value = dict(name="test", uuid="first", sm=90, driver=12000)
            # Keep PTX constant across options to test the other parts of the key.
            ptx = {"activate.chpl": "apply", "pack_mma.c": "pack"}
            def kernel(cmd, **kwargs):
                return ptx.get(cmd[-1].name, "plain" if "-sactivation=NONE" in cmd else "fused")
            compile_ptx.side_effect = kernel
            def tune(rows=65, cols=32, batch=9, activation="RELU", repeats=2, **kwargs):
                return tuner.compile_residual(rows, cols, batch, activation=activation, cache_dir=d,
                                              repeats=repeats, **kwargs)

            measure.return_value = {"fused": [9000]*7, "separate": [8000]*6 + [1000000]}
            first = tune(device=2)
            device.assert_called_once_with(ordinal=2)
            self.assertFalse(first.cached)
            self.assertEqual((first.schedule, first.median_us["separate"]), ("separate", 4))
            self.assertEqual(first.separate_wins, 6)
            self.assertEqual([(k, b, t) for k, _, b, t in first.steps],
                             [("plain", 2, 128), ("apply", 5, 128)])
            self.assertEqual(first.steps[1][1], [(4, 0), 585])
            exported = Path(d)/"fusion.json"
            hit = tune(profile_out=exported)
            self.assertTrue(hit.cached)
            self.assertEqual(first.steps, hit.steps)
            self.assertEqual(first.profile_path.read_bytes(), exported.read_bytes())
            restored = tune(profile_in=exported)
            self.assertEqual(restored.steps, first.steps)
            self.assertEqual(restored.profile_path, exported)
            record = json.loads(exported.read_text())
            record["samples_ns"]["separate"][0] += 1
            exported.write_text(json.dumps(record))
            with self.assertRaisesRegex(ValueError, "checksum"):
                tune(profile_in=exported)
            tuner._save(exported, record["key"], {"fused": [9000]*7})
            with self.assertRaisesRegex(ValueError, "invalid CUDA profile timings"):
                tune(profile_in=exported)
            measure.assert_called_once()
            for args in (dict(rows=64), dict(cols=16), dict(batch=8), dict(activation="SILU"),
                         dict(packed=True), dict(weights="FP16"), dict(use_bias=False),
                         dict(use_residual=False), dict(repeats=3)):
                self.assertFalse(tune(**args).cached, args)
            ptx["pack_mma.c"] = "new packer"
            self.assertFalse(tune(packed=True).cached)
            self.assertTrue(tune().cached)
            ptx["activate.chpl"] = "new activation"
            self.assertFalse(tune().cached)
            gpu.identity.return_value["driver"] += 1
            self.assertFalse(tune().cached)
            # A faster median with five wins, a tie and a loss keeps fusion.
            measure.return_value = {"fused": [9000]*7, "separate": [8000]*5+[9000, 10000]}
            for packed in (False, True):
                noisy = tune(packed=packed, retune=True)
                self.assertEqual((noisy.schedule, noisy.separate_wins, noisy.packed), ("fused", 5, packed))
                self.assertLess(noisy.median_us["separate"], noisy.median_us["fused"])
                self.assertEqual(tune(packed=packed).steps, noisy.steps)
            measure.return_value = {"fused": [2000]*7, "separate": [2000]*7}
            fused = tune(retune=True)
            self.assertEqual(fused.schedule, "fused")
            self.assertEqual([s[0] for s in tune().steps], ["fused"])
            with self.assertRaises(TypeError):
                fused([], [])
            with self.assertRaises(TypeError):
                fused.prepare_weights([])
            # Even a checksummed snapshot must contain both candidates.
            key = json.loads(fused.profile_path.read_text())["key"]
            tuner._save(fused.profile_path, key, {"fused": [2000]*7})
            self.assertFalse(tune().cached)
            before = fused.profile_path.read_bytes()
            measure.return_value = {"fused": [1000]*7}
            with self.assertRaisesRegex(RuntimeError, "incomplete"):
                tune(retune=True)
            self.assertEqual(fused.profile_path.read_bytes(), before)
            for args in (dict(batch=0), dict(cols=2**30), dict(weights="FP32"), dict(packed=1),
                         dict(activation="NONE"), dict(use_bias="false")):
                with self.assertRaises(ValueError):
                    tune(**args)
            gpu.sm = 75
            with self.assertRaisesRegex(ValueError, "sm_80"):
                tune()

    def test_cuda_pack_trials(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        gpu, order = mock.Mock(), []
        kernels = {name: name for name, *_ in tuner.fusion_sources("RELU", "BF16", "auto")}

        def launch(steps, buffers, repeat, readback):
            name = steps[0][0]
            order.append(name)
            repeat(lambda count: self.assertEqual(count, 2))
            if name == "pack":
                buffers[-1][0] = order.count("pack")
            else:
                if name.startswith("packed-"):
                    self.assertEqual(buffers[1][0], order.count("pack"))
                buffers[-1][0] = 0  # ReLU of the negative reference dot.

        gpu.run_sequence.side_effect = launch
        with mock.patch.object(tuner, "_time_batch", side_effect=lambda *args: len(order)):
            times = tuner.measure_fusion(gpu, kernels, 1, 1, 1, "BF16", "RELU", 2)
        self.assertEqual(set(times), tuner.LAYOUT_SAMPLES)
        for i in range(tuner.TRIALS):
            self.assertEqual(times["pack"][i], 5*i+1)
            self.assertEqual(sorted(t[i] for t in times.values()), list(range(5*i+1, 5*i+6)))

    def test_cuda_weight_reuse(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device, \
                mock.patch.object(tuner, "measure_fusion") as measure, \
                mock.patch.object(tuner.subprocess, "check_output") as compile_ptx:
            gpu = device.return_value
            gpu.sm = 90
            gpu.identity.return_value = {"uuid": "test"}
            packer = "pack"

            def kernel(cmd, **kwargs):
                if cmd[-1].name == "pack_mma.c":
                    return packer
                if cmd[-1].name == "activate.chpl":
                    return "apply"
                layout = "packed" if "--gpu-tensor-cores=packed" in cmd else "row"
                return layout + ("-plain" if "-sactivation=NONE" in cmd else "-fused")

            compile_ptx.side_effect = kernel
            def tune(uses, **kwargs):
                return tuner.compile_residual(65, 32, 9, activation="RELU", cache_dir=d,
                                              repeats=2, weight_uses=uses, **kwargs)

            # Two calls per sample. Packing costs 9 us and saves 3 us per projection.
            times = {"row_major-fused": [22000]*7, "row_major-separate": [20000]*7,
                     "packed-fused": [14000]*7, "packed-separate": [16000]*7,
                     "pack": [18000]*6 + [1000000]}
            measure.return_value = times
            single = tune(1)
            self.assertFalse(single.cached)
            self.assertEqual((single.layout, single.schedule), ("row_major", "separate"))
            self.assertEqual([s[0] for s in single.steps], ["row-plain", "apply"])
            self.assertIsNone(single.pack_ptx)
            self.assertEqual(single.comparison.pack_us, 9)
            self.assertEqual(single.comparison.estimated_us, {"row_major": 10, "packed": 16})
            self.assertEqual(single.comparison.min_packed_uses, 4)
            self.assertFalse(tune(3).packed)  # Equal cost keeps row-major.
            reused = tune(4)
            self.assertTrue(reused.cached)
            self.assertEqual(reused.profile_path, single.profile_path)
            self.assertEqual((reused.layout, reused.schedule), ("packed", "fused"))
            self.assertEqual((reused.ptx, reused.pack_ptx), ("packed-fused", "pack"))
            self.assertEqual(reused.comparison.estimated_us["packed"], 9.25)
            self.assertEqual(reused.comparison.packed_wins, 6)
            self.assertEqual(reused.median_us, {"fused": 7, "separate": 8})
            # An explicitly supplied older profile remains usable without a probe.
            legacy = Path(d)/"old-layout.json"
            key = json.loads(single.profile_path.read_text())["key"]
            self.assertEqual(key["version"], 4)
            tuner._save(legacy, dict(key, version=3), times)
            self.assertEqual(tune(4, profile_in=legacy).steps, reused.steps)
            measure.assert_called_once()

            # Five wins at four uses. The sixth packing charge ties, so a
            # fifth use is needed. Changing uses reuses the same trials.
            slow = dict(times, pack=[18000]*5+[24000, 1000000])
            measure.return_value = slow
            noisy = tune(4, retune=True)
            self.assertEqual(noisy.layout, "row_major")
            self.assertEqual(noisy.comparison.median_min_packed_uses, 4)
            self.assertEqual(noisy.comparison.min_packed_uses, 5)
            self.assertEqual(noisy.comparison.packed_wins, 5)
            self.assertTrue(tune(5).packed)
            self.assertEqual(measure.call_count, 2)
            # Old profiles lack paired pack times. Charge their median in each trial.
            tuner._save(legacy, dict(key, version=3), slow)
            self.assertTrue(tune(4, profile_in=legacy).packed)

            # Compare the selected activation paths, never the faster but
            # inconsistent split kernel. Two losses prevent packing forever.
            measure.return_value = {**times, "packed-separate": [9000]*5+[22000]*2,
                                    "packed-fused": [14000]*5+[20000, 21000]}
            unstable = tune(2**64-1, retune=True)
            self.assertEqual(unstable.comparison.schedules, {"row_major": "separate", "packed": "fused"})
            self.assertEqual(unstable.comparison.packed_wins, 5)
            self.assertIsNone(unstable.comparison.min_packed_uses)
            self.assertEqual(unstable.comparison.median_min_packed_uses, 4)
            self.assertEqual(unstable.layout, "row_major")

            # Neither a partial retune nor an invalid profile can select a layout.
            measure.return_value = {k: v for k, v in times.items() if k != "pack"}
            with self.assertRaisesRegex(RuntimeError, "incomplete"):
                tune(4, retune=True)
            self.assertTrue(tune(4).cached)
            times["row_major-fused"] = [12000]*7
            measure.return_value = times
            refreshed = tune(1000, retune=True)
            self.assertIsNone(refreshed.comparison.min_packed_uses)
            self.assertEqual(refreshed.ptx, "row-fused")
            packer = "updated packer"
            self.assertFalse(tune(1).cached)
            for bad in (0, -1, 1.5, True):
                with self.assertRaises(ValueError):
                    tune(bad)
            with self.assertRaises(ValueError):
                tune(1, packed=True)

    def test_cuda_package(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device, \
                mock.patch.object(tuner, "measure_projections") as vector, \
                mock.patch.object(tuner, "measure_fusion") as fusion, \
                mock.patch.object(tuner.subprocess, "check_output") as compile_ptx:
            gpu = device.return_value
            gpu.sm = 90
            gpu.identity.return_value = dict(uuid="test", driver=12000)
            compile_ptx.side_effect = lambda cmd, **kw: " ".join(map(str, cmd[-4:]))
            vector.return_value = {name: [5000]*7 for name in tuner._vector_samples(tuner.vector_sources(8))}
            vector.return_value["warp-128"] = [1000]*7
            fusion.return_value = {name: [5000]*7 for name in tuner.LAYOUT_SAMPLES}
            fusion.return_value["packed-separate"] = [2000]*7
            path = Path(d)/"deployment.json"
            with tempfile.TemporaryDirectory() as cache:
                up = tuner.compile_projection(16, 8, weights="BF16", cache_dir=cache)
                down = tuner.compile_residual(8, 16, 1, use_bias=False, activation="RELU",
                                              weight_uses=10, cache_dir=cache)
            # The cache is gone and the original source files need never be read again.
            compile_ptx.side_effect = vector.side_effect = fusion.side_effect = AssertionError("unexpected probe")
            tuner.save_package(path, up, down, up)
            original = path.read_bytes()
            bundle = tuner.load_package(path, device=2)
            device.assert_called_with(ordinal=2)
            self.assertIsNone(bundle.graph_count)
            with self.assertRaisesRegex(ValueError, "no graph"):
                bundle.graph(3)
            for saved, loaded in zip((up, down, up), bundle.plans):
                self.assertEqual(loaded.steps, saved.steps)
                self.assertEqual(loaded.median_us, saved.median_us)
                self.assertEqual(loaded.profile_path, path)
                self.assertTrue(loaded.cached)
            self.assertEqual(bundle.plans[1].comparison, down.comparison)
            self.assertEqual(bundle.plans[1].pack_ptx, down.pack_ptx)
            self.assertEqual((down.layout, down.schedule), ("packed", "separate"))
            binaries = json.loads(original)["package"]["ptx"]
            self.assertEqual(set(binaries.values()), {up.ptx, down.ptx, down.pack_ptx, down.activation_ptx})
            self.assertEqual(len(binaries), 4)
            tuner.save_package(path, *bundle.plans)
            self.assertEqual(original, path.read_bytes())
            gpu.identity.return_value = dict(uuid="other", driver=12000)
            with self.assertRaisesRegex(ValueError, "gpu"):
                tuner.load_package(path)
            gpu.identity.return_value = dict(uuid="test", driver=12000)

            def reject(change, reason, checksum=True):
                record = json.loads(original)
                change(record["package"])
                if checksum:
                    record["checksum"] = tuner._digest(record["package"])
                path.write_text(json.dumps(record))
                with self.assertRaisesRegex(ValueError, reason):
                    tuner.load_package(path)

            reject(lambda data: data["plans"].pop(), "checksum", False)
            reject(lambda data: data.update(format="unknown"), "format")
            reject(lambda data: data["ptx"].popitem(), "missing selected")
            digest = next(iter(binaries))
            reject(lambda data: data["ptx"].update({digest: "corrupted"}), "digest")
            reject(lambda data: data["plans"][1]["samples_ns"]["pack"].pop(), "timings")
            reject(lambda data: data["plans"][1]["key"].update(rows=-1), "positive")
            reject(lambda data: data["plans"][0]["key"].update(threads=[8]), "threads")
            gpu.session.assert_not_called()

    def test_cuda_fusion_cli(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        # Use the real compiler to check each exported PTX, even on a CPU-only host.
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device, \
                mock.patch.object(tuner, "measure_fusion") as measure:
            device.return_value.sm = 90
            device.return_value.identity.return_value = {"name": "test", "uuid": "test"}
            args = ["project_cuda", "--rows", "65", "--cols", "32", "--activation", "SILU",
                    "--cache-dir", d, "-o", str(Path(d)/"out.ptx")]
            def invoke(*extra):
                with mock.patch.object(sys, "argv", [*args, *extra]), mock.patch("builtins.print") as out:
                    tuner.main()
                return json.loads(out.call_args.args[0])

            measure.return_value = {"fused": [9000]*7, "separate": [1000]*7}
            split = invoke("--packed", "--batch", "11", "--no-bias")
            self.assertEqual(split["schedule"], "separate")
            self.assertEqual(split["layout"], "packed")
            self.assertEqual(split["weights"], "BF16")
            self.assertFalse(split["use_bias"])
            self.assertEqual([s["blocks"] for s in split["launches"]], [2, 6])
            self.assertEqual(split["prepare"]["blocks"], 3)
            self.assertIn(".entry cf_k_0", Path(split["prepare"]["ptx"]).read_text())
            projection, apply = (Path(s["ptx"]).read_text() for s in split["launches"])
            self.assertIn("mma.sync", projection)
            self.assertNotIn("ex2.approx", projection)
            self.assertIn("ex2.approx", apply)
            measure.reset_mock()
            package = Path(d)/"packed.json"
            imported = invoke("--packed", "--batch", "11", "--no-bias", "--profile-in", split["profile"],
                              "--package-out", str(package))
            self.assertTrue(imported["cached"])
            self.assertEqual(imported["launches"], split["launches"])
            plan, = tuner.load_package(imported["package"]).plans
            self.assertEqual((plan.ptx, plan.activation_ptx), (projection, apply))
            self.assertEqual(plan.pack_ptx, Path(split["prepare"]["ptx"]).read_text())
            with mock.patch.object(sys, "stderr"), self.assertRaises(SystemExit):
                invoke("--package-out", split["launches"][0]["ptx"])
            with mock.patch.object(sys, "stderr"), self.assertRaises(SystemExit):
                invoke("--packed", "--profile-in", split["prepare"]["ptx"])
            measure.assert_not_called()
            measure.return_value = {"fused": [1000]*7, "separate": [2000]*7}
            fused = invoke("--weights", "FP16")
            self.assertEqual(fused["batch"], 8)
            self.assertEqual(fused["schedule"], "fused")
            self.assertEqual(len(fused["launches"]), 1)
            self.assertNotIn("prepare", fused)
            self.assertIn("ex2.approx", Path(fused["launches"][0]["ptx"]).read_text())
            with mock.patch.object(sys, "stderr"), self.assertRaises(SystemExit):
                invoke("--packed", "--profile-out", split["prepare"]["ptx"])
            self.assertIn(".entry cf_k_0", Path(split["prepare"]["ptx"]).read_text())

            measure.return_value = {"row_major-fused": [640000]*7, "row_major-separate": [768000]*7,
                                    "packed-fused": [512000]*7, "packed-separate": [384000]*7,
                                    "pack": [512000]*7}
            auto = str(Path(d)/"auto.ptx")
            once = invoke("-o", auto, "--weight-uses", "1")
            self.assertEqual(once["layout"], "row_major")
            self.assertEqual(once["separate_wins"], 0)
            self.assertEqual(once["comparison"], dict(weight_uses=1, min_packed_uses=3, pack_us=8,
                                                      median_min_packed_uses=3, packed_wins=0,
                                                      schedules={"row_major": "fused", "packed": "separate"},
                                                      estimated_us={"row_major": 10, "packed": 14}))
            self.assertNotIn("prepare", once)
            self.assertFalse(Path(d, "auto.pack.ptx").exists())
            many = invoke("-o", auto, "--weight-uses", "4")
            self.assertTrue(many["cached"])
            self.assertEqual((many["layout"], many["schedule"]), ("packed", "separate"))
            self.assertEqual((many["separate_wins"], many["comparison"]["packed_wins"]), (7, 7))
            self.assertEqual(many["comparison"]["estimated_us"]["packed"], 8)
            self.assertEqual(len(many["launches"]), 2)
            self.assertIn(".entry cf_k_0", Path(many["prepare"]["ptx"]).read_text())
            self.assertIn("ld.global.b64", Path(auto).read_text())
            with mock.patch.object(sys, "stderr"), self.assertRaises(SystemExit):
                invoke("--packed", "--weight-uses", "4")

    def test_cuda_fusion_rejects_bad_results(self):
        with mock.patch.object(sys, "path", [str(EXAMPLES), *sys.path]):
            import project_cuda as tuner
        with tempfile.TemporaryDirectory() as d, mock.patch.object(tuner, "Device") as device:
            gpu = device.return_value
            gpu.sm = 90
            gpu.identity.return_value = {"uuid": "test"}
            args = dict(rows=1, cols=1, batch=1, activation="RELU", repeats=1, cache_dir=d)
            # The reference dot is negative. The first path is correct and the
            # second skips the activation. No profile may be published.
            def launch(steps, buffers, repeat, readback):
                buffers[-1][0] = 0 if len(steps) == 1 else -1
                repeat(lambda count: None)
            gpu.run_sequence.side_effect = launch
            with self.assertRaisesRegex(RuntimeError, "incorrect separate"):
                tuner.compile_residual(**args)
            self.assertFalse(list((Path(d)/"fusion").iterdir()))

    def test_mlx_config_arguments(self):
        # Use the real compiler on non-Apple hosts, stopping at MLX registration.
        spec = importlib.util.spec_from_file_location("cfabric_mlx", ROOT / "runtime/python/cfabric_mlx.py")
        adapter = importlib.util.module_from_spec(spec)
        mlx = mock.MagicMock()
        with mock.patch.dict(sys.modules, {"mlx": mlx, "mlx.core": mlx.core}):
            spec.loader.exec_module(adapter)
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / "kernel.chpl"
            src.write_text((EXAMPLES / "project_residual.chpl").read_text())
            cache = Path(d) / "metal"
            def register():
                adapter.compile_kernel(src, "project_residual", module_dirs=[EXAMPLES], cache_dir=cache,
                                       config={"weightFormat": "FP16", "useBias": False},
                                       shapes={"bias": ("rows",), "skip": ("batch", "rows")})
                return mlx.core.fast.metal_kernel.call_args.kwargs["header"]
            header = register()
            entry, = cache.iterdir()
            stamp = entry.stat().st_ino
            self.assertEqual(register(), header)
            self.assertEqual(entry.stat().st_ino, stamp)
            self.assertIn("// cf_arg in w f16", header)
            self.assertIn("// cf_matrix x w batch cols", header)

    def test_specialized_projections(self):
        # Declarations change the numbering of Metal temporaries. Compare
        # their uses consistently, keeping instruction and binding text intact.
        def normalize(msl):
            names = {}
            return re.sub(r"\b(v|count)\d+\b",
                          lambda m: names.setdefault(m[0], m[1] + str(len(names))), msl)

        for fmt, suffix in [("FP32", ""), ("BF16", "_bf16"), ("FP16", "_fp16")]:
            for target in ("cuda", "metal"):
                flags = ["--gpu=" + target, "--gpu-auto-loop"]
                direct = run(*flags, REFERENCE / f"project{suffix}.chpl")
                result = run(*flags, "-sweightFormat=" + fmt, EXAMPLES / "project.chpl")
                self.assertEqual(direct.returncode, 0, direct.stderr)
                self.assertEqual(result.returncode, 0, result.stderr)
                if target == "metal":
                    self.assertEqual(normalize(result.stdout), normalize(direct.stdout))
                else:
                    self.assertEqual(result.stdout, direct.stdout)
        formats = {"FP32": "f32", "FP16": "f16", "BF16": "bf16"}
        for x, xd in formats.items():
            for w, wd in formats.items():
                result = run("--gpu=metal", "--gpu-auto-loop", "-sinputFormat=" + x,
                             "-sweightFormat=" + w, EXAMPLES / "project_batch.chpl")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("// cf_arg in x " + xd, result.stdout)
                self.assertIn("// cf_arg in w " + wd, result.stdout)
                self.assertIn("// cf_simdgroup_matrix 8 8 8", result.stdout)
        result = run("-sweightFormat=999", "--gpu=metal", "--gpu-auto-loop", EXAMPLES / "project.chpl")
        self.assertNotEqual(result.returncode, 0)

    def test_gpu_cache(self):
        src = EXAMPLES / "project.chpl"
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            cache = root / "kernels"
            opts = ["--gpu-cache=" + str(cache), "--gpu-auto-loop"]
            for backend in ("cuda", "metal", "hip"):
                flags = ["--gpu=" + backend, *opts]
                fresh = run(*flags, src)
                hit = run(*flags, src)
                self.assertEqual(fresh.returncode, 0, fresh.stderr)
                self.assertIn("cache miss", fresh.stderr)
                self.assertIn("cache hit", hit.stderr)
                self.assertTrue(fresh.stdout)
                self.assertEqual(fresh.stdout, hit.stdout)
                self.assertEqual(fresh.stdout, run(flags[0], "--gpu-auto-loop", src).stdout)
            self.assertEqual(len(list(cache.iterdir())), 3)
            cuda = ["--gpu=cuda", *opts]
            for flag in ("-sweightFormat=BF16", "--gpu-sm=110a", "--gpu-inline-args", "--gpu-schedule=auto"):
                result = run(*cuda, flag, src)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("cache miss", result.stderr)
                self.assertEqual(result.stdout, run("--gpu=cuda", "--gpu-auto-loop", flag, src).stdout)
            a, b = root / "first.ptx", root / "second.ptx"
            first = run(*cuda, "-o", a, src)
            second = run(*cuda, "-o", b, src)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertIn("cache hit", second.stderr)
            self.assertEqual(a.read_bytes(), b.read_bytes())
            for flag in ("--safe", "--netlist"):
                result = run(*cuda, flag, src)
                self.assertEqual(result.returncode, 0, result.stderr[:300])
                self.assertIn("cache bypassed", result.stderr)
                if flag == "--netlist":
                    self.assertIn("=== IP Core:", result.stderr)
            # A different compiler executable gets a separate entry.
            copy = shutil.copy2(CF, root / "cfabric")
            for status in ("miss", "hit"):
                result = subprocess.run([copy, *cuda, src], check=True, capture_output=True,
                                        text=True, timeout=20)
                self.assertIn("cache " + status, result.stderr)

    def test_gpu_cache_dependencies(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            cache, modules = root / "cache", root / "lib"
            modules.mkdir()
            sizes = modules / "Sizes.chpl"
            sizes.write_text("param n = 1;")
            (modules / "Config.chpl").write_text("use Sizes; param scale = n;")
            src = root / "kernel.chpl"
            src.write_text("""use CTypes; use Config;
                export proc scaleBy(x: c_ptrConst(real(32)), y: c_ptr(real(32)), rows: int(32)) {
                    forall i in 0..<rows do y[i] = x[i] * (scale:real(32));
                }""")
            opts = ["--gpu=cuda", "--gpu-auto-loop", "-M", modules, "--gpu-cache=" + str(cache), src]
            def compile_miss():
                fresh = run(*opts)
                self.assertEqual(fresh.returncode, 0, fresh.stderr)
                self.assertIn("cache miss", fresh.stderr)
                self.assertIn("cache hit", run(*opts).stderr)
                return fresh.stdout
            first = compile_miss()
            sizes.write_text("param n = 2;")
            second = compile_miss()
            self.assertNotEqual(first, second)
            (root / "Sizes.chpl").write_text("param n = 3;")
            third = compile_miss()
            self.assertNotEqual(second, third)
            src.write_text(src.read_text().replace("x[i] *", "x[i] +"))
            self.assertNotEqual(third, compile_miss())
            count = len(list(cache.iterdir()))
            src.write_text("use Missing;")
            self.assertNotEqual(run(*opts).returncode, 0)
            self.assertEqual(len(list(cache.iterdir())), count)

    def test_gpu_cache_recovery(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            cache = root / "cache"
            opts = ["--gpu=cuda", "--gpu-auto-loop", "--gpu-cache=" + str(cache),
                    EXAMPLES / "project.chpl"]
            jobs = [subprocess.Popen([CF, *opts], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                    for _ in range(4)]
            expected = run(opts[0], opts[1], opts[-1]).stdout.encode()
            for job in jobs:
                output, err = job.communicate(timeout=20)
                self.assertEqual(job.returncode, 0, err)
                self.assertEqual(output, expected)
            entry, = cache.iterdir()
            original = entry.read_bytes()
            for bad in (original[:20], original[:-1] + b"!"):
                entry.write_bytes(bad)
                result = run(*opts)
                self.assertIn("cache miss", result.stderr)
                self.assertEqual(result.stdout.encode(), expected)
                self.assertEqual(entry.read_bytes(), original)
            result = run(*opts[:2], "--gpu-cache=" + str(entry), opts[-1])
            self.assertIn("cache unavailable", result.stderr)
            self.assertEqual(result.stdout.encode(), expected)

    def test_cuda_schedule(self):
        opts = ["--gpu=cuda", "--gpu-auto-loop"]
        src = EXAMPLES / "project.chpl"
        for fmt, limit in (("FP32", 16), ("BF16", 32), ("FP16", 32)):
            flags = [*opts, "-sweightFormat=" + fmt]
            for n in (limit, limit + 1):
                fixed = [*flags, f"-sfixedCols={n}"]
                auto = run(*fixed, "--gpu-schedule=auto", src)
                self.assertEqual(auto.returncode, 0, auto.stderr)
                forced = "thread" if n <= limit else "warp"
                if n <= limit:
                    self.assertEqual(auto.stdout, run(*fixed, "--gpu-schedule=" + forced, src).stdout)
                else:
                    self.assertIn("16384", auto.stdout)
                self.assertEqual("shfl.sync" in auto.stdout, n > limit)
            self.assertEqual(run(*flags, src).stdout, run(*flags, "--gpu-schedule=warp", src).stdout)
            for width in ("int(32)", "int(64)"):
                dynamic = run(*flags, "--gpu-schedule=auto", "-sColumnCount=" + width, src)
                self.assertEqual(dynamic.returncode, 0, dynamic.stderr)
                self.assertIn("shfl.sync", dynamic.stdout)
                self.assertIn(f", {limit};", dynamic.stdout.split("%laneid")[0])
        # A local bound has no value before entering the grid loop.
        local = (REFERENCE / "project.chpl").read_text().replace(
            "y[row] =", "const end = cols; y[row] =").replace("0..<cols", "0..<end")
        for source in ([EXAMPLES / "project_batch.chpl"], ["--lang=chapel", "-e", local]):
            normal = run(*opts, *source)
            self.assertEqual(normal.returncode, 0, normal.stderr)
            self.assertEqual(normal.stdout, run(*opts, "--gpu-schedule=auto", *source).stdout)
        for args in ([*opts, "--gpu-schedule=other"], ["--gpu=metal", "--gpu-auto-loop", "--gpu-schedule=auto"],
                     ["--gpu=cuda", "--gpu-schedule=auto"], [*opts, "--gpu-schedule=thread", "--gpu-tensor-cores"]):
            bad = run(*args, src)
            self.assertNotEqual(bad.returncode, 0)
            self.assertIn("--gpu-schedule", bad.stderr)

    def test_unrolled_projection(self):
        opts = ["--gpu=metal", "--gpu-auto-loop", "-sinputFormat=FP16", "-sweightFormat=BF16"]
        src = EXAMPLES / "project.chpl"
        result = run(*opts, "-sfixedCols=8", "-sunroll", src)
        self.assertEqual(result.returncode, 0, result.stderr)
        for marker in ("// cf_grid rows 1", "// cf_arg in x f16", "// cf_arg in w bf16"):
            self.assertIn(marker, result.stdout)
        self.assertNotIn("simd_sum(", result.stdout)
        # Without a compile-time width keep the runtime bound.
        dynamic = run(*opts, "-sunroll", src)
        self.assertEqual(dynamic.returncode, 0, dynamic.stderr)
        self.assertEqual(dynamic.stdout, run(*opts, src).stdout)

    def test_cuda_bf16_projection(self):
        src = REFERENCE / "project_bf16.chpl"
        result = run("--gpu=cuda", "--gpu-auto-loop", src)
        self.assertEqual(result.returncode, 0, result.stderr)
        for op in ("ld.global.u16", "shl.b32", "fma.rn.f32", "shfl.sync.bfly"):
            self.assertIn(op, result.stdout)
        self.assertNotIn(".local", result.stdout)
        code = src.read_text()
        for bad in (code.replace("bits: uint(16)", "bits: uint(32)"),
                    code.replace("c_ptrConst(uint(16))", "c_ptrConst(int(32))"),
                    code.replace("__builtin_cfabric_bf16(w[base + i])", "w[base + i]"),
                    code.replace("real(32);", "real(64);")):
            result = run("--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e", bad)
            self.assertNotEqual(result.returncode, 0, bad)

    def test_matrix_epilogue(self):
        src = EXAMPLES / "project_residual.chpl"
        code = src.read_text()
        for flags in ([], ["-suseResidual=false"], ["-suseBias=false"],
                      ["-suseResidual=false", "-suseBias=false"]):
            for target in ("metal", "cuda"):
                result = run("--gpu=" + target, "--gpu-auto-loop", *flags, src)
                self.assertEqual(result.returncode, 0, result.stderr)
                if target == "metal":
                    self.assertIn(" = ch_t + t;", result.stdout)
                    self.assertIn("float value = simd_sum(", result.stdout)
                    self.assertNotIn("cf_simdgroup_matrix", result.stdout)
            for kind in ("NONE", "RELU", "SILU"):
                result = run("--gpu=metal", "--gpu-auto-loop", *flags, "-sactivation=" + kind, src)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual("metal::max(" in result.stdout, kind == "RELU")
                self.assertEqual("metal::exp(" in result.stdout, kind == "SILU")
                for arg, setting in (("bias", "useBias"), ("skip", "useResidual")):
                    name = re.search(r"// cf_arg in " + arg + r" f32\ndevice const float \*(v\d+)", result.stdout)
                    self.assertIsNotNone(name)
                    self.assertEqual(name[1] + "[" in result.stdout, "-s" + setting + "=false" not in flags)
        for invalid in ("OTHER", "3"):
            result = run("--gpu=cuda", "--gpu-auto-loop", "-sactivation=" + invalid, src)
            self.assertNotEqual(result.returncode, 0)
        for bad in (code.replace("bias[row]", "bias[t]"),
                    code.replace("skip[t*rows", "skip[t*cols"),
                    code.replace("skip[t*rows", "y[t*rows"),
                    code.replace("const sum", "var sum"),
                    code.replace("sum + bias", "sum * bias")):
            result = run("--gpu=metal", "--gpu-auto-loop", "-M", EXAMPLES, "--lang=chapel", "-e", bad)
            self.assertNotEqual(result.returncode, 0, bad)

    def test_matrix_activation(self):
        code = """
            use CTypes; use Math;
            export proc fused(x: c_ptrConst(real(32)), w: c_ptrConst(real(32)),
                              bias: c_ptrConst(real(32)), skip: c_ptrConst(real(32)),
                              y: c_ptr(real(32)), rows: int(32), cols: int(32), batch: int(32)) {
                forall row in 0..<rows {
                    foreach t in 0..<batch {
                        const sum = + reduce [i in 0..<cols] (x[t*cols+i] * w[row*cols+i]);
                        const biased = sum + bias[row];
                        const z = biased + skip[t*rows+row];
                        y[t*rows+row] = z / (1.0:real(32) + exp(-z));
                    }
                }
            }
        """
        for target, marker in (("cuda", "ex2.approx.f32"), ("hip", "expf("), ("metal", "metal::exp(")):
            result = run("--gpu=" + target, "--gpu-auto-loop", "--lang=chapel", "-e", code)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(marker, result.stdout)
            if target == "metal":
                # Four tile widths and the scalar fallback each need both locals.
                self.assertEqual(result.stdout.count(marker), 5)
                self.assertEqual(result.stdout.count(" = value;"), 4)
        for bad in (code.replace("const z", "var z"),
                    code.replace("biased + skip", "sum + skip"),
                    code.replace("exp(-z)", "exp(-y[t*rows+row])"),
                    code.replace("exp(-z)", "exp(-bias[t])"),
                    code.replace("z / (1.0:real(32) + exp(-z))", "0.0:real(32)")):
            result = run("--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e", bad)
            self.assertNotEqual(result.returncode, 0, bad)
            self.assertIn("forall", result.stderr)

    def test_batch_projection(self):
        src = ROOT / "examples/chapel/project_batch.chpl"
        code = src.read_text()
        result = run("--gpu=metal", "--gpu-auto-loop", src)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.count("uint2 ch_bits = as_type<uint2>(ch_w[ulong(r) * ch_cols + k])"), 4)
        self.assertEqual(result.stdout.count("uint4(ch_bits << 16, ch_bits & 0xffff0000u)).xzyw"), 4)
        for width in range(1, 5):
            self.assertIn(f"ch_acc[ch_tile][{width}]", result.stdout)
            self.assertIn(f"float4 x[{width}]", result.stdout)
            self.assertIn(f"t < {width}; t++) ch_acc[r][t]", result.stdout)
        for marker in ("// cf_matrix x w batch cols", "simd_sum(",
                       "+= ch_width", "ch_end + base + r", "ch_t += ch_stride",
                       "ch_first %= ch_rows", "ch_step % ch_rows == 0",
                       "(ch_rows & 3) == 0", "ch_strip % ch_blocks",
                       "(ch_strip / ch_blocks) * 4", "ch_stride = ch_blocks * 4",
                       "ch_t * ch_cols", "(ch_t + t) * ch_end", "cf_simdgroup_matrix 8 8 8",
                       "defined(CFABRIC_SIMDGROUP_MATRIX)", "__METAL_VERSION__ >= 310",
                       "simdgroup_float8x8 a0", "simdgroup_bfloat8x8 b0",
                       "simdgroup_multiply_accumulate(c10, a1, b0, c10)",
                       "simdgroup_store(c11", "ulong2(0), true", "ch_start = ("):
            self.assertIn(marker, result.stdout)
        fp16 = run("--gpu=metal", "--gpu-auto-loop", "-sweightFormat=FP16", src)
        self.assertEqual(fp16.returncode, 0, fp16.stderr)
        self.assertNotIn("ch_bits", fp16.stdout)
        self.assertIn("simdgroup_half8x8 b0", fp16.stdout)
        self.assertIn("__METAL_VERSION__ >= 230", fp16.stdout)
        self.assertNotIn("simdgroup_bfloat8x8", fp16.stdout)
        for bad in (code.replace("t*rows", "t*cols"),
                    code.replace("t*cols", "row*cols"),
                    code.replace("row*cols", "row*batch"),
                    code.replace("foreach", "for"),
                    code.replace("0..<batch", "1..batch"),
                    code.replace("x[t*cols", "y[t*cols")):
            result = run("--gpu=metal", "--gpu-auto-loop", "-M", EXAMPLES, "--lang=chapel", "-e", bad)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("forall", result.stderr)

    @unittest.skipUnless(platform.machine() in ("arm64", "aarch64"), "requires ARM64")
    def test_native_batch_offsets(self):
        src = ROOT / "examples/chapel/project_batch.chpl"
        with tempfile.TemporaryDirectory() as d:
            obj = Path(d) / "batch.o"
            test = obj.with_suffix(".c")
            test.write_text("""
                extern void project_batch(const float *, const unsigned short *, float *, int, int, int);
                int main(void) {
                    unsigned short w[7*129+1];
                    float x[4*129+1], y[4*7+1];
                    for (int i=0;i<7*129+1;i++) w[i]=0x3f00+(i%17)*8;
                    for (int i=0;i<4*129+1;i++) x[i]=(i%13-6)*.125f;
                    y[28]=-123;
                    for (int k=0;k<=129;k++) {
                        project_batch(x+1,w+1,y,7,k,4);
                        for (int t=0;t<4;t++) for (int r=0;r<7;r++) {
                            float sum=0;
                            for (int i=0;i<k;i++) {
                                union { unsigned u; float f; } a={.u=(unsigned)w[1+r*k+i]<<16};
                                sum+=a.f*x[1+t*k+i];
                            }
                            if (y[t*7+r]!=sum) return 1;
                        }
                        if (y[28]!=-123) return 1;
                    }
                    return 0;
                }
            """)
            for flags in ([], ["--no-simd"]):
                result = run(*flags, "--netlist", "-c", "-o", obj, src)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual("VBF16_F32" in result.stderr, not flags)
                exe = obj.with_suffix("")
                subprocess.run(["cc", "-O2", test, obj, "-o", exe], check=True)
                subprocess.run([exe], check=True, timeout=10)

    def test_foreach(self):
        self.check("const D = {0..<9}; var x: [D] int; foreach i in D do x[i] = i*i; writeln(+ reduce x);", "204")
        src = REFERENCE / "project_bf16.chpl"
        code = src.read_text().replace("forall ", "foreach ")
        self.assertIn("foreach ", code)
        for target, marker in (("metal", "cf_row_tile 4"), ("cuda", "shfl.sync")):
            result = run("--gpu=" + target, "--gpu-auto-loop", "--lang=chapel", "-e", code)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(marker, result.stdout)
        serial = code.replace("foreach ", "for ")
        self.assertNotEqual(run("--gpu=metal", "--gpu-auto-loop", "--lang=chapel",
                                "-e", serial).returncode, 0)

    def test_metal_vector_dot(self):
        for fmt in ("", "_bf16", "_fp16"):
            src = REFERENCE / f"project{fmt}.chpl"
            result = run("--gpu=metal", "--gpu-auto-loop", src)
            self.assertEqual(result.returncode, 0, result.stderr)
            for op in ("// cf_row_tile 4 cols", "ch_acc[ch_tile]", "packed_float4", "dot(float4(", "& 3) == 0", "+= ch_width", "simd_sum("):
                self.assertIn(op, result.stdout)
            if fmt == "_bf16":
                self.assertIn("uint2 ch_bits = as_type<uint2>(ch_w[j])", result.stdout)
                self.assertIn("uint4(ch_bits << 16, ch_bits & 0xffff0000u)).xzyw", result.stdout)
                self.assertIn("as_type<float4>(uint4(ch_w[j]) << 16)", result.stdout)
            else:
                self.assertNotIn("ch_bits", result.stdout)
            stride = src.read_text().replace("base + i", "base + i * 2")
            result = run("--gpu=metal", "--gpu-auto-loop", "--lang=chapel", "-e", stride)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotIn("dot(float4(", result.stdout)

    def test_shared_packed_vector(self):
        for fmt in ("bf16", "fp16"):
            src = REFERENCE / f"project_{fmt}.chpl"
            code = src.read_text().replace("x[i]", "x[base + i]").replace("w[base + i]", "w[i]")
            code = code.replace(f"x[base + i] * __builtin_cfabric_{fmt}(w[i])",
                                f"__builtin_cfabric_{fmt}(w[i]) * x[base + i]")
            result = run("--gpu=metal", "--gpu-auto-loop", "--lang=chapel", "-e", code)
            self.assertEqual(result.returncode, 0, result.stderr)
            for op in ("packed_ushort4 *ch_x", "packed_float4 *ch_w", "ch_acc[ch_tile]", "ch_x[k]",
                       "device const ushort4 *ch_x", "device const float4 *ch_w", "& 7) == 0", "& 15) == 0"):
                self.assertIn(op, result.stdout)

    @unittest.skipUnless(platform.machine() in ("arm64", "aarch64"), "requires ARM64")
    def test_packed_left_native(self):
        src = REFERENCE / "project_bf16.chpl"
        code = src.read_text().replace("x[i] * __builtin_cfabric_bf16(w[base + i])",
                                       "__builtin_cfabric_bf16(w[i]) * x[base + i]")
        with tempfile.TemporaryDirectory() as d:
            obj = Path(d) / "dot.o"
            test = obj.with_suffix(".c")
            test.write_text("""
                extern void project(const float *, const unsigned short *, float *, int, int);
                int main(void) {
                    unsigned short w[130];
                    float x[517], y[4];
                    for (int i=0;i<130;i++) w[i]=0x3f00+(i%17)*8;
                    for (int i=0;i<517;i++) x[i]=(i%13-6)*.125f;
                    for (int n=0;n<=129;n++) {
                        project(x+1,w+1,y,4,n);
                        for (int r=0;r<4;r++) {
                            float sum=0;
                            for (int i=0;i<n;i++) {
                                union { unsigned u; float f; } v={(unsigned)w[i+1]<<16};
                                sum+=x[1+r*n+i]*v.f;
                            }
                            if (sum!=y[r]) return 1;
                        }
                    }
                    return 0;
                }
            """)
            for flags in ([], ["--no-simd"]):
                result = run(*flags, "--lang=chapel", "--netlist", "-c", "-o", obj, "-e", code)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual("VBF16_F32" in result.stderr, not flags)
                self.assertIn("BITS_F32", result.stderr)
                exe = obj.with_suffix("")
                subprocess.run(["cc", "-O2", test, obj, "-o", exe], check=True)
                subprocess.run([exe], check=True, timeout=10)

    def test_packed_rows(self):
        for fmt, convert in (("fp16", "cvt.f32.f16"), ("bf16", "shl.b32")):
            src = EXAMPLES / "project.chpl"
            flag = "-sweightFormat=" + fmt.upper()
            ptx = run(flag, "--gpu=cuda", "--gpu-auto-loop", src)
            self.assertEqual(ptx.returncode, 0, ptx.stderr)
            for op in (convert, "ld.global.u16", "shfl.sync.bfly"):
                self.assertIn(op, ptx.stdout)
            msl = run(flag, "--gpu=metal", "--gpu-auto-loop", src)
            self.assertEqual(msl.returncode, 0, msl.stderr)
            self.assertIn("simd_sum(", msl.stdout)
            self.assertIn("as_type<half>" if fmt == "fp16" else "<< 16", msl.stdout)
            if platform.machine() not in ("arm64", "aarch64"):
                continue
            with tempfile.TemporaryDirectory() as d:
                obj = Path(d) / "project.o"
                exe = Path(d) / "bench"
                result = run(flag, "--netlist", "-c", "-o", obj, src)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("VF16_F32" if fmt == "fp16" else "VBF16_F32", result.stderr)
                subprocess.run(["cc", "-O2", "-DPROJECT_" + fmt.upper(),
                                ROOT / "bench/chapel_project.c", obj, "-o", exe], check=True)
                subprocess.run([exe], capture_output=True, check=True, timeout=20)

    def test_strided_views(self):
        src = ROOT / "examples/chapel/project_views.chpl"
        for target, op in (("cuda", "shfl.sync.bfly"), ("metal", "simd_sum(")):
            result = run("--gpu=" + target, "--gpu-auto-loop", src)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(op, result.stdout)
        self.assertIn("// cf_arg in w f32 rows cols", result.stdout)
        self.reject(src.read_text().replace("const ref w", "w"), "ref or const ref")
        self.reject(src.read_text().replace("w[row, ..]", "w[row]"), "expected")
        self.reject(src.read_text().replace("w[row, ..]", "w[.., row]"), "common extent")
        indexed = src.read_text().replace("(x * w[row, ..])", "[i in 0..<cols] x[i] * w[row, i]")
        for target in ("cuda", "metal"):
            opts = ["--gpu="+target, "--gpu-auto-loop"]
            self.assertEqual(run(*opts, src).stdout, run(*opts, "--lang=chapel", "-e", indexed).stdout)
        with tempfile.TemporaryDirectory() as d:
            obj = Path(d) / "views.o"
            result = run("--netlist", "-c", "-o", obj, src)
            self.assertEqual(result.returncode, 0, result.stderr)
            if platform.machine() in ("arm64", "aarch64", "x86_64", "AMD64"):
                self.assertIn("VFMA", result.stderr)
            harness = obj.with_suffix(".c")
            harness.write_text("""
                typedef long long I;
                extern void project(int,int,const float*,I,I,const float*,I,I,I,float*);
                int main(void) {
                    float x[140], w[1500], y[9];
                    for(int i=0;i<140;i++) x[i]=i;
                    for(int i=0;i<1500;i++) w[i]=i%11;
                    for(int dense=0;dense<=1;dense++) for(int n=0;n<=67;n++) {
                        I start=dense?1:138, sx=dense?1:-2, sr=dense?71:2, sc=dense?1:20;
                        project(9,n,x,start,sx,w,3,sr,sc,y);
                        for(int r=0;r<9;r++) {
                            float ref=0;
                            for(int i=0;i<n;i++) ref+=x[start+sx*i]*w[3+sr*r+sc*i];
                            if(y[r]!=ref) return 1;
                        }
                    }
                    return 0;
                }
            """)
            binary = obj.with_suffix("")
            subprocess.run(["cc", harness, obj, "-o", binary], check=True)
            subprocess.run([binary], check=True, timeout=10)

    def test_cuda_warp_reduction_bounds(self):
        src = (REFERENCE / "project.chpl").read_text()
        wide = src.replace("cols: int(32)", "cols: int(64)")
        local = wide.replace("y[row] =", "const dot =").replace(
            "]);", "]); y[row] = dot * 0.5:real(32);")
        for code in (wide, local, src.replace("0..<cols", "0..<2048"),
                     wide.replace("0..<cols", "0..<9223372036854775807")):
            result = run("--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e", code)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.count("shfl.sync.bfly"), 5)
            if code == wide:
                # Four independent load pairs and a scalar remainder.
                self.assertEqual(result.stdout.count("fma.rn.f32"), 5)
            self.assertIn("%laneid", result.stdout)
            self.assertIn("%ntid.x", result.stdout)
        for setting in ("-sColumnCount=int(64)", "-sfixedCols=2048"):
            result = run("--gpu=cuda", "--gpu-auto-loop", setting, EXAMPLES / "project.chpl")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout.count("shfl.sync.bfly"), 5)
        # A non-FP32 reduction must retain the serial mapping.
        result = run("--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e",
                     wide.replace("real(32)", "real(64)"))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("shfl.sync", result.stdout)

    def test_gpu_private_accumulator(self):
        src = """use CTypes;
            inline proc times(param n, a: real(32)): real(32) {
                return a * (n:real(32));
            }
            export proc project(x: c_ptrConst(real(32)), y: c_ptr(real(32)), rows: int(32)) {
                forall row in 0..<rows {
                    const base = row * 4;
                    var sum: real(32);
                    for param i in 0..<4 do sum += times(i+1, x[base+i]);
                    y[row] = sum;
                }
            }"""
        opts = ["--gpu-auto-loop", "--lang=chapel", "-e"]
        for backend in ("cuda", "metal", "hip"):
            result = run("--gpu=" + backend, *opts, src)
            self.assertEqual(result.returncode, 0, result.stderr)
            if backend == "cuda":
                self.assertEqual(result.stdout.count("fma.rn.f32"), 4)
                self.assertNotIn("shfl.sync", result.stdout)
            elif backend == "metal":
                self.assertIn("// cf_grid rows 1", result.stdout)
                self.assertEqual(len(re.findall(r"v\d+ \+= \(", result.stdout)), 4)
        mixed = src.replace("y[row] = sum;", "sum += + reduce [j in 0..<4] x[j]; y[row] = sum;")
        for backend, op in (("cuda", "shfl.sync"), ("metal", "simd_sum(")):
            result = run("--gpu=" + backend, *opts, mixed)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(op, result.stdout)
        for bad in (src.replace("sum +=", "y[row] +="),
                    src.replace("x[base+i]", "y[row+1]"),
                    src.replace("var sum: real(32);", "").replace("forall", "var sum: real(32); forall"),
                    mixed.replace("x[j]", "y[row]")):
            result = run("--gpu=cuda", *opts, bad)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("forall", result.stderr)

    def test_metal_thread_arguments(self):
        result = run("--gpu=metal", "--gpu-auto-loop", "--gpu-kernel=project", EXAMPLES / "project.chpl")
        self.assertEqual(result.returncode, 0, result.stderr)
        for marker in ("defined(CFABRIC_MLX) && defined(CFABRIC_MLX_THREAD_ARGS)",
                       "thread const float *v", "thread float *v", "device const float *v",
                       "thread const float4 *ch_x", "#undef CF_CH_THREAD_ARGS"):
            self.assertIn(marker, result.stdout)

    def test_gpu_forall(self):
        src = ROOT / "examples/chapel/project.chpl"
        opts = ["--gpu-auto-loop", "--gpu-kernel=project"]
        for target, instructions in {
            "cuda": ("%nctaid.x", "%global_id;", "fma.rn.f32", "%laneid", "shfl.sync.bfly"),
            "hip": ("(uint64_t)gridDim.x * blockDim.x", "(uint64_t)cf_tid"),
            "metal": ("[[threads_per_grid]]", "(uint64_t)cf_tid", "void cf_mlx_0("),
        }.items():
            result = run("--gpu=" + target, *opts, src)
            self.assertEqual(result.returncode, 0, result.stderr)
            for op in instructions:
                self.assertIn(op, result.stdout)
        serial = run("--gpu=cuda", "--gpu-kernel=project", src)
        self.assertEqual(serial.returncode, 0, serial.stderr)
        self.assertNotIn("%nctaid.x", serial.stdout)
        source = (REFERENCE / "project.chpl").read_text()
        for bad in (source.replace("forall", "for"),
                    source.replace("y[row]", "y[0]"),
                    source.replace("x[i]", "y[i]"),
                    source.replace("0..<rows", "1..rows")):
            result = run("--gpu=cuda", *opts, "--lang=chapel", "-e", bad)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("forall", result.stderr)
        multiple = source + "export proc other(): int { return 1; }"
        selected = run("--gpu=cuda", *opts, "--lang=chapel", "-e", multiple)
        self.assertEqual(selected.returncode, 0, selected.stderr)
        ambiguous = run("--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e", multiple)
        self.assertNotEqual(ambiguous.returncode, 0)
        self.assertIn("--gpu-kernel", ambiguous.stderr)

    def test_gpu_multiple_outputs(self):
        src = """use CTypes;
            export proc scale(x: c_ptrConst(real(32)), y: c_ptr(real(32)),
                              z: c_ptr(real(32)), n: int(32)) {
                forall i in 0..<n {
                    const a = x[i] * 2.0:real(32);
                    y[i] = a;
                    z[i] = a + x[i];
                }
            }"""
        opts = ["--gpu-auto-loop", "--lang=chapel", "-e"]
        for backend in ("cuda", "metal", "hip"):
            result = run("--gpu=" + backend, *opts, src)
            self.assertEqual(result.returncode, 0, result.stderr)
            if backend == "cuda":
                self.assertEqual(result.stdout.count("st.global.u32"), 2)
        # CUDA lanes own an index, so a later store may read that element.
        updated = src.replace("z[i] = a + x[i];", "z[i] = y[i] + x[i];")
        result = run("--gpu=cuda", *opts, updated)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.count("st.global.u32"), 2)
        # A warp-shared reduction feeds both outputs through one lane.
        reduced = """use CTypes;
            export proc scale(x: c_ptrConst(real(32)), y: c_ptr(real(32)),
                              z: c_ptr(real(32)), rows: int(32)) {
                forall i in 0..<rows {
                    const a = + reduce [j in 0..<4] x[i*4+j];
                    y[i] = a;
                    z[i] = a * 2.0:real(32);
                }
            }"""
        result = run("--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e", reduced)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.count("st.global.u32"), 2)
        self.assertIn("shfl.sync.bfly", result.stdout)
        rect = """use CTypes;
            export proc add(x: c_ptrConst(real(32)), y: c_ptr(real(32)),
                            z: c_ptr(real(32)), rows: int(32), cols: int(32)) {
                forall (i, j) in {0..<rows, 0..<cols} {
                    const v = x[i*cols+j];
                    y[i*cols+j] = v + 1.0:real(32);
                    z[i*cols+j] = v * 2.0:real(32);
                }
            }"""
        for backend in ("cuda", "metal", "hip"):
            result = run("--gpu=" + backend, "--gpu-auto-loop", "--lang=chapel", "-e", rect)
            self.assertEqual(result.returncode, 0, result.stderr)
            if backend == "cuda":
                self.assertEqual(result.stdout.count("st.global.u32"), 2)
        rect_if = rect.replace("y[i*cols+j] = v + 1.0:real(32);",
                               "if v > 0.0:real(32) then y[i*cols+j] = v + 1.0:real(32); else y[i*cols+j] = v;")
        for backend in ("cuda", "metal", "hip"):
            result = run("--gpu=" + backend, "--gpu-auto-loop", "--lang=chapel", "-e", rect_if)
            self.assertEqual(result.returncode, 0, result.stderr)
        guarded = """use CTypes;
            export proc scale(x: c_ptrConst(real(32)), y: c_ptr(real(32)),
                              z: c_ptr(real(32)), n: int(32)) {
                forall i in 0..<n {
                    const a = x[i] * 2.0:real(32);
                    if a > 0.0:real(32) {
                        y[i] = a;
                    } else {
                        y[i] = 0.0:real(32);
                    }
                    z[i] = a + x[i];
                }
            }"""
        for backend in ("cuda", "metal", "hip"):
            result = run("--gpu=" + backend, "--gpu-auto-loop", "--lang=chapel", "-e", guarded)
            self.assertEqual(result.returncode, 0, result.stderr)
            if backend == "cuda":
                self.assertEqual(result.stdout.count("st.global.u32"), 2)
        only = """use CTypes;
            export proc scale(x: c_ptrConst(real(32)), y: c_ptr(real(32)), n: int(32)) {
                forall i in 0..<n {
                    if x[i] > 0.0:real(32) then y[i] = x[i];
                }
            }"""
        result = run("--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e", only)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("st.global.u32", result.stdout)
        # Reading another lane's output remains invalid.
        cross = src.replace("z[i] = a + x[i];", "z[i] = y[i+1] + x[i];")
        result = run("--gpu=cuda", *opts, cross)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("one output", result.stderr)

    @unittest.skipUnless(platform.system() == "Darwin" and platform.machine() == "arm64"
                         and importlib.util.find_spec("mlx"), "needs Apple Silicon and MLX")
    def test_project_mlx(self):
        subprocess.run([sys.executable, ROOT / "examples/chapel/project_mlx.py"],
                       check=True, timeout=90)

    def test_cuda_inplace_activation(self):
        src = """use CTypes;
            use Math;
            export proc activation(g: c_ptr(real(32)), u: c_ptrConst(real(32)), n: int(32)) {
                forall i in 0..<n {
                    const z = g[i];
                    g[i] = (z / (1.0:real(32) + exp(-z))) * u[i];
                }
            }"""
        opts = ["--gpu=cuda", "--gpu-auto-loop", "--lang=chapel", "-e"]
        for code in (src, src.replace("z /", "g[i] /").replace("forall", "foreach")):
            result = run(*opts, code)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("ex2.approx.f32", result.stdout)
            self.assertIn("st.global", result.stdout)
        for code in (src.replace("const z = g[i]", "const z = g[i+1]"),
                     src.replace("u[i]", "g[0]"),
                     src.replace("u: c_ptrConst", "u: c_ptr"),
                     src.replace("const z = g[i];", "const z = + reduce [j in 0..<n] u[j];")
                        .replace("* u[i]", "* g[i]")):
            result = run(*opts, code)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("forall", result.stderr)

    def test_device_math(self):
        src = """use CTypes;
            use Math;
            export proc activation(x: c_ptrConst(real(32)), out: c_ptr(real(32)), n: int(32)) {
                forall i in 0..<n {
                    const z = x[i] / 4.0:real(32);
                    out[i] = z / (1.0:real(32) + exp(-z));
                }
            }"""
        for target, op in (("cuda", "ex2.approx.f32"), ("hip", "= expf("), ("metal", "metal::exp(")):
            result = run("--gpu=" + target, "--gpu-auto-loop", "--lang=chapel", "-e", src)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(op, result.stdout)
            if target != "cuda":
                self.assertIn("cf_args[2]", result.stdout)
                self.assertNotIn("cf_args[3]", result.stdout)
                self.assertNotIn("cf_i < 256u", result.stdout)
                self.assertNotIn("cf_vec_locals[", result.stdout)

    def test_integer_overflow_checks(self):
        self.check("var a: [-3..2] int; a[-2] = 17; writeln(a[-2]);",
                   "17", "--overflow-checks")
        result = run("--overflow-checks", "--lang=chapel", "-e",
                     "proc twice(n: int): int { return n*2; } writeln(twice(4611686018427387904));")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("signed integer overflow", result.stderr)

    def test_project_rows(self):
        src = ROOT / "examples/chapel/project.chpl"
        with tempfile.TemporaryDirectory() as directory:
            obj = Path(directory) / "projection.o"
            for flags in ([], ["--no-simd"], ["--overflow-checks"]):
                result = run(*flags, "--netlist", "-c", "-o", obj, src)
                self.assertEqual(result.returncode, 0, result.stderr)
                if platform.machine() in ("aarch64", "arm64", "x86_64", "AMD64"):
                    self.assertEqual("VFMA" in result.stderr, not flags)
                if platform.system() != "Linux" or platform.machine() != "aarch64":
                    continue
                harness = obj.with_suffix(".c")
                harness.write_text("""
                    extern void project(const float*, const float*, float*, int, int);
                    int main(void) {
                        float x[34], w[166], out[7];
                        for (int i = 0; i < 34; ++i) x[i] = i % 7 - 3;
                        for (int i = 0; i < 166; ++i) w[i] = i % 13 - 6;
                        for (int n = 0; n <= 33; ++n) {
                            for (int r = 0; r < 7; ++r) out[r] = -999;
                            project(x+1, w+1, out+1, 5, n);
                            if (out[0] != -999 || out[6] != -999) return 1;
                            for (int r = 0; r < 5; ++r) {
                                int sum = 0;
                                for (int i = 0; i < n; ++i)
                                    sum += (int)x[1+i] * (int)w[1+r*n+i];
                                if (out[1+r] != sum) return 2;
                            }
                        }
                        return 0;
                    }
                """)
                binary = obj.with_suffix("")
                result = run("--link", "-o", binary, harness, obj)
                self.assertEqual(result.returncode, 0, result.stderr)
                subprocess.run([binary], check=True, timeout=10)

    def test_pointer_offset(self):
        src = """use CTypes;
            proc readAt(x: c_ptrConst(real(32))): real(32) { return x[0]; }
            export proc getRow(x: c_ptrConst(real(32)), i: int): real(32) {
                return readAt(x + i * 64);
            }"""
        self.reject(src.replace("i * 64", "0.5"), "narrowing")
        result = run("--emit-only", "--lang=chapel", "-e", src)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_export(self):
        with tempfile.TemporaryDirectory() as directory:
            src = Path(directory) / "kernel.chpl"
            src.write_text("export proc square(x: int(64)): int(64) { return x*x; }")
            obj = src.with_suffix(".o")
            result = run("-c", "-o", obj, src)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertGreater(obj.stat().st_size, 0)
            if platform.system() == "Linux" and platform.machine() == "aarch64":
                harness = src.with_suffix(".c")
                harness.write_text("extern long long square(long long);"
                                   "int main(void) { return square(-13) != 169; }")
                binary = src.with_suffix("")
                result = run("--link", "-o", binary, harness, obj)
                self.assertEqual(result.returncode, 0, result.stderr)
                subprocess.run([binary], check=True, timeout=10)


    def test_standard_basics(self):
        self.check("""
            writeln("Hello, World!");
            writeln(2 ** 10, " ", -2 ** 2, " ", 2 ** 3 ** 2);
            writeln(7 / 2, " ", 7 % 2, " ", 6 & 3, " ", 6 | 3, " ", 1 << 4, " ", ~0);
            writeln(3.7: int, " ", true && false, " ", false || true);
        """, "Hello, World!\n1024 -4 512\n3 1 2 7 16 -1\n3 false true")
        self.check("""
            writeln(1, " and ", 2);
            write("no newline");
            writeln();
            var s = 0;
            for i in 1..10 {
                if i > 5 then break;
                if i == 3 then continue;
                s += i;
            }
            var j = 0;
            do j += 1; while j < 4;
            writeln(s, " ", j);
        """, "1 and 2\nno newline\n12 4")
        self.check("""
            for i in 0..#3 do write(i, " ");
            writeln();
            for i in 1..9 by 2 do write(i, " ");
            writeln();
            for i in 5..1 by -1 do write("x");
            writeln("done");
        """, "0 1 2 \n1 3 5 7 9 \ndone")
        self.check("""
            proc classify(n: int): int {
                select n {
                    when 1 do return -1;
                    when 2, 3 do return 5;
                    otherwise do return 0;
                }
            }
            writeln(classify(1), " ", classify(3), " ", classify(9));
        """, "-1 5 0")
        self.check("""
            proc add(a: int, b: int = 5): int do return a + b;
            writeln(add(1), " ", add(1, 2));
            config const n = 4;
            var total = 0;
            for i in 1..n do total += i;
            writeln(total);
            var x = 3, y = 4;
            (x, y) = (y, x);
            writeln(x, " ", y);
        """, "6 3\n10\n4 3")
        self.check("""
            var name = "world";
            writeln("hello, " + name + "!", " ", name.size);
            writeln(name == "world", " ", name[0], " ", "abc".size);
            proc greet(who: string): string do return "hi " + who;
            writeln(greet("bob"));
            var count = 0;
            for c in "hello" do if c == "l" then count += 1;
            writeln(count);
        """, "hello, world! 5\ntrue w 3\nhi bob\n2")
        self.check("""
            var A: [1..4] int = [10, 20, 30, 40];
            writeln(A);
            writeln(A.size, " ", A.domain.low, " ", A.domain.high);
            var B = [i * i for i in 0..4];
            writeln(B);
            var C: [0..<4] int = A * 2;
            writeln(+ reduce C, " ", max reduce A);
        """, "10 20 30 40\n4 1 4\n0 1 4 9 16\n200 40")
        self.check("""
            var t = (10, "two");
            writeln(t(0), " ", t(1));
            var (a, b) = (7, 8);
            writeln(a + b);
            var A: [1..3] int = [1, 2, 3];
            for (i, x) in zip(1..3, A) do write(i, ":", x, " ");
            writeln();
            writeln(+ reduce [1, 2, 3, 4], " ", && reduce [true, true]);
        """, "10 two\n15\n1:1 2:2 3:3 \n10 true")
        self.check("""
            proc sum(const ref x: [?D] int): int {
                if D.low == 1 then return + reduce x;
                return -1;
            }
            var A: [1..3] int = [4, 5, 6];
            writeln(sum(A));
            use Math;
            writeln(abs(-4.5), " ", floor(2.7), " ", ceil(2.1), " ", pow(2.0, 3.0));
            proc bump(ref v: int) { v += 1; }
            var k = 41;
            bump(k);
            writeln(k);
        """, "15\n4.5 2 3 8\n42")


    def test_string_methods_and_casts(self):
        self.check("""
            var s = "  hello world  ";
            writeln(s.strip());
            writeln("hello".find("ll"), " ", "hello".find("z"));
            writeln("abcabc".count("bc"));
            writeln("hello".startsWith("he"), " ", "hello".endsWith("lo"));
            writeln(42: string, " ", 3.5: string);
            writeln("17": int + 1, " ", "2.5": real * 2.0);
        """, "hello world\n2 -1\n2\ntrue true\n42 3.5\n18 5")

    def test_tuple_swap_and_string_arrays(self):
        self.check("""
            var A = [3, 1, 2];
            (A[0], A[2]) = (A[2], A[0]);
            writeln(A);
            var names: [1..3] string = ["ann", "bob", "cy"];
            writeln(names[2], " ", names);
        """, "2 1 3\nbob ann bob cy")
        self.check("""
            var M: [1..2, 1..3] int;
            for (i, j) in {1..2, 1..3} do M[i, j] = i * 10 + j;
            writeln(M);
        """, "11 12 13\n21 22 23")

    def test_readln(self):
        source = """use IO;
var n: int;
readln(n);
var x: real;
readln(x);
var word: string;
readln(word);
writeln(n * 2, " ", x * 2.0, " ", word);
"""
        result = subprocess.run([CF, "--lang=chapel", "-e", source], input="21\n1.5\nhi\n",
                                text=True, capture_output=True, timeout=20)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.strip(), "42 3 hi")


if __name__ == "__main__":
    unittest.main()
