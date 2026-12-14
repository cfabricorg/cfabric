#!/usr/bin/env python3
"""Phase D: a channel between two FSMDs.

A `cfrt_fifo_*` capability is a *port* capability: in RTL a kernel that pushes
gets `chan_we/chan_wdata/chan_full`, a kernel that pops gets
`chan_re/chan_rdata/chan_count`, and one `cf_fifo_<name>` module in the top
connects them. Natively the same global array is a ring, so the two backends
must agree on the drained sum.

The top-level design is hand-written here on purpose: the compiler does not yet
generate one for a multi-kernel design (that is the next slice), and this file
is what proves the port contract before that lands.
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")

SOURCE = """
unsigned chan[20];                  /* 4 header words + 16 slots */

unsigned producer(void) {
    unsigned i;
    for (i = 1; i <= 5; i++) {
        while (!cfrt_fifo_push(chan, i * 3)) { }
    }
    return 0;
}

unsigned consumer(void) {
    unsigned v, sum = 0;
    while (cfrt_fifo_count(chan) != 0) {
        v = cfrt_fifo_pop(chan);
        sum = sum + v;
    }
    return sum;
}
"""

NATIVE_MAIN = """
#include <stdio.h>
extern unsigned chan[20];
unsigned producer(void);
unsigned consumer(void);
int main(void) {
    cfrt_fifo_init(chan, 16);
    producer();
    printf("%u\\n", consumer());
    return 0;
}
"""

TB = """
module tb_pipeline;
    reg clk = 0;
    reg rst_n = 0;
    always #5 clk = ~clk;

    reg p_start = 0;
    wire p_done;
    wire p_we; wire [31:0] p_wdata; wire p_full;

    reg c_start = 0;
    wire c_done;
    wire c_re; wire [31:0] c_rdata; wire [4:0] c_count;

    producer up (
        .clk(clk), .rst_n(rst_n), .start(p_start),
        .chan_we(p_we), .chan_wdata(p_wdata), .chan_full(p_full),
        .done(p_done)
    );

    consumer down (
        .clk(clk), .rst_n(rst_n), .start(c_start),
        .chan_re(c_re), .chan_rdata(c_rdata), .chan_count(c_count),
        .done(c_done)
    );

    cf_fifo_chan fifo0 (
        .clk(clk), .rst_n(rst_n),
        .we(p_we), .wdata(p_wdata), .full(p_full),
        .re(c_re), .rdata(c_rdata), .count(c_count)
    );

    initial begin
        #2000000 $display("TIMEOUT"); $finish;
    end

    initial begin
        #12 rst_n = 1;
        p_start = 1; #10 p_start = 0;
        wait(p_done);
        #20;
        c_start = 1; #10 c_start = 0;
        wait(c_done);
        #20 $display("TOTAL=%0d", down.result);
        $finish;
    end
endmodule
"""


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def main():
    if not os.path.exists(CFABRIC):
        sys.exit(f"missing {CFABRIC}; run make first")
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        c_path = os.path.join(tmp, "pipeline.c")
        v_path = os.path.join(tmp, "pipeline.v")
        with open(c_path, "w") as f:
            f.write(SOURCE)

        # 1. RTL: ports and the channel module must exist, and the capability
        #    cores themselves must not be emitted.
        r = run([CFABRIC, "--verilog", "-o", v_path, c_path])
        if r.returncode != 0:
            print(f"FAIL cfabric --verilog: {r.stderr[-800:]}")
            return 1
        vtext = open(v_path).read()
        checks = {
            "producer port chan_we": "output reg         chan_we" in vtext,
            "producer port chan_full": "input  wire        chan_full" in vtext,
            "consumer port chan_re": "output reg         chan_re" in vtext,
            "consumer port chan_count": "chan_count" in vtext,
            "channel module": "module cf_fifo_chan (" in vtext,
            "no capability module": "module cfrt_fifo_push (" not in vtext,
        }
        for what, ok in checks.items():
            if ok:
                print(f"PASS {what}")
            else:
                print(f"FAIL {what}")
                failures += 1

        # 2. Native: the same global array, single-threaded.
        nat_c = os.path.join(tmp, "native.c")
        with open(nat_c, "w") as f:
            f.write(SOURCE + NATIVE_MAIN)
        r = run([CFABRIC, nat_c])
        native = r.stdout.strip()
        if r.returncode != 0 or native != "45":
            print(f"FAIL native: rc={r.returncode} out={native!r} err={r.stderr[-400:]}")
            failures += 1
        else:
            print("PASS native sum=45")

        # 3. Verilator: the hand-written top wires the two kernels together.
        if not shutil.which("verilator"):
            print("SKIP verilator not installed")
        else:
            tb_path = os.path.join(tmp, "pipeline_tb.v")
            with open(tb_path, "w") as f:
                f.write(TB)
            obj = os.path.join(tmp, "obj")
            sim = run(["verilator", "--binary", "-Wno-lint", "-Wno-MULTITOP",
                       "--top-module", "tb_pipeline", "--Mdir", obj,
                       "-o", "sim", v_path, tb_path])
            if sim.returncode != 0:
                print(f"FAIL verilator: {sim.stderr[-1500:]}")
                failures += 1
            else:
                out = run([os.path.join(obj, "sim")])
                m = re.search(r"TOTAL=(-?\d+)", out.stdout)
                if "TIMEOUT" in out.stdout or not m:
                    print(f"FAIL simulation: {out.stdout[-300:]}")
                    failures += 1
                elif int(m.group(1)) != 45:
                    print(f"FAIL rtl sum={m.group(1)} native={native}")
                    failures += 1
                else:
                    print("PASS rtl sum=45")

    if failures:
        print(f"{failures} channel test(s) failed")
        return 1
    print("all channel tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
