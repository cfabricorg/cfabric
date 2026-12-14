#!/usr/bin/env python3
"""
CFabric Milestone 5: FPGA High-Level Synthesis (HLS) Verilator test suite.
Validates representative DSP, matrix, bitwise, signed/unsigned, fixed-point,
and control-flow C kernels compiled to Verilog-2001 and simulated with Verilator.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")

# (name, c_source, expected_printf)
KERNELS = [
    (
        "dsp_fir",
        """
        #include <stdio.h>
        int main(void) {
            long acc = 0;
            long i;
            for (i = 0; i < 8; i = i + 1) {
                long x = i + 1;
                long h = (i & 1) ? 3 : 2;
                acc = acc + x * h;
            }
            printf("%ld\\n", acc);
            return 0;
        }
        """,
        "92",
    ),
    (
        "matrix_dot_2x2",
        """
        #include <stdio.h>
        int main(void) {
            long a00 = 1, a01 = 2, a10 = 3, a11 = 4;
            long b00 = 5, b01 = 6, b10 = 7, b11 = 8;
            long c00 = a00 * b00 + a01 * b10;
            long c01 = a00 * b01 + a01 * b11;
            long c10 = a10 * b00 + a11 * b10;
            long c11 = a10 * b01 + a11 * b11;
            printf("%ld\\n", c00 + c01 + c10 + c11);
            return 0;
        }
        """,
        "134",
    ),
    (
        "bitwise_popcount",
        """
        #include <stdio.h>
        int main(void) {
            unsigned long x = 0x123456789ABCDEF0UL;
            long cnt = 0;
            while (x != 0) {
                cnt = cnt + (long)(x & 1UL);
                x = x >> 1;
            }
            printf("%ld\\n", cnt);
            return 0;
        }
        """,
        "32",
    ),
    (
        "fixed_point_q8",
        """
        #include <stdio.h>
        int main(void) {
            long a = 384; /* 1.5 in Q8.8 */
            long b = 640; /* 2.5 in Q8.8 */
            long prod = (a * b) >> 8; /* 3.75 in Q8.8 = 960 */
            printf("%ld\\n", prod);
            return 0;
        }
        """,
        "960",
    ),
    (
        "control_gcd",
        """
        #include <stdio.h>
        int main(void) {
            long a = 252, b = 105;
            while (b != 0) {
                long t = a % b;
                a = b;
                b = t;
            }
            printf("%ld\\n", a);
            return 0;
        }
        """,
        "21",
    ),
    (
        "signed_div_guard",
        """
        #include <stdio.h>
        int main(void) {
            long a = -42, b = 5;
            long q = a / b;
            long r = a % b;
            printf("%ld\\n", q * 10 + r);
            return 0;
        }
        """,
        "-82",
    ),
    (
        # The operands of a product are not the width of its result. When the
        # frontend folds a division into a constant and inlines the callee,
        # `q * 10 + r` used to be inferred at eight bits: 142 read back as -114.
        "inlined_div_pack",
        """
        #include <stdio.h>
        static int pack(int a, int b) {
            int q = a / b;
            int r = a % b;
            return q * 10 + r;
        }
        int main(void) {
            printf("%d\\n", pack(100, 7));
            return 0;
        }
        """,
        "142",
    ),
    (
        # 5 * 33 needs nine bits; an eight-bit product reads back negative.
        "narrow_product",
        """
        #include <stdio.h>
        static int scale(int v) { return v * 33; }
        int main(void) {
            printf("%d\\n", scale(5));
            return 0;
        }
        """,
        "165",
    ),
    (
        "local_bram_fir",
        """
        #include <stdio.h>
        #include <stdint.h>
        int main(void) {
            int16_t taps[4] = {2, 3, 5, 7};
            int32_t acc = 0;
            for (int i = 0; i < 4; i++) {
                acc += (int32_t)(i + 1) * (int32_t)taps[i];
            }
            printf("%d\\n", acc);
            return 0;
        }
        """,
        "51",
    ),
    (
        "pipeline_sum_sq200",
        """
        #include <stdio.h>
        #pragma cf hls pipeline II=1
        int main(void) {
            int s = 0;
            for (int i = 0; i < 200; i++) s += i * i;
            printf("%d\\n", s);
            return 0;
        }
        """,
        "2646700",
    ),
    # Store-to-load forwarding: an inlined call writes its argument into the
    # callee's parameter slot and reads it back in the same basic block. The
    # native emitters execute the two in order; the Verilog emitter clocks the
    # write, so the read used to observe the previous value.
    (
        "slot_forward_helper_loops",
        """
        #include <stdio.h>
        static void push(unsigned *a, unsigned v) { a[a[0] + 1] = v; a[0] = a[0] + 1; }
        int main(void) {
            unsigned a[16];
            unsigned i, s = 0;
            a[0] = 0;
            for (i = 0; i < 5; i++) push(a, i + 1);
            for (i = 0; i < 5; i++) { s = s + a[a[0]]; a[0] = a[0] - 1; }
            printf("%u\\n", s);
            return 0;
        }
        """,
        "15",
    ),
    (
        "slot_forward_ring",
        """
        #include <stdio.h>
        int main(void) {
            unsigned ring[16];
            unsigned i, sum = 0;
            cfrt_ring_init(ring, 5);
            for (i = 0; i < 5; i++) cfrt_ring_push(ring, i + 1);
            while (cfrt_ring_count(ring) != 0) sum = sum + cfrt_ring_pop(ring);
            printf("%u\\n", sum);
            return 0;
        }
        """,
        "15",
    ),
    (
        "slot_forward_chained_crc",
        """
        #include <stdio.h>
        int main(void) {
            unsigned c = 0;
            c = cfrt_crc32(c, 0x61u);
            c = cfrt_crc32(c, 0x62u);
            c = cfrt_crc32(c, 0x63u);
            printf("%u\\n", c);
            return 0;
        }
        """,
        "891568578",
    ),
    # A core with a pointer parameter and a private local array uses both
    # memories at once: the pointer walks the external memory port, the array
    # lives in the synchronous core-local BRAM with a wait state per access.
    (
        "mixed_local_bram",
        """
        #include <stdio.h>
        static int work(unsigned *p) {
            unsigned a[64];
            unsigned s = 0, i;
            for (i = 0; i < 64; i++) a[i] = p[i] + i;
            for (i = 0; i < 64; i++) s = s + a[i];
            return (int)s;
        }
        static unsigned data[64];
        int main(void) {
            unsigned i;
            for (i = 0; i < 64; i++) data[i] = i;
            printf("%d\\n", work(data));
            return 0;
        }
        """,
        "4032",
    ),
    # OP_MUX_CMP_IMM: a signed compare against an immediate. The emitter used to
    # print "64'sd64'd100", which is not valid Verilog, so this kernel could not
    # even be simulated.
    (
        "clamp_signed_imm",
        """
        #include <stdio.h>
        int main(void) {
            int v = 0;
            for (int i = 0; i < 137; i++) v = v + 1;
            int hi = (v > 100) ? 100 : v;
            printf("%d\\n", hi);
            return 0;
        }
        """,
        "100",
    ),
]


# Shapes the emitter must refuse rather than miscompile. A hole in a design
# elaborates, simulates, and computes something else -- which is worse than a
# failed compile, and is what a function pointer used to get.
MUST_FAIL = [
    (
        "function_pointer",
        """
        #include <stdio.h>
        typedef int (*op)(int);
        static int add1(int x) { return x + 1; }
        int main(void) {
            op f = add1;
            printf("%d\\n", f(41));
            return 0;
        }
        """,
        "unsupported IR opcode",
    ),
]


def main():
    if not shutil.which("verilator"):
        print("SKIP: verilator not found")
        return 0

    passed = 0
    failed = 0
    with tempfile.TemporaryDirectory() as tmpdir:
        for name, src, expected in KERNELS:
            c_path = os.path.join(tmpdir, f"{name}.c")
            v_path = os.path.join(tmpdir, f"{name}.v")
            with open(c_path, "w") as f:
                f.write(src)

            res = subprocess.run(
                [CFABRIC, "--verilog", "--tb", "-o", v_path, c_path],
                capture_output=True,
                text=True,
            )
            if res.returncode != 0 or not os.path.exists(v_path):
                print(f"FAIL {name}: cfabric failed: {res.stderr}")
                failed += 1
                continue

            obj_dir = os.path.join(tmpdir, f"obj_{name}")
            sim = subprocess.run(
                [
                    "verilator",
                    "--binary",
                    "--Wno-lint",
                    # A kernel that pulls in a synthesized capability also emits
                    # that capability's module; the testbench is the real top.
                    "--top-module",
                    "tb_main",
                    "--Mdir",
                    obj_dir,
                    "-o",
                    f"sim_{name}",
                    v_path,
                ],
                capture_output=True,
                text=True,
            )
            if sim.returncode != 0:
                print(f"FAIL {name}: verilator compile failed:\n{sim.stderr}")
                failed += 1
                continue

            run = subprocess.run(
                [os.path.join(obj_dir, f"sim_{name}")],
                capture_output=True,
                text=True,
            )
            m = re.search(rf"PRINTF={re.escape(expected)}\b", run.stdout)
            if not m:
                print(f"FAIL {name}: expected PRINTF={expected}, got:\n{run.stdout}")
                failed += 1
            else:
                print(f"PASS {name:20s} -> PRINTF={expected}")
                passed += 1

        for name, src, want in MUST_FAIL:
            c_path = os.path.join(tmpdir, f"{name}.c")
            v_path = os.path.join(tmpdir, f"{name}.v")
            with open(c_path, "w") as f:
                f.write(src)
            res = subprocess.run(
                [CFABRIC, "--verilog", "--tb", "-o", v_path, c_path],
                capture_output=True, text=True,
            )
            if res.returncode == 0 or want not in res.stderr:
                print(f"FAIL {name}: expected a refusal mentioning {want!r}, "
                      f"got rc={res.returncode}")
                failed += 1
            else:
                print(f"PASS {name:20s} -> refused")
                passed += 1

    print(f"\nFPGA HLS Summary: {passed}/{passed + failed} passed")
    return 1 if failed else 0


MICRO_HLS_KERNELS = [
    (
        "rust_q8_8_hw",
        ".rs",
        """
        #[hw]
        #[pipeline(1)]
        fn q8_mac(a: i16, b: i16, acc: i16) -> i16 {
            let p: i16 = cf_q8_8_mul(a, b);
            return cf_q15_sat_add(p, acc);
        }
        fn main() {
            let r: i16 = q8_mac(384, 640, 256);
            println!("{}", r);
        }
        """,
        "1216",
        ["module q8_mac", "signed [15:0] arg0", "signed [15:0] result", "`ifndef SYNTHESIS"],
    ),
    (
        "zig_gcd16_hw",
        ".zig",
        """
        // @hls kernel
        pub fn gcd16(a: i16, b: i16) i16 {
            var x: i16 = a;
            var y: i16 = b;
            while (y != 0) {
                var t: i16 = x % y;
                x = y;
                y = t;
            }
            return x;
        }
        pub fn main() void {
            var g: i16 = gcd16(252, 105);
            std.debug.print("{d}\\n", .{g});
        }
        """,
        "21",
        ["module gcd16", "signed [15:0] arg0", "signed [15:0] result", "ST_DIV"],
    ),
    (
        "py_dot_i32_hw",
        ".py",
        """
        @hw
        def mac_i16(a: i16, b: i16, acc: i32) -> i32:
            p: i32 = a * b
            return acc + p

        def main() -> i32:
            r: i32 = mac_i16(12, 10, 5)
            print(r)
            return 0
        """,
        "125",
        ["module mac_i16", "signed [15:0] arg0", "signed [31:0] arg2", "signed [31:0] result"],
    ),
    (
        "matlab_fir_i16",
        ".m",
        """
        % @hls kernel
        acc = int16(0);
        for i = 1:4
            acc = acc + i * 2;
        end
        disp(acc);
        """,
        "20",
        ["module main", "signed [31:0] result"],
    ),
    (
        "rust_stream_i16",
        ".rs",
        """
        #[hw]
        #[stream]
        #[pipeline(1)]
        fn stream_mac(a: i16, b: i16) -> i32 {
            return a * b;
        }
        fn main() {
            let r: i32 = stream_mac(6, 7);
            println!("{}", r);
        }
        """,
        "42",
        ["// CFabric HLS: pipeline II=1", "in_valid", "in_ready", "out_valid", "out_ready", "(state == ST_DONE && out_ready)"],
    ),
]


def run_micro_hls_tests(tmpdir):
    passed = 0
    failed = 0
    for name, ext, src, expected, must_contain in MICRO_HLS_KERNELS:
        src_path = os.path.join(tmpdir, f"{name}{ext}")
        v_path = os.path.join(tmpdir, f"{name}.v")
        with open(src_path, "w") as f:
            f.write(src)

        res = subprocess.run(
            [CFABRIC, "--verilog", "--tb", "-o", v_path, src_path],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0 or not os.path.exists(v_path):
            print(f"FAIL {name}: cfabric failed: {res.stderr}")
            failed += 1
            continue

        with open(v_path) as f:
            verilog_text = f.read()
        missing = [pat for pat in must_contain if pat not in verilog_text]
        if missing:
            print(f"FAIL {name}: missing RTL patterns {missing}")
            failed += 1
            continue

        # Also compile & run natively to verify identical numeric result
        exe_path = os.path.join(tmpdir, f"{name}_nat")
        nat = subprocess.run([CFABRIC, "-o", exe_path, src_path], capture_output=True, text=True)
        if nat.returncode != 0:
            print(f"FAIL {name}: native compile failed: {nat.stderr}")
            failed += 1
            continue
        nat_run = subprocess.run([exe_path], capture_output=True, text=True)
        if nat_run.stdout.strip() != expected:
            print(f"FAIL {name}: native expected {expected}, got {nat_run.stdout!r}")
            failed += 1
            continue

        # Compile & simulate Verilog with Verilator
        tb_match = re.search(r"module\s+(tb_\w+)\s*;", verilog_text)
        top_mod = tb_match.group(1) if tb_match else "tb_main"
        obj_dir = os.path.join(tmpdir, f"obj_{name}")
        sim = subprocess.run(
            ["verilator", "--binary", "--Wno-lint", "--top-module", top_mod,
             "--Mdir", obj_dir, "-o", f"sim_{name}", v_path],
            capture_output=True,
            text=True,
        )
        if sim.returncode != 0:
            print(f"FAIL {name}: verilator failed:\n{sim.stderr}")
            failed += 1
            continue
        sim_run = subprocess.run([os.path.join(obj_dir, f"sim_{name}")], capture_output=True, text=True)
        if not sim_run.stdout.strip():
            print(f"FAIL {name}: empty verilator output")
            failed += 1
            continue
        print(f"PASS {name:20s} -> native={expected} | RTL patterns={len(must_contain)}/{len(must_contain)}")
        passed += 1
    return passed, failed


def run_mimas_v2_tests(tmpdir):
    mimas_dir = os.path.join(ROOT, "examples", "fpga", "mimas_v2")
    vga_rs = os.path.join(mimas_dir, "vga_bars.rs")
    top_vga = os.path.join(mimas_dir, "top_mimas_vga.v")
    gcd_zig = os.path.join(mimas_dir, "gcd_mimas.zig")
    top_gcd = os.path.join(mimas_dir, "top_mimas_v2.v")

    vga_v = os.path.join(tmpdir, "vga_bars.v")
    gcd_v = os.path.join(tmpdir, "gcd8.v")

    for src, out_v in [(vga_rs, vga_v), (gcd_zig, gcd_v)]:
        r = subprocess.run([CFABRIC, "--verilog", "-o", out_v, src], capture_output=True, text=True)
        if r.returncode != 0 or not os.path.exists(out_v):
            print(f"FAIL mimas_v2 compile {src}:\n{r.stderr}")
            return 0, 1

    # Lint both Mimas V2 top wrappers + generated kernels
    for name, files, top in [
        ("mimas_v2_vga_lint", [vga_v, top_vga], "top_mimas_vga"),
        ("mimas_v2_gcd_lint", [gcd_v, top_gcd], "top_mimas_v2"),
    ]:
        lint = subprocess.run(
            ["verilator", "--lint-only", "--Wno-WIDTH", "--top-module", top] + files,
            capture_output=True,
            text=True,
        )
        if lint.returncode != 0:
            print(f"FAIL {name}:\n{lint.stderr}")
            return 0, 1

    # Simulate 1 full 800-pixel VGA scanline on top_mimas_vga and verify all 8 color bars + HSYNC
    tb_v = os.path.join(tmpdir, "tb_mimas_vga.v")
    with open(tb_v, "w") as f:
        f.write(
            """module tb_mimas_vga;
    reg clk = 0;
    reg [1:0] sw = 2'b00;
    wire hsync, vsync;
    wire [2:0] red, green;
    wire [1:0] blue;
    wire [7:0] led;
    always #5 clk = ~clk;

    top_mimas_vga dut (
        .Clk(clk), .SW(sw),
        .VGA_HSYNC(hsync), .VGA_VSYNC(vsync),
        .VGA_RED(red), .VGA_GREEN(green), .VGA_BLUE(blue),
        .LED(led)
    );

    integer px;
    integer hsync_low = 0;
    reg [7:0] bars [0:7];
    initial begin
        #20 sw = 2'b01;
        // Wait 1 pixel for pipeline alignment, then sample 800 pixels (4 clks each)
        @(posedge clk);
        for (px = 0; px < 800; px = px + 1) begin
            @(posedge clk); @(posedge clk); @(posedge clk); @(posedge clk);
            if (!hsync) hsync_low = hsync_low + 1;
            if (px == 40)  bars[0] = {red, green, blue};
            if (px == 120) bars[1] = {red, green, blue};
            if (px == 200) bars[2] = {red, green, blue};
            if (px == 280) bars[3] = {red, green, blue};
            if (px == 360) bars[4] = {red, green, blue};
            if (px == 440) bars[5] = {red, green, blue};
            if (px == 520) bars[6] = {red, green, blue};
            if (px == 600) bars[7] = {red, green, blue};
        end
        $display("BARS=%02x,%02x,%02x,%02x,%02x,%02x,%02x,%02x HSYNC_LOW=%0d",
                 bars[0], bars[1], bars[2], bars[3], bars[4], bars[5], bars[6], bars[7], hsync_low);
        $finish;
    end
endmodule
"""
        )

    obj_dir = os.path.join(tmpdir, "obj_mimas_vga")
    sim = subprocess.run(
        ["verilator", "--binary", "--Wno-lint", "--top-module", "tb_mimas_vga",
         "--Mdir", obj_dir, "-o", "sim_mimas_vga", vga_v, top_vga, tb_v],
        capture_output=True,
        text=True,
    )
    if sim.returncode != 0:
        print(f"FAIL mimas_v2_vga_sim compile:\n{sim.stderr}")
        return 0, 1

    run = subprocess.run([os.path.join(obj_dir, "sim_mimas_vga")], capture_output=True, text=True)
    expected_line = "BARS=ff,fc,1f,1c,e3,e0,03,00 HSYNC_LOW=96"
    if expected_line not in run.stdout:
        print(f"FAIL mimas_v2_vga_sim: expected '{expected_line}', got:\n{run.stdout}")
        return 0, 1

    yosys = shutil.which("yosys") or ("/opt/homebrew/bin/yosys" if os.path.exists("/opt/homebrew/bin/yosys") else None)
    if yosys:
        ys = subprocess.run(
            [yosys, "-q", "-p", f"read_verilog {vga_v} {top_vga}; synth_xilinx -family xc6s -top top_mimas_vga"],
            capture_output=True,
            text=True,
        )
        if ys.returncode != 0:
            print(f"FAIL mimas_v2_vga_yosys_xc6s:\n{ys.stderr}")
            return 0, 1

    print(f"PASS {'mimas_v2_vga_bars':20s} -> {expected_line} | xc6s_synth={'ok' if yosys else 'skip'}")
    return 1, 0


if __name__ == "__main__":
    rc = main()
    if rc == 0 and shutil.which("verilator"):
        with tempfile.TemporaryDirectory() as td:
            mp, mf = run_micro_hls_tests(td)
            print(f"Micro FPGA HLS Summary: {mp}/{mp + mf} passed")
            vp, vf = run_mimas_v2_tests(td)
            print(f"Mimas V2 Spartan-6 Summary: {vp}/{vp + vf} passed")
            if mf or vf:
                rc = 1
    sys.exit(rc)
