#!/usr/bin/env python3
"""Regression budgets for generated RTL size and tool cost.

The fixture programs pin the two hot shapes from Phases 2.1/2.2:

  * generic_protocol_rtl -- generic protocol dispatch, existential calls, the
    shared copy/fill helpers and the bounded arenas
  * field_cow_rtl -- String/[Int] fields, copy-on-write mutation and printing

For each fixture this records IR node count, generated Verilog lines/bytes,
Verilator compile time, and (when Yosys is installed) iCE40 synthesis time and
LUT/BRAM counts. The limits are regression ceilings, not performance goals;
they leave headroom for local tool changes while catching a return of the old
expanded-copy / O(nodes*calls) bloat.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
FIXTURES = os.path.join(os.path.dirname(__file__), "fixtures")

BUDGETS = {
    "generic_protocol_rtl": {
        "nodes": 900,
        "native_code_bytes": 4096,
        "verilog_lines": 4000,
        "verilator_seconds": 30.0,
        "yosys_seconds": 50.0,
        "luts": 12000,
        "bram": 16,
    },
    "field_cow_rtl": {
        "nodes": 400,
        "native_code_bytes": 2048,
        "verilog_lines": 1800,
        "verilator_seconds": 25.0,
        "yosys_seconds": 20.0,
        "luts": 6000,
        "bram": 12,
    },
}


def run(cmd, **kwargs):
    return subprocess.run(cmd, capture_output=True, text=True, **kwargs)


def measure(name, tmp):
    source = os.path.join(FIXTURES, name + ".swift")
    verilog = os.path.join(tmp, name + ".v")
    tb_verilog = os.path.join(tmp, name + "_tb.v")

    stats = run([CFABRIC, "--stats", "--lang=swift", source])
    if stats.returncode != 0:
        raise AssertionError(f"{name}: --stats failed: {stats.stderr.strip()}")
    m = re.search(r"nodes=(\d+)", stats.stderr)
    nodes = int(m.group(1)) if m else -1
    m = re.search(r"code=(\d+)\s*B", stats.stderr)
    code_bytes = int(m.group(1)) if m else -1

    t0 = time.perf_counter()
    emitted = run([CFABRIC, "--verilog", "--lang=swift", "-o", verilog, source])
    gen_s = time.perf_counter() - t0
    if emitted.returncode != 0:
        raise AssertionError(f"{name}: verilog emit failed: {emitted.stderr.strip()}")
    lines = len(open(verilog).read().splitlines())
    size = os.path.getsize(verilog)

    tb = run([CFABRIC, "--verilog", "--tb", "--lang=swift", "-o", tb_verilog, source])
    if tb.returncode != 0:
        raise AssertionError(f"{name}: --tb emit failed: {tb.stderr.strip()}")
    out = {"nodes": nodes, "native_code_bytes": code_bytes,
           "verilog_lines": lines, "verilog_bytes": size,
           "emit_seconds": round(gen_s, 3)}

    verilator = shutil.which("verilator")
    if verilator:
        obj = os.path.join(tmp, "obj_" + name)
        t0 = time.perf_counter()
        vc = run([verilator, "--binary", "-Wno-lint", "--top-module", "tb_main",
                  "--Mdir", obj, "-o", "sim", tb_verilog], timeout=240)
        out["verilator_seconds"] = round(time.perf_counter() - t0, 3)
        if vc.returncode != 0:
            raise AssertionError(f"{name}: verilator failed: {vc.stderr[-1200:]}")
        vr = run([os.path.join(obj, "sim")], timeout=120)
        if vr.returncode != 0:
            raise AssertionError(f"{name}: simulation failed: {vr.stdout[-500:]}")
        out["printf"] = len(re.findall(r"PRINTF=", vr.stdout))

    yosys = shutil.which("yosys")
    if yosys:
        js = os.path.join(tmp, name + ".json")
        t0 = time.perf_counter()
        ys = run([yosys, "-q", "-p",
                  f"read_verilog {verilog}; setattr -set fsm_encoding \"none\" w:*; "
                  f"synth_ice40 -top main -json {js}"],
                 timeout=240)
        out["yosys_seconds"] = round(time.perf_counter() - t0, 3)
        if ys.returncode != 0:
            raise AssertionError(f"{name}: yosys failed: {ys.stderr[-1200:]}")
        cells = json.load(open(js))["modules"]["main"]["cells"]
        kinds = {}
        for cell in cells.values():
            kinds[cell["type"]] = kinds.get(cell["type"], 0) + 1
        out["luts"] = kinds.get("SB_LUT4", 0)
        out["bram"] = sum(n for t, n in kinds.items() if t.startswith("SB_RAM"))
        out["cells"] = len(cells)
    return out


def main():
    if not os.path.exists(CFABRIC):
        sys.exit(f"missing {CFABRIC}; run make first")
    failed = False
    with tempfile.TemporaryDirectory() as tmp:
        for name, budget in BUDGETS.items():
            values = measure(name, tmp)
            print(f"{name}:")
            claimed = ["nodes", "native_code_bytes", "verilog_lines",
                       "verilog_bytes", "emit_seconds",
                       "verilator_seconds", "yosys_seconds", "luts", "bram", "cells",
                       "printf"]
            for key in claimed:
                if key not in values:
                    continue
                limit = budget.get(key)
                suffix = f" (budget <= {limit})" if limit is not None else ""
                flag = ""
                if limit is not None and values[key] > limit:
                    flag = "  FAIL"
                    failed = True
                print(f"  {key:<18} {values[key]}{suffix}{flag}")
    if failed:
        sys.exit("RTL budget regression")
    print("RTL budgets passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
