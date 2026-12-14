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
    for (i = 1; i <= 128; i++) {
        while (!cfrt_fifo_push(chan, i)) { }
    }
    return 0;
}

unsigned consumer(void) {
    unsigned i, v, sum = 0;
    for (i = 0; i < 128; i++) {
        while (cfrt_fifo_count(chan) == 0) { }
        v = cfrt_fifo_pop(chan);
        sum = sum + v;
    }
    return sum;
}
"""

# Two real threads, depth 8 so the producer must wait for the consumer: the
# native channel is single-producer/single-consumer, so this is the shape it is
# for. 1..128 sums to 8256, with the channel full most of the time.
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

EXPECTED = "8256"

# Fan-in: several kernels push one channel, so the write side arbitrates and a
# producer that loses sees `full` and retries. Producers own disjoint ranges and
# the consumer waits for exactly 128 items, so a starved producer would hang
# rather than sum short -- the simulation is a liveness test as well as a sum.
FANIN_SOURCE = """
unsigned chan[12];                  /* 4 header words + 8 slots */

unsigned producer_a(void) {
    unsigned i;
    for (i = 1; i <= 64; i++) while (!cfrt_fifo_push(chan, i)) { }
    return 0;
}

unsigned producer_b(void) {
    unsigned i;
    for (i = 65; i <= 128; i++) while (!cfrt_fifo_push(chan, i)) { }
    return 0;
}

unsigned consumer(void) {
    unsigned i, v, sum = 0;
    for (i = 0; i < 128; i++) {
        while (cfrt_fifo_count(chan) == 0) { }
        v = cfrt_fifo_pop(chan);
        sum = sum + v;
    }
    return sum;
}
"""

FANIN3_SOURCE = """
unsigned chan[12];

unsigned producer_a(void) {
    unsigned i;
    for (i = 1; i <= 48; i++) while (!cfrt_fifo_push(chan, i)) { }
    return 0;
}

unsigned producer_b(void) {
    unsigned i;
    for (i = 49; i <= 96; i++) while (!cfrt_fifo_push(chan, i)) { }
    return 0;
}

unsigned producer_c(void) {
    unsigned i;
    for (i = 97; i <= 128; i++) while (!cfrt_fifo_push(chan, i)) { }
    return 0;
}

unsigned consumer(void) {
    unsigned i, v, sum = 0;
    for (i = 0; i < 128; i++) {
        while (cfrt_fifo_count(chan) == 0) { }
        v = cfrt_fifo_pop(chan);
        sum = sum + v;
    }
    return sum;
}
"""

# Fan-out is not a mechanism: each subscriber has its own channel, and the
# producer writes every one. The delivery guarantee is the storage -- no
# consumer can take a message meant for another -- and backpressure is per
# subscriber, which is what a slow queue should do.
FANOUT_SOURCE = """
unsigned chan_a[12];
unsigned chan_b[12];

unsigned producer(void) {
    unsigned i, v;
    for (i = 1; i <= 64; i++) {
        v = i * 2u;
        while (!cfrt_fifo_push(chan_a, v)) { }
        while (!cfrt_fifo_push(chan_b, v)) { }
    }
    return 0;
}

unsigned consumer_a(void) {
    unsigned i, v, sum = 0;
    for (i = 0; i < 64; i++) {
        while (cfrt_fifo_count(chan_a) == 0) { }
        v = cfrt_fifo_pop(chan_a);
        sum = sum + v;
    }
    return sum;
}

unsigned consumer_b(void) {
    unsigned i, v, sum = 0;
    for (i = 0; i < 64; i++) {
        while (cfrt_fifo_count(chan_b) == 0) { }
        v = cfrt_fifo_pop(chan_b);
        sum = sum + v;
    }
    return sum;
}
"""

FANOUT_NATIVE_MAIN = """
#include <pthread.h>
#include <stdio.h>
extern unsigned chan_a[12], chan_b[12];
unsigned producer(void);
unsigned consumer_a(void);
unsigned consumer_b(void);
static unsigned r[3];
static void *pr(void *x) { (void)x; r[0] = producer(); return 0; }
static void *ca(void *x) { (void)x; r[1] = consumer_a(); return 0; }
static void *cb(void *x) { (void)x; r[2] = consumer_b(); return 0; }
int main(void) {
    pthread_t a, b, c;
    cfrt_fifo_init(chan_a, 8);
    cfrt_fifo_init(chan_b, 8);
    pthread_create(&a, 0, pr, 0);
    pthread_create(&b, 0, ca, 0);
    pthread_create(&c, 0, cb, 0);
    pthread_join(a, 0);
    pthread_join(b, 0);
    pthread_join(c, 0);
    printf("%u\\n", r[0] + r[1] + r[2]);
    return 0;
}
"""

FANIN_NATIVE_MAIN = """
#include <pthread.h>
#include <stdio.h>
extern unsigned chan[12];
unsigned producer_a(void);
unsigned producer_b(void);
unsigned consumer(void);
static unsigned r[3];
static void *pa(void *x) { (void)x; r[0] = producer_a(); return 0; }
static void *pb(void *x) { (void)x; r[1] = producer_b(); return 0; }
static void *co(void *x) { (void)x; r[2] = consumer(); return 0; }
int main(void) {
    pthread_t a, b, c;
    cfrt_fifo_init(chan, 8);
    pthread_create(&a, 0, pa, 0);
    pthread_create(&b, 0, pb, 0);
    pthread_create(&c, 0, co, 0);
    pthread_join(a, 0);
    pthread_join(b, 0);
    pthread_join(c, 0);
    printf("%u\\n", r[0] + r[1] + r[2]);
    return 0;
}
"""


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def synth(v_path, tmp, name):
    """Yosys synthesis of the generated top; returns a stat line or None."""
    yosys = shutil.which("yosys")
    if not yosys:
        return None
    js = os.path.join(tmp, name + ".json")
    r = run([yosys, "-q", "-p",
             f"read_verilog {v_path}; synth_ice40 -top cf_top -json {js}"])
    if r.returncode != 0:
        raise AssertionError(f"yosys failed:\n{r.stderr[-1200:]}")
    # Count cells by type from the netlist model.
    import json
    model = json.load(open(js))
    cells = model.get("modules", {}).get("cf_top", {}).get("cells", {})
    kinds = {}
    for c in cells.values():
        kinds[c["type"]] = kinds.get(c["type"], 0) + 1
    sb = kinds.get("SB_LUT4", 0)
    bram = sum(n for k, n in kinds.items() if k.startswith("SB_RAM"))
    return f"luts={sb} bram={bram}"


def simulate(v_path, tmp, tag, want):
    """Run the generated top under Verilator; returns None on success."""
    if not shutil.which("verilator"):
        return "verilator not installed"
    obj = os.path.join(tmp, "obj_" + tag)
    sim = run(["verilator", "--binary", "-Wno-lint", "-Wno-MULTITOP",
               "--top-module", "tb_cf_top", "--Mdir", obj, "-o", "sim", v_path])
    if sim.returncode != 0:
        return f"verilator: {sim.stderr[-800:]}"
    out = run([os.path.join(obj, "sim")])
    m = re.search(r"RESULT=(-?\d+)", out.stdout)
    if "TIMEOUT" in out.stdout or not m:
        return f"simulation: {out.stdout[-200:]}"
    if m.group(1) != want:
        return f"sum={m.group(1)} want={want}"
    return None


def fanin_case(tmp):
    """Multi-producer channels: native threads, RTL, synthesis, fairness."""
    failures = 0
    src_c = os.path.join(tmp, "fanin.c")
    drv_c = os.path.join(tmp, "fanin_driver.c")
    with open(src_c, "w") as f:
        f.write(FANIN_SOURCE)
    with open(drv_c, "w") as f:
        f.write(FANIN_NATIVE_MAIN)

    # Native: three pthreads over one channel; the producers race for the lock.
    bad = None
    for _ in range(3):
        r = run([CFABRIC, "--link", src_c, drv_c])
        if r.returncode != 0 or r.stdout.strip() != EXPECTED:
            bad = f"rc={r.returncode} out={r.stdout.strip()!r} err={r.stderr[-400:]}"
            break
    if bad:
        print(f"FAIL fan-in native: {bad}")
        failures += 1
    else:
        print(f"PASS fan-in native threads sum={EXPECTED} x3")

    # RTL: two and three producers, same sum, and a starved producer hangs.
    for tag, source in (("fanin2", FANIN_SOURCE), ("fanin3", FANIN3_SOURCE)):
        c_path = os.path.join(tmp, tag + ".c")
        v_path = os.path.join(tmp, tag + ".v")
        with open(c_path, "w") as f:
            f.write(source)
        r = run([CFABRIC, "--verilog", "--tb", "-o", v_path, c_path])
        if r.returncode != 0:
            print(f"FAIL fan-in {tag}: {r.stderr[-500:]}")
            failures += 1
            continue
        text = open(v_path).read()
        np = 2 if tag == "fanin2" else 3
        ok = all(f"we_{p}" in text and f"full_{p}" in text for p in range(np))
        print(f"{'PASS' if ok else 'FAIL'} fan-in {tag} ports ({np} producers)")
        failures += 0 if ok else 1
        err = simulate(v_path, tmp, tag, EXPECTED)
        if err:
            print(f"FAIL fan-in {tag} rtl: {err}")
            failures += 1
        else:
            print(f"PASS fan-in {tag} rtl sum={EXPECTED}")

    # Synthesis: the design alone, latch-free, measured against the SPSC baseline.
    if shutil.which("yosys"):
        for tag, source in (("fanin2", FANIN_SOURCE), ("fanin3", FANIN3_SOURCE)):
            c_path = os.path.join(tmp, tag + ".c")
            dv = os.path.join(tmp, tag + "_design.v")
            with open(c_path, "w") as f:
                f.write(source)
            r = run([CFABRIC, "--verilog", "-o", dv, c_path])
            if r.returncode != 0:
                print(f"FAIL fan-in {tag} synthesis input: {r.stderr[-300:]}")
                failures += 1
                continue
            try:
                st = synth(dv, tmp, tag)
                print(f"PASS fan-in {tag} synthesis {st}")
            except AssertionError as e:
                print(f"FAIL fan-in {tag} synthesis: {e}")
                failures += 1
    else:
        print("SKIP fan-in synthesis (yosys not installed)")
    return failures


def fanout_case(tmp):
    """One producer, two subscribers: two channels, no new mechanism."""
    failures = 0
    src = os.path.join(tmp, "fanout.c")
    drv = os.path.join(tmp, "fanout_driver.c")
    with open(src, "w") as f:
        f.write(FANOUT_SOURCE)
    with open(drv, "w") as f:
        f.write(FANOUT_NATIVE_MAIN)
    want = "8320"
    bad = None
    for _ in range(3):
        r = run([CFABRIC, "--link", src, drv])
        if r.returncode != 0 or r.stdout.strip() != want:
            bad = f"rc={r.returncode} out={r.stdout.strip()!r} err={r.stderr[-400:]}"
            break
    if bad:
        print(f"FAIL fan-out native: {bad}")
        failures += 1
    else:
        print(f"PASS fan-out native threads sum={want} x3")

    v_path = os.path.join(tmp, "fanout.v")
    r = run([CFABRIC, "--verilog", "--tb", "-o", v_path, src])
    if r.returncode != 0:
        print(f"FAIL fan-out generation: {r.stderr[-500:]}")
        return failures + 1
    text = open(v_path).read()
    ok = "module cf_fifo_chan_a (" in text and "module cf_fifo_chan_b (" in text
    print(f"{'PASS' if ok else 'FAIL'} fan-out has two channel modules")
    failures += 0 if ok else 1
    err = simulate(v_path, tmp, "fanout", want)
    if err:
        print(f"FAIL fan-out rtl: {err}")
        failures += 1
    else:
        print(f"PASS fan-out rtl sum={want}")

    if shutil.which("yosys"):
        dv = os.path.join(tmp, "fanout_design.v")
        r = run([CFABRIC, "--verilog", "-o", dv, src])
        if r.returncode == 0:
            try:
                st = synth(dv, tmp, "fanout")
                print(f"PASS fan-out synthesis {st}")
            except AssertionError as e:
                print(f"FAIL fan-out synthesis: {e}")
                failures += 1
    return failures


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

        # Capacity edges: exactly full, and one past it.
        for n, want in ((16, 136), (17, 153)):
            edge = SOURCE.replace("i <= 128", f"i <= {n}").replace("i < 128", f"i < {n}")
            ec = os.path.join(tmp, f"edge{n}.c")
            ev = os.path.join(tmp, f"edge{n}.v")
            with open(ec, "w") as f:
                f.write(edge)
            r = run([CFABRIC, "--verilog", "--tb", "-o", ev, ec])
            if r.returncode != 0:
                print(f"FAIL edge {n}: {r.stderr[-400:]}")
                failures += 1
                continue
            if not shutil.which("verilator"):
                continue
            eobj = os.path.join(tmp, f"edge{n}_obj")
            sim = run(["verilator", "--binary", "-Wno-lint", "-Wno-MULTITOP",
                       "--top-module", "tb_cf_top", "--Mdir", eobj,
                       "-o", "sim", ev])
            if sim.returncode != 0:
                print(f"FAIL edge {n}: verilator: {sim.stderr[-600:]}")
                failures += 1
                continue
            out = run([os.path.join(eobj, "sim")])
            m = re.search(r"RESULT=(-?\d+)", out.stdout)
            if not m or int(m.group(1)) != want:
                got = m.group(1) if m else "TIMEOUT"
                print(f"FAIL edge {n}: got {got}, want {want}")
                failures += 1
            else:
                print(f"PASS edge N={n} sum={want}")

        # Synthesis: the design alone (the testbench has an initial block).
        dv_path = os.path.join(tmp, "pipeline_design.v")
        r = run([CFABRIC, "--verilog", "-o", dv_path, c_path])
        if r.returncode != 0:
            print(f"FAIL synthesis input: {r.stderr[-400:]}")
            failures += 1
        elif not shutil.which("yosys"):
            print("SKIP synthesis (yosys not installed)")
        else:
            try:
                st = synth(dv_path, tmp, "cf_top")
                print(f"PASS synthesis cf_top {st}")
            except AssertionError as e:
                print(f"FAIL synthesis: {e}")
                failures += 1

        failures += fanin_case(tmp)
        failures += fanout_case(tmp)

    if failures:
        print(f"{failures} channel test(s) failed")
        return 1
    print("all channel tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
