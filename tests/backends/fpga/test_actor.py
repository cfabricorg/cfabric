#!/usr/bin/env python3
"""Phase G (S5a): actor runtime over mailboxes and the round-robin scheduler.

The actor API is deliberately a thin face over the channel and scheduler
mechanisms that already exist:

    cfrt_actor_init(chan, depth)     reset a mailbox
    cfrt_actor_send(chan, value)     nonblocking enqueue, 1 stored / 0 full
    cfrt_actor_recv(chan)            dequeue one message
    cfrt_actor_ready(chan)           mailbox has a message
    cfrt_actor_next(ready, cursor)   next ready actor, round-robin

Two designs exercise the contract.  The first pushes 128 messages through a
depth-8 mailbox, so the producer has to respect backpressure and the consumer
must poll `ready` before receiving.  The second runs three producer actors and
one stateful scheduler: the scheduler polls each mailbox with `ready`, chooses
the next actor with `next`, receives with `recv`, and keeps per-actor counters
and sums across messages.  Both are checked natively with pthreads and in
Verilator; synthesis checks that each mailbox still becomes exactly one channel
module (no duplicate BRAM or arbiter).
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")

MAILBOX_SOURCE = """
unsigned mailbox[12];               /* 4 header words + 8 slots */

unsigned producer(void) {
    unsigned i;
    for (i = 1; i <= 128; i++) {
        while (!cfrt_actor_send(mailbox, i)) { }
    }
    return 0;
}

unsigned consumer(void) {
    unsigned i, v, sum = 0;
    for (i = 0; i < 128; i++) {
        while (!cfrt_actor_ready(mailbox)) { }
        v = cfrt_actor_recv(mailbox);
        sum = sum + v;
    }
    if (cfrt_actor_ready(mailbox)) return 0;
    return sum;
}
"""

MAILBOX_NATIVE_MAIN = """
#include <pthread.h>
#include <stdio.h>
extern unsigned mailbox[12];
unsigned producer(void);
unsigned consumer(void);
static unsigned r[2];
static void *pr(void *x) { (void)x; r[0] = producer(); return 0; }
static void *co(void *x) { (void)x; r[1] = consumer(); return 0; }
int main(void) {
    pthread_t a, b;
    cfrt_actor_init(mailbox, 8);
    pthread_create(&a, 0, pr, 0);
    pthread_create(&b, 0, co, 0);
    pthread_join(a, 0);
    pthread_join(b, 0);
    printf("%u\\n", r[0] + r[1]);
    return 0;
}
"""

MAILBOX_EXPECTED = "8256"

SCHED_SOURCE = """
unsigned q0[12];
unsigned q1[12];
unsigned q2[12];

unsigned actor_a(void) {
    unsigned i;
    for (i = 1; i <= 8; i++) {
        while (!cfrt_actor_send(q0, i)) { }
    }
    return 0;
}

unsigned actor_b(void) {
    unsigned i;
    for (i = 1; i <= 8; i++) {
        while (!cfrt_actor_send(q1, i + 100u)) { }
    }
    return 0;
}

unsigned actor_c(void) {
    unsigned i;
    for (i = 1; i <= 8; i++) {
        while (!cfrt_actor_send(q2, i + 200u)) { }
    }
    return 0;
}

/* The scheduler is an actor too: its state (cursor, counts, sums) survives
 * from one granted actor to the next. */
unsigned scheduler(void) {
    unsigned cursor = 0, done = 0;
    unsigned c0 = 0, c1 = 0, c2 = 0;
    unsigned s0 = 0, s1 = 0, s2 = 0;
    while (done < 24u) {
        unsigned ready = 0;
        if (cfrt_actor_ready(q0)) ready = ready | 1u;
        if (cfrt_actor_ready(q1)) ready = ready | 2u;
        if (cfrt_actor_ready(q2)) ready = ready | 4u;
        if (ready != 0u) {
            unsigned i = cfrt_actor_next(ready, cursor);
            cursor = (i + 1u) & 31u;
            if (i == 0u) {
                s0 = s0 + cfrt_actor_recv(q0);
                c0 = c0 + 1u;
            } else if (i == 1u) {
                s1 = s1 + cfrt_actor_recv(q1);
                c1 = c1 + 1u;
            } else {
                s2 = s2 + cfrt_actor_recv(q2);
                c2 = c2 + 1u;
            }
            done = done + 1u;
        }
    }
    return (c0 * 100u + c1 * 10u + c2) * 100000u + s0 + s1 + s2;
}
"""

SCHED_NATIVE_MAIN = """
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
    cfrt_actor_init(q0, 8);
    cfrt_actor_init(q1, 8);
    cfrt_actor_init(q2, 8);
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

# Fairness digits 888 in the high part, plus 36 + 836 + 1636 = 2508 from the
# messages each actor received.
SCHED_EXPECTED = "88802508"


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
    if not shutil.which("verilator"):
        return "verilator not installed"
    obj = os.path.join(tmp, "obj_" + tag)
    sim = run(["verilator", "--binary", "-Wno-lint", "-Wno-MULTITOP",
               "--top-module", "tb_cf_top", "--Mdir", obj, "-o", "sim", v_path])
    if sim.returncode != 0:
        return f"verilator: {sim.stderr[-1200:]}"
    out = run([os.path.join(obj, "sim")])
    if "TIMEOUT" in out.stdout:
        return f"simulation timed out: {out.stdout[-300:]}"
    m = re.search(r"RESULT=(-?\d+)", out.stdout)
    if not m:
        return f"missing RESULT: {out.stdout[-300:]}"
    if m.group(1) != want:
        return f"result={m.group(1)} want={want}"
    return None


def run_design(tmp, tag, source, driver, want, channels):
    failures = 0
    src_c = os.path.join(tmp, tag + ".c")
    drv_c = os.path.join(tmp, tag + "_driver.c")
    with open(src_c, "w") as f:
        f.write(source)
    with open(drv_c, "w") as f:
        f.write(driver)

    bad = None
    for _ in range(3):
        r = run([CFABRIC, "--link", src_c, drv_c])
        if r.returncode != 0 or r.stdout.strip() != want:
            bad = f"rc={r.returncode} out={r.stdout.strip()!r} err={r.stderr[-500:]}"
            break
    if bad:
        print(f"FAIL actor {tag} native: {bad}")
        failures += 1
    else:
        print(f"PASS actor {tag} native threads result={want} x3")

    v_path = os.path.join(tmp, tag + ".v")
    r = run([CFABRIC, "--verilog", "--tb", "-o", v_path, src_c])
    if r.returncode != 0:
        print(f"FAIL actor {tag} generation: {r.stderr[-800:]}")
        return failures + 1
    text = open(v_path).read()
    module_count = text.count("module cf_fifo_")
    wrappers = ("cfrt_actor_init", "cfrt_actor_send", "cfrt_actor_recv",
                "cfrt_actor_ready")
    ok = module_count == channels and not any(
        f"module {name} (" in text for name in wrappers)
    print(f"{'PASS' if ok else 'FAIL'} actor {tag} channel modules={module_count}"
          f" expected={channels}")
    failures += 0 if ok else 1

    err = simulate(v_path, tmp, tag, want)
    if err:
        print(f"FAIL actor {tag} rtl: {err}")
        failures += 1
    else:
        print(f"PASS actor {tag} rtl result={want}")

    if shutil.which("yosys"):
        design = os.path.join(tmp, tag + "_design.v")
        r = run([CFABRIC, "--verilog", "-o", design, src_c])
        if r.returncode != 0:
            print(f"FAIL actor {tag} synthesis input: {r.stderr[-500:]}")
            failures += 1
        else:
            try:
                stats = synth(design, tmp, tag)
                print(f"PASS actor {tag} synthesis {stats}")
            except AssertionError as e:
                print(f"FAIL actor {tag} synthesis: {e}")
                failures += 1
    else:
        print(f"SKIP actor {tag} synthesis (yosys not installed)")
    return failures


def main():
    if not os.path.exists(CFABRIC):
        sys.exit(f"missing {CFABRIC}; run make first")
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        failures += run_design(tmp, "mailbox", MAILBOX_SOURCE, MAILBOX_NATIVE_MAIN,
                               MAILBOX_EXPECTED, 1)
        failures += run_design(tmp, "scheduler", SCHED_SOURCE, SCHED_NATIVE_MAIN,
                               SCHED_EXPECTED, 3)
    if failures:
        sys.exit(f"{failures} actor test(s) failed")
    print("all actor tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
