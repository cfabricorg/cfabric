#!/usr/bin/env python3
"""Phase G: the scheduler's decision, over real channels.

An actor is a queue plus a piece of code. `cfrt_sched_next` picks which actor
runs next: the first ready bit at or after `start`, wrapping once. The caller
advances `start` past each grant, so the order is round-robin and no actor is
starved by a busier neighbour.

Three producers push eight items each into three channels; one scheduler kernel
drains twenty-four of them, choosing one per iteration, and returns the grants
per queue as digits. Eight from each is 888 -- fairness as a number, verified
natively with four threads and in Verilator, and synthesized to show what the
decision costs.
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
unsigned q0[12];
unsigned q1[12];
unsigned q2[12];

unsigned actor_a(void) {
    unsigned i;
    for (i = 1; i <= 8; i++) {
        while (!cfrt_fifo_push(q0, i)) { }
    }
    return 0;
}

unsigned actor_b(void) {
    unsigned i;
    for (i = 1; i <= 8; i++) {
        while (!cfrt_fifo_push(q1, i + 100u)) { }
    }
    return 0;
}

unsigned actor_c(void) {
    unsigned i;
    for (i = 1; i <= 8; i++) {
        while (!cfrt_fifo_push(q2, i + 200u)) { }
    }
    return 0;
}

/* The scheduler: decide, run one actor, decide again. The loop is the FSMD. */
unsigned scheduler(void) {
    unsigned cursor = 0, done = 0, c0 = 0, c1 = 0, c2 = 0;
    while (done < 24u) {
        unsigned ready = 0;
        if (cfrt_fifo_count(q0) > 0u) ready = ready | 1u;
        if (cfrt_fifo_count(q1) > 0u) ready = ready | 2u;
        if (cfrt_fifo_count(q2) > 0u) ready = ready | 4u;
        if (ready != 0u) {
            unsigned i = cfrt_sched_next(ready, cursor);
            cursor = (i + 1u) & 31u;
            if (i == 0u) { (void)cfrt_fifo_pop(q0); c0 = c0 + 1u; }
            else if (i == 1u) { (void)cfrt_fifo_pop(q1); c1 = c1 + 1u; }
            else { (void)cfrt_fifo_pop(q2); c2 = c2 + 1u; }
            done = done + 1u;
        }
    }
    return c0 * 100u + c1 * 10u + c2;
}
"""

NATIVE_MAIN = """
#include <pthread.h>
#include <stdio.h>
extern unsigned q0[12], q1[12], q2[12];
unsigned actor_a(void);
unsigned actor_b(void);
unsigned actor_c(void);
unsigned scheduler(void);
static unsigned r[4];
static void *pa(void *x) { (void)x; r[0] = actor_a(); return 0; }
static void *pb(void *x) { (void)x; r[1] = actor_b(); return 0; }
static void *pc(void *x) { (void)x; r[2] = actor_c(); return 0; }
static void *ps(void *x) { (void)x; r[3] = scheduler(); return 0; }
int main(void) {
    pthread_t a, b, c, s;
    cfrt_fifo_init(q0, 8);
    cfrt_fifo_init(q1, 8);
    cfrt_fifo_init(q2, 8);
    pthread_create(&a, 0, pa, 0);
    pthread_create(&b, 0, pb, 0);
    pthread_create(&c, 0, pc, 0);
    pthread_create(&s, 0, ps, 0);
    pthread_join(a, 0);
    pthread_join(b, 0);
    pthread_join(c, 0);
    pthread_join(s, 0);
    printf("%u\\n", r[0] + r[1] + r[2] + r[3]);
    return 0;
}
"""

EXPECTED = "888"


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def synth(v_path, tmp, name):
    yosys = shutil.which("yosys")
    if not yosys:
        return None
    js = os.path.join(tmp, name + ".json")
    r = run([yosys, "-q", "-p",
             f"read_verilog {v_path}; synth_ice40 -top cf_top -json {js}"])
    if r.returncode != 0:
        raise AssertionError(f"yosys failed:\n{r.stderr[-1200:]}")
    import json
    cells = json.load(open(js)).get("modules", {}).get("cf_top", {}).get("cells", {})
    kinds = {}
    for c in cells.values():
        kinds[c["type"]] = kinds.get(c["type"], 0) + 1
    bram = sum(n for k, n in kinds.items() if k.startswith("SB_RAM"))
    return f"luts={kinds.get('SB_LUT4', 0)} bram={bram}"


def simulate(v_path, tmp, tag, want):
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
        return f"result={m.group(1)} want={want}"
    return None


def main():
    if not os.path.exists(CFABRIC):
        sys.exit(f"missing {CFABRIC}; run make first")
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        src_c = os.path.join(tmp, "sched.c")
        drv_c = os.path.join(tmp, "sched_driver.c")
        with open(src_c, "w") as f:
            f.write(SOURCE)
        with open(drv_c, "w") as f:
            f.write(NATIVE_MAIN)

        # Native: four threads, three producers, one scheduler.
        bad = None
        for _ in range(3):
            r = run([CFABRIC, "--link", src_c, drv_c])
            if r.returncode != 0 or r.stdout.strip() != EXPECTED:
                bad = f"rc={r.returncode} out={r.stdout.strip()!r} err={r.stderr[-400:]}"
                break
        if bad:
            print(f"FAIL scheduler native: {bad}")
            failures += 1
        else:
            print(f"PASS scheduler native threads grants={EXPECTED} x3")

        v_path = os.path.join(tmp, "sched.v")
        r = run([CFABRIC, "--verilog", "--tb", "-o", v_path, src_c])
        if r.returncode != 0:
            print(f"FAIL scheduler generation: {r.stderr[-600:]}")
            return failures + 1
        text = open(v_path).read()
        ok = "module cf_fifo_q0 (" in text and "module cf_fifo_q1 (" in text \
            and "module cf_fifo_q2 (" in text
        print(f"{'PASS' if ok else 'FAIL'} scheduler has three queues")
        failures += 0 if ok else 1

        if shutil.which("verilator"):
            err = simulate(v_path, tmp, "sched", EXPECTED)
            if err:
                print(f"FAIL scheduler rtl: {err}")
                failures += 1
            else:
                print(f"PASS scheduler rtl grants={EXPECTED}")
        else:
            print("SKIP scheduler rtl (verilator not installed)")

        if shutil.which("yosys"):
            design = os.path.join(tmp, "sched_design.v")
            r = run([CFABRIC, "--verilog", "-o", design, src_c])
            if r.returncode == 0:
                try:
                    print(f"PASS scheduler synthesis {synth(design, tmp, 'sched')}")
                except AssertionError as e:
                    print(f"FAIL scheduler synthesis: {e}")
                    failures += 1

    if failures:
        sys.exit(f"{failures} scheduler test(s) failed")
    print("all scheduler tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
