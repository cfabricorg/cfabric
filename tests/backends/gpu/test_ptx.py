"""Compile kernels and, when available, assemble with NVIDIA ptxas."""
from pathlib import Path
import shutil
import subprocess
import tempfile

CF = Path(__file__).resolve().parents[3] / "cfabric"
cases = {
    "store_pair": ("""#include "cf_cuda.h"
        void store(float *out, const float *in) {
            unsigned i=__cf_tid()*2;
            cf_cuda_store_f32x2(out+i, in[i+1], in[i]);
        }""", ["st.global.v2.b32"]),
    "grid_slices": ("""#include "cf_cuda.h"
        void slices(unsigned *out) {
            unsigned y = cf_cuda_block_y(), z = cf_cuda_block_z();
            out[(z*3+y)*64+__cf_tid()] = 10000*z+100*y+cf_cuda_thread();
        }""", ["%ctaid.x", "%ctaid.y", "%ctaid.z", "%tid.x"]),
    "math": ("""#include <math.h>
        float f(float x) { return expf(x) + logf(x) + tanhf(x); }""",
        ["ex2.approx.f32", "lg2.approx.f32", "tanh.approx.f32"]),
    "heap": ("""#include <stdlib.h>
        int f(int n) { int *p = malloc(n*4); p[0] = n; int a = *p; free(p); return a; }""",
        ["call (allocation), malloc", "call free"]),
    "recursive": ("long fib(long n){if(n<2)return n;return fib(n-1)+fib(n-2);}",
                  [".func", "call (", "%result"]),
    "atomic": ("""int f(int *g, int *expected) {
        __atomic_store_n(g, 9, 3);
        int a = __atomic_fetch_add(g, 2, 4);
        int b = __atomic_compare_exchange_n(g, expected, 17, 0, 5, 2);
        return a + b + __atomic_load_n(g, 2);
    }""", ["st.release.gpu", "atom.acq_rel.gpu.add.u32", "fence.sc.gpu",
           "atom.acq_rel.gpu.cas.b32", "ld.acquire.gpu"]),
    "wide": ("long f(long *p) { return __atomic_fetch_xor(p, 5, 0); }",
             ["atom.relaxed.gpu.xor.b64"]),
    "stack": ("int f(int *x, long i) { int tmp[32] = {0}; tmp[i] = *x; return tmp[2]; }",
              ["cvta.local.u64", ".local .align 16", "st.s32", "ld.s32"]),
    "external": ("static long f(long x) { return x * 2; } int main(void) { return f(17); }",
                 ["shl.b64", "[%cf_args + 0]"]),
    "mma_slots": ("""#include "cf_cuda.h"
        int f(void) {
            unsigned long long one=0x3c003c003c003c00ULL;
            unsigned long long two=0x4000400040004000ULL;
            cf_cuda_mma_zero();
            cf_cuda_mma_zero_at(1);
            cf_cuda_mma_zero_at(15);
            cf_cuda_mma_accum_f16_at(1,one,one,two);
            cf_cuda_mma_accum_f16(one,one,one);
            cf_cuda_mma_accum_bf16_at(15,two,two,two);
            cf_cuda_mma_accum_f16_at(1,two,two,two);
            int ok=0;
            for (unsigned j=0;j<4;j++) {
                if (cf_cuda_mma_read_at(1,j)==96.0f && cf_cuda_mma_read_at(15,j)==64.0f &&
                    cf_cuda_mma_read_at(0,j)==16.0f) ok+=1;
            }
            cf_cuda_mma_zero_at(1);
            return ok==4 && cf_cuda_mma_read_at(1,0)==0 && cf_cuda_mma_read(3)==16.0f;
        }""",
        ["{%mma0,%mma1,%mma2,%mma3}", "{%mma4,%mma5,%mma6,%mma7}",
         "{%mma60,%mma61,%mma62,%mma63}", "f32.bf16.bf16.f32"]),
    "live": ("""#include "cf_cuda.h"
        int f(void) {
            float *s = cf_cuda_shared_bytes(64 * sizeof(float));
            unsigned i = cf_cuda_thread();
            s[i] = cf_cuda_warp_sum((float)(__cf_tid() + 1));
            cf_cuda_barrier();
            return (int)s[63] + cf_cuda_grid_size();
        }""", ["cf_scratch[256]", "%nctaid.x", "bar.sync", "shfl.sync.bfly", "cvt.rzi",
               "ld.shared.u32", "st.shared.u32"]),
    "shared_offset": ("""#include "cf_cuda.h"
        int f(void) {
            unsigned i = cf_cuda_thread();
            float *s = cf_cuda_shared_bytes(256);
            s[i+32] = i;
            cf_cuda_barrier();
            return (int)s[32+(i^31)];
        }""", ["st.shared.u32", "ld.shared.u32", "mad.lo.u32"]),
    "shared_join": ("""#include "cf_cuda.h"
        void f(float *x) {
            unsigned i = cf_cuda_thread();
            float *p = cf_cuda_shared_bytes(256);
            if (i & 1) p = x;
            p[i] = 7.f;
            cf_cuda_barrier();
            x[63-i] = p[i];
        }""", ["ld.u32", "st.u32"]),
    "shared_shifted": ("""#include "cf_cuda.h"
        void f(float *x) {
            unsigned i = cf_cuda_thread();
            float *p = cf_cuda_shared_bytes(256);
            p += 32;
            p[i] = x[i];
            cf_cuda_barrier();
            x[i] = p[i^31];
        }""", ["ld.u32", "st.u32"]),
    "shared_param": ("""#include "cf_cuda.h"
        void f(float *x) {
            unsigned i = cf_cuda_thread();
            if (i & 1) x = cf_cuda_shared_bytes(256);
            x[i] = 7.f;
        }""", ["st.u32"]),
    "shared_max": ("""#include "cf_cuda.h"
        void f(float *x) {
            float *a = cf_cuda_shared_bytes(2080);
            float *b = cf_cuda_shared_bytes(512);
            unsigned i = cf_cuda_thread();
            if (i == 0) a[0] = x[0];
            cf_cuda_barrier();
            if (i == 0) x[1] = b[0];
        }""", [".shared .align 16 .b8 cf_scratch[2080]", "cvta.shared.u64"]),
    "shared_mixed": ("""#include "cf_cuda.h"
        void f(float *x) {
            float *a = cf_cuda_shared_bytes(16);
            float *b = cf_cuda_shared();
            if (cf_cuda_thread() == 0) { a[0] = x[0]; x[1] = b[0]; }
        }""", ["cf_scratch[16384]"]),
    "shared": ("""#include "cf_cuda.h"
        void f(float *x) {
            float *s = cf_cuda_shared();
            unsigned i = cf_cuda_thread();
            s[i] = cf_cuda_warp_sum(x[__cf_tid()]);
            cf_cuda_barrier();
            if (i == 0) x[cf_cuda_block()] = s[0];
        }""", ["cf_scratch[16384]", "cvta.shared.u64", "bar.sync 0", "shfl.sync.bfly", "st.u32", "ld.u32"]),
    "wide_stride": ("""#include "cf_cuda.h"
int f(void) {
    unsigned long long start = __cf_tid() + 9223372036854775808ULL;
    unsigned long long end = start + 221;
    unsigned long long step = cf_cuda_block_size();
    unsigned long long sum = 0;
    for (unsigned long long i = start; i < end; i += step) sum += i - start;
    unsigned long long small = cf_cuda_lane() + 1;
    for (unsigned long long i = 0; i < small; i += step) sum += 1;
    unsigned long long large = step + 4611686018427387904ULL;
    for (unsigned long long i = 0; i < small; i += large) sum += 10;
    return (int)sum;
}""", ["setp.lo.u64", "setp.hs.u64"]),
    "bf16_dot": ("""void f(const unsigned short *w, const float *x, float *y, int n) {
            float sum = 0;
            for (int i = 0; i < n; ++i) sum += x[i] * __builtin_cfabric_bf16(w[i]);
            y[0] = sum;
        }""", ["ld.global.u16", "shl.b32", "fma.rn.f32", "st.global.u32"]),
    "half_pairs": ("""#include "cf_cuda.h"
        int f(void) {
            unsigned x = cf_cuda_pack_f16(1025, 1039);
            unsigned a = cf_cuda_sub_f16x2(x, 0x64086408u);
            unsigned b = cf_cuda_mul_f16x2(a, cf_cuda_pack_f16(2, -0.5f));
            unsigned c = cf_cuda_mul_f16x2(0x00030001u, 0x38003800u);
            return b == cf_cuda_pack_f16(-14, -3.5f) && c == 0x00020000u;
        }""", ["sub.rn.f16x2", "mul.rn.f16x2"]),
    "e2m1": ("""#include "cf_cuda.h"
        void f(unsigned long long *out, float *lanes) {
            unsigned i = __cf_tid();
            unsigned long long w = cf_cuda_unpack_e2m1x4(i);
            out[i] = w;
            lanes[4*i] = cf_cuda_from_f16(w);
            lanes[4*i+1] = cf_cuda_from_f16(w >> 16);
            lanes[4*i+2] = cf_cuda_from_f16(w >> 32);
            lanes[4*i+3] = cf_cuda_from_f16(w >> 48);
        }""", ["prmt.b32", "st.global.u64", "mov.b64 {h0,h1,h2,h3}",
               "cvt.f32.f16 %t0, h0;", "cvt.f32.f16 %t0, h1;",
               "cvt.f32.f16 %t0, h2;", "cvt.f32.f16 %t0, h3;"]),
    "half_unaligned_bits": ("""#include "cf_cuda.h"
        float f(unsigned long long w) { return cf_cuda_from_f16(w >> 15); }
        """, ["shr.u64", "cvt.f32.f16 %t0, h0;"]),
    "byte_clamp": ("""#include "cf_cuda.h"
        int f(void) {
            unsigned lane = cf_cuda_thread();
            unsigned char *p = cf_cuda_shared_bytes(32);
            p[lane] = 249-lane;
            cf_cuda_barrier();
            unsigned x = p[31-lane];
            unsigned long long wide = x+4294967296ULL;
            unsigned a = x<127 ? x : 127;
            unsigned b = x<=32 ? 32 : x;
            unsigned c = x<127 ? x : 42;
            unsigned d = wide<255 ? wide : 255;
            return a+b+c+d;
        }""", ["min.u32", "max.u32", "setp.lo.u64", "selp.u64"]),
    "float_pair": ("""#include "cf_cuda.h"
        void f(float *x, float *out) {
            unsigned long long pair = cf_cuda_load_f32x2(x + 2 * __cf_tid());
            out[__cf_tid()] = cf_cuda_uint_as_float(pair) - cf_cuda_uint_as_float(pair >> 32);
        }""", ["ld.global.b64", "shr.u64", "sub.rn.f32", "st.global.u32"]),
    "shuffle": ("""#include "cf_cuda.h"
        float f(float *x) {
            return cf_cuda_atomic_add(x, cf_cuda_shuffle_down(cf_cuda_rsqrt(x[0]), 1));
        }""", ["atom.add.f32", "rsqrt.approx", "shfl.sync.down"]),
    "fused": ("""#include <math.h>
        float f(float x, float y, float z) { return sqrtf(x*y + z); }""",
        ["fma.rn.f32", "sqrt.rn.f32"]),
    "scale": ("""#include "cf_cuda.h"
        void scale(float *o, float *x, const unsigned *w) {
            long i = __cf_tid();
            o[i] = x[i] * cf_cuda_uint_as_float(cf_cuda_load_stream_u32(w+i));
        }""", ["mul.rn.f32", "ld.global.u32", "ld.global.cs.u32", "st.global.u32"]),
    "double": ("double f(double x, double y) { return x / y; }", ["div.rn.f64"]),
    "convert": ("long f(float x, long y) { return (long)(x + (float)y); }",
                ["cvt.rn.f32.s64", "add.rn.f32", "cvt.rzi.s64.f32"]),
    "compare": ("int f(float x, float y) { return x != y; }", ["setp.neu.f32"]),
    "index": ("""#include <stdlib.h>
        int test(int *o, short *x, long n) {
            long i = __cf_tid();
            if (i < n) o[i] = x[i] * 3;
            return 0;
        }""", ["%tid.x", "%ntid.x", "mul.wide.u32", "mad.lo.u64", "ld.global.s16", "st.global.s32"]),
    "shift": ("long f(long x, long n) { return (x >> n) ^ (x % n); }",
              ["shr.s64", "xor.b64", "rem.s64"]),
}


for kind in ("f16", "bf16"):
    cases[kind] = (f"""#include "cf_cuda.h"
        void f(unsigned short *o, unsigned *packed, float x, float y) {{
            o[0] = cf_cuda_to_{kind}(x);
            packed[0] = cf_cuda_pack_{kind}(cf_cuda_from_{kind}(o[1]), y);
        }}""", [f"cvt.rn.{kind}.f32", f"cvt.rn.{kind}x2.f32", "st.global.u16"])
    cases["mma_" + kind] = (f"""#include "cf_cuda.h"
        void f(float *acc, unsigned long long a, unsigned long long b, unsigned long long c) {{
            cf_cuda_mma_{kind}(acc + 4 * __cf_tid(), a, b, c);
        }}""", ["sm_80", f"mma.sync.aligned.m16n8k16.row.col.f32.{kind}.{kind}.f32"])


programs = {
    "05_functions_recursion_tco.c": ["gcd_tail"],
    "08_floats_f32_f64_fma.c": ["dot_f64"],
    "12_prime_sieve.c": ["prime_sieve"],
    "13_c99_unions_goto_fnptr_macros.c": ["apply_op"],
    "14_core_bricks_opt.c": ["fib"],
    "15_simd_autovec.c": ["dot_i32", "dot_f64", "saxpy_f32"],
    "25_large_stack_frame.c": ["checksum_chain"],
    "26_struct_ternary.c": ["use20"],
}


def check_local_clamp(path):
    # Large kernels can retain the write/read of an inlined argument.
    # Only the first clamp is narrow. A join or a new assignment can
    # supply a full-width value even if the slot once held a byte.
    source = """#include "cf_cuda.h"
        static inline unsigned limit(unsigned v) { return v<127 ? v : 127; }
        void f(const unsigned char *p, const unsigned long long *q, unsigned long long *out) {
            unsigned i=__cf_tid();
    """ + "i+=p[i&255];\n" * 1024 + """
            out[0]=limit(p[i&255]);
            unsigned long long x=p[i&255];
            if (i&1) x=q[0];
            out[1]=x<127 ? x : 127;
            x=p[i&255];
            x=q[1];
            out[2]=x<127 ? x : 127;
        }"""
    subprocess.run([CF, "--gpu=cuda", "--gpu-kernel=f", "-I" + str(CF.parent / "include"),
                    "-e", source, "-o", path], check=True)
    code = path.read_text()
    assert code.count("min.u32") == 1 and code.count("setp.lo.u64") == 2


def test_ptx():
    with tempfile.TemporaryDirectory() as temp:
        check_local_clamp(Path(temp) / "local_clamp.ptx")
        for name, (source, expected) in cases.items():
            path = Path(temp) / (name + ".ptx")
            subprocess.run([CF, "--gpu=cuda", "-I" + str(CF.parent / "include"), "-e", source, "-o", path], check=True)
            code = path.read_text()
            if name == "bf16_dot":
                assert ".local" not in code, code
            if name in ("shared_join", "shared_param", "shared_shifted"):
                assert "ld.shared." not in code and "st.shared." not in code, code
            if name == "shared_offset":
                assert code.count("+128]") == 2, code
            for instruction in expected:
                assert instruction in code, (name, instruction, code)
        for op, slot in (("zero_at(n)", "n"), ("zero_at(-1)", "-1"), ("read_at(16, 0)", "16"),
                         ("accum_f16_at(n,0,0,0)", "n"), ("accum_bf16_at(16,0,0,0)", "16")):
            source = ('#include "cf_cuda.h"\n'
                      'void f(float *x, unsigned n) { cf_cuda_mma_' + op + '; x[0] = 1; }')
            invalid = subprocess.run([CF, "--gpu=cuda", "-I" + str(CF.parent / "include"),
                                      "-e", source, "-o", Path(temp) / "invalid.ptx"],
                                     capture_output=True, text=True)
            assert invalid.returncode and "constant slot" in invalid.stderr, (op, slot, invalid.stderr)
        for size in ("n", "0", "-1", "16385"):
            source = ('#include "cf_cuda.h"\n'
                      'void f(float *x, unsigned n) { float *s = cf_cuda_shared_bytes(' + size + '); x[0] = s[0]; }')
            invalid = subprocess.run([CF, "--gpu=cuda", "-I" + str(CF.parent / "include"),
                                      "-e", source, "-o", Path(temp) / "invalid.ptx"],
                                     capture_output=True, text=True)
            assert invalid.returncode and "cf_cuda_shared_bytes requires" in invalid.stderr, (size, invalid.stderr)
        for filename, kernels in programs.items():
            source = CF.parent / "tests" / "programs" / filename
            for kernel in kernels:
                path = Path(temp) / (filename + kernel + ".ptx")
                subprocess.run([CF, "--gpu=cuda", "--gpu-kernel=" + kernel, source, "-o", path], check=True)
                assert ".entry cf_k_0" in path.read_text()
        paths = list(Path(temp).glob("*.ptx"))
        for path in paths:
            if shutil.which("ptxas"):
                subprocess.run(["ptxas", "-arch=sm_80", path, "-o", path.with_suffix(".cubin")], check=True)
        probe = Path(temp) / "device_probe"
        subprocess.run(["cc", "-std=c99", "-I", CF.parent / "include",
                        Path(__file__).with_name("cuda_device_probe.c"),
                        "-L", CF.parent, "-lcfabric", "-ldl", "-Wl,-rpath," + str(CF.parent),
                        "-o", probe], check=True)
        run = subprocess.run([CF, "--gpu=cuda", "-I" + str(CF.parent / "include"),
                              "--gpu-run", "--gpu-blocks=2", "--gpu-threads=64",
                              "-e", cases["live"][0]], capture_output=True, text=True, timeout=60)
        if "libcuda.so not available" in run.stderr or "no usable CUDA device" in run.stderr:
            print("Skipping live PTX test (CUDA unavailable)")
        else:
            # Thread zero reads the second warp's sum, 33 + ... + 64, plus grid size.
            assert run.returncode == 0 and run.stdout.strip() == "result=1554", (run.stdout, run.stderr)
            offset = subprocess.run([CF, "--gpu=cuda", "-I" + str(CF.parent / "include"),
                                     "--gpu-run", "--gpu-blocks=1", "--gpu-threads=32",
                                     "-e", cases["shared_offset"][0]], capture_output=True,
                                    text=True, timeout=60)
            assert offset.returncode == 0 and offset.stdout.strip() == "result=31", (offset.stdout, offset.stderr)
            # Seven terms from a counter above INT64_MAX, a short range
            # and a stride too large for a four-iteration chunk.
            slots = subprocess.run([CF, "--gpu=cuda", "-I" + str(CF.parent / "include"),
                                    "--gpu-run", "--gpu-blocks=1", "--gpu-threads=32",
                                    "-e", cases["mma_slots"][0]], capture_output=True, text=True, timeout=60)
            assert slots.returncode == 0 and slots.stdout.strip() == "result=1", (slots.stdout, slots.stderr)
            pairs = subprocess.run([CF, "--gpu=cuda", "-I" + str(CF.parent / "include"),
                                    "--gpu-run", "--gpu-blocks=1", "--gpu-threads=32",
                                    "-e", cases["half_pairs"][0]], capture_output=True, text=True, timeout=60)
            assert pairs.returncode == 0 and pairs.stdout.strip() == "result=1", (pairs.stdout, pairs.stderr)
            wide = subprocess.run([CF, "--gpu=cuda", "-I" + str(CF.parent / "include"),
                                   "--gpu-run", "--gpu-blocks=1", "--gpu-threads=32",
                                   "-e", cases["wide_stride"][0]], capture_output=True,
                                  text=True, timeout=60)
            assert wide.returncode == 0 and wide.stdout.strip() == "result=683", (wide.stdout, wide.stderr)
            # Thread zero reads 218. The last two selects must keep the
            # distinct fallback and the nonzero high word respectively.
            clamp = subprocess.run([CF, "--gpu=cuda", "-I" + str(CF.parent / "include"),
                                    "--gpu-run", "--gpu-blocks=1", "--gpu-threads=32",
                                    "-e", cases["byte_clamp"][0]], capture_output=True,
                                   text=True, timeout=60)
            assert clamp.returncode == 0 and clamp.stdout.strip() == "result=642", (clamp.stdout, clamp.stderr)
            subprocess.run([probe, Path(temp) / "scale.ptx", Path(temp) / "mma_f16.ptx",
                            Path(temp) / "mma_bf16.ptx", Path(temp) / "float_pair.ptx",
                            Path(temp) / "e2m1.ptx", Path(temp) / "store_pair.ptx"], check=True, timeout=60)
    print("PTX kernels passed:", len(paths), "(assembled)" if shutil.which("ptxas") else "(ptxas unavailable)")


if __name__ == "__main__":
    test_ptx()
