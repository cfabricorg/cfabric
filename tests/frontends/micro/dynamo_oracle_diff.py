#!/usr/bin/env python3
"""Differential check of the DYNAMO frontend against the bfix/dynamo oracle.

The oracle is the Go DYNAMO interpreter from https://github.com/bfix/dynamo
(AGPL-3.0). It is only executed as an external program, never copied.

Usage:
    BFX_DYNAMO=/path/to/dynamo python3 tests/frontends/micro/dynamo_oracle_diff.py
    ... --world 2|3 --tolerance 2e-5

Prints the maximum relative error per run and fails when it exceeds the
tolerance. World3 is sensitive and its delayed-variable initialization is
resolved on demand by the oracle, so a few percent is expected there; the
default tolerance reports rather than fails for World3 unless --strict.
"""
import argparse
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
DECKS = os.path.join(ROOT, "examples", "dynamo")


def run(cmd, env=None, cwd=None):
    e = dict(os.environ)
    if env:
        e.update(env)
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, env=e, cwd=cwd)


def inject_print(deck, var, out_path, every_run):
    """Insert a PRINT card before each RUN (or only the first)."""
    done = False
    with open(deck) as src, open(out_path, "w") as dst:
        for line in src:
            if line.split()[:1] == ["RUN"] and (every_run or not done):
                dst.write("PRINT " + var + "\n")
                done = True
            dst.write(line)


def parse_csv(text, columns):
    blocks = []
    cur = None
    for line in text.splitlines():
        if not line.strip():
            continue
        if line.startswith("TIME;"):
            cur = []
            blocks.append(cur)
        elif cur is not None:
            values = line.split(";")
            if len(values) != len(columns):
                continue
            try:
                cur.append([float(x) for x in values])
            except ValueError:
                pass
    return blocks


def compare(name, oracle, ours):
    if len(oracle) != len(ours):
        return None, f"row count {len(oracle)} vs {len(ours)}"
    worst, where = 0.0, ""
    for y, (a, b) in enumerate(zip(oracle, ours)):
        for j, (x, z) in enumerate(zip(a, b)):
            d = abs(x - z) / max(1e-9, abs(x))
            if d > worst:
                worst, where = d, f"row {y} col {j} {x} vs {z}"
    return worst, where


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--world", choices=["2", "3", "both"], default="both")
    ap.add_argument("--tolerance", type=float, default=2e-5)
    ap.add_argument("--strict", action="store_true",
                    help="fail on World3 differences above the tolerance")
    args = ap.parse_args()

    oracle = os.environ.get("BFX_DYNAMO")
    if not oracle or not os.path.exists(oracle):
        sys.exit("set BFX_DYNAMO to the built bfix/dynamo interpreter")
    if not os.path.exists(CFABRIC):
        sys.exit("build cfabric first (make)")

    tmp = tempfile.mkdtemp(prefix="cf-dynamo-")
    failures = 0

    if args.world in ("2", "both"):
        cols = "P,POLR,CI,QL,NR"
        header = ["TIME"] + cols.split(",")
        deck_o = os.path.join(tmp, "w2-oracle.dyn")
        deck_c = os.path.join(tmp, "w2-cfabric.dyn")
        inject_print(os.path.join(DECKS, "world2.dyn"), cols, deck_o, False)
        inject_print(os.path.join(DECKS, "world2.dyn"), cols, deck_c, False)
        csv_o = os.path.join(tmp, "w2-oracle.csv")
        r = run([oracle, "-p", csv_o, deck_o])
        if r.returncode != 0:
            sys.exit(f"oracle failed on World2: {r.stderr}")
        r = run([CFABRIC, deck_c], env={"CF_DYNAMO_CSV": "1"})
        if r.returncode != 0:
            sys.exit(f"cfabric failed on World2: {r.stderr}")
        blocks_o = parse_csv(open(csv_o).read(), header)
        blocks_c = parse_csv(r.stdout, header)
        worst, where = compare("world2", blocks_o[0], blocks_c[0])
        print(f"world2: max relative error {worst:.3g} ({where})")
        if worst is None or worst > args.tolerance:
            failures += 1

    if args.world in ("3", "both"):
        cols = "POP,IOPC,FPC,PPOLX,NRFR"
        header = ["TIME"] + cols.split(",")
        deck_o = os.path.join(tmp, "w3-oracle.dyn")
        deck_c = os.path.join(tmp, "w3-cfabric.dyn")
        inject_print(os.path.join(DECKS, "world3.dyn"), cols, deck_o, True)
        inject_print(os.path.join(DECKS, "world3.dyn"), cols, deck_c, True)
        csv_o = os.path.join(tmp, "w3-oracle.csv")
        r = run([oracle, "-p", csv_o, deck_o])
        if r.returncode != 0:
            sys.exit(f"oracle failed on World3: {r.stderr}")
        blocks_o = parse_csv(open(csv_o).read(), header)
        names = [l.split(None, 1)[1].strip() for l in open(deck_c)
                 if l.split()[:1] == ["RUN"]]
        worst_all = 0.0
        for i, name in enumerate(names):
            r = run([CFABRIC, "--dynamo-run=" + name, deck_c],
                    env={"CF_DYNAMO_CSV": "1"})
            if r.returncode != 0:
                print(f"world3[{i}] {name}: FAILED {r.stderr.strip()[:120]}")
                failures += 1
                continue
            blocks_c = parse_csv(r.stdout, header)
            if not blocks_c or i >= len(blocks_o):
                print(f"world3[{i}] {name}: missing output")
                failures += 1
                continue
            worst, where = compare(name, blocks_o[i], blocks_c[0])
            worst_all = max(worst_all, worst or 0.0)
            status = "ok" if worst is not None and worst <= args.tolerance else "CHECK"
            print(f"world3[{i:2d}] {name}: max rel {0 if worst is None else worst:.3g} {status}")
        print(f"world3: worst {worst_all:.3g}")
        if args.strict and worst_all > args.tolerance:
            failures += 1

    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
