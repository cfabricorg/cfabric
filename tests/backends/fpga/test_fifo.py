#!/usr/bin/env python3
"""Phase D: a channel between two FSMDs.

A `cfrt_fifo_*` capability is a *port* capability: in RTL a kernel that pushes
gets `chan_we/chan_wdata/chan_full`, a kernel that pops gets
`chan_re/chan_rdata/chan_count`, and the compiler emits one `cf_fifo_<name>`
module plus a `cf_top` that instantiates every kernel and wires the channel
between them. Natively the same global array is a ring, so the two backends must
agree on the drained sum.

A consumer that exits on an empty channel races its producer, so the kernels
below loop a known count and spin until data arrives -- the shape a concurrent
pipeline needs.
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
    for (i = 1; i <= 32; i++) {
        while (!cfrt_fifo_push(chan, i)) { }
    }
    return 0;
}

unsigned consumer(void) {
    unsigned i, v, sum = 0;
    for (i = 0; i < 32; i++) {
        while (cfrt_fifo_count(chan) == 0) { }
        v = cfrt_fifo_pop(chan);
        sum = sum + v;
    }
    return sum;
}
"""

# Two real threads, depth 8 so the producer must wait for the consumer: the
# native channel is single-producer/single-consumer, so this is the shape it is
# for. 1..32 sums to 528; the depth-16 channel deadlocks above 46 items,
# which is recorded in docs/rt-runtime.md.
NATIVE_MAIN = """
#include <pthread.h>
#include <stdio.h>
extern unsigned chan[20];
unsigned producer(void);
unsigned consumer(void);
static unsigned r[2];
static void *pr(void *x) { (void)x; r[0] = producer(); return 0; }
static void *co(void *x) { (void)x; r[1] = consumer(); return 0; }
int main(void) {
    pthread_t a, b;
    cfrt_fifo_init(chan, 8);
    pthread_create(&a, 0, pr, 0);
    pthread_create(&b, 0, co, 0);
    pthread_join(a, 0);
    pthread_join(b, 0);
    printf("%u\\n", r[0] + r[1]);
    return 0;
}
"""

EXPECTED = "528"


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

        r = run([CFABRIC, "--verilog", "--tb", "-o", v_path, c_path])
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
            "generated top": "module cf_top (" in vtext,
            "generated testbench": "module tb_cf_top;" in vtext,
            "no capability module": "module cfrt_fifo_push (" not in vtext,
            "sticky completion": "assign done = &seen;" in vtext,
        }
        for what, ok in checks.items():
            print(f"{'PASS' if ok else 'FAIL'} {what}")
            failures += 0 if ok else 1

        # Native: two pthreads over the same global array.
        src_c = os.path.join(tmp, "src.c")
        drv_c = os.path.join(tmp, "driver.c")
        with open(src_c, "w") as f:
            f.write(SOURCE)
        with open(drv_c, "w") as f:
            f.write(NATIVE_MAIN)
        runs = []
        bad = None
        for _ in range(3):
            r = run([CFABRIC, "--link", src_c, drv_c])
            out = r.stdout.strip()
            runs.append(out)
            if r.returncode != 0 or out != EXPECTED:
                bad = f"rc={r.returncode} out={out!r} err={r.stderr[-400:]}"
                break
        if bad:
            print(f"FAIL native (threads): {bad}")
            failures += 1
        else:
            print(f"PASS native threads sum={EXPECTED} x3")

        # RTL: the generated top drives both kernels concurrently.
        if not shutil.which("verilator"):
            print("SKIP verilator not installed")
        else:
            obj = os.path.join(tmp, "obj")
            sim = run(["verilator", "--binary", "-Wno-lint", "-Wno-MULTITOP",
                       "--top-module", "tb_cf_top", "--Mdir", obj, "-o", "sim", v_path])
            if sim.returncode != 0:
                print(f"FAIL verilator: {sim.stderr[-1500:]}")
                failures += 1
            else:
                out = run([os.path.join(obj, "sim")])
                m = re.search(r"RESULT=(-?\d+)", out.stdout)
                if "TIMEOUT" in out.stdout or not m:
                    print(f"FAIL simulation: {out.stdout[-300:]}")
                    failures += 1
                elif m.group(1) != EXPECTED:
                    print(f"FAIL rtl sum={m.group(1)} want={EXPECTED}")
                    failures += 1
                else:
                    print(f"PASS rtl sum={EXPECTED}")

    if failures:
        print(f"{failures} channel test(s) failed")
        return 1
    print("all channel tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
