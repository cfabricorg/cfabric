#!/usr/bin/env python3
"""Corpus-wide CFabric vs. Clang -O3 machine-code gap analyzer.

Identifies recurring, general compiler optimization opportunities across the
full benchmark corpus (bench/benchmark_vs_clang.py) or any standalone C file.

Usage:
    python3 tools/gap_diff.py --all [--topo] [--entropy]
    python3 tools/gap_diff.py --examples [--topo] [--entropy]   # examples/c/allalgorithms/*.c
    python3 tools/gap_diff.py "DLX"
    python3 tools/gap_diff.py path/to/file.c
    python3 tools/gap_diff.py --all --reps 5 --json /tmp/gaps.json
"""
import argparse
import collections
import glob
import json
import math
import os
import re
import statistics
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CF = os.path.join(ROOT, "cfabric")
CF_EXAMPLES = os.path.join(ROOT, "examples", "c", "allalgorithms")

# ARM64 instruction-family classifiers
BR_COND_RE = re.compile(r"^(b\.[a-z]+|cbz|cbnz|tbz|tbnz)$")
SELECT_RE  = re.compile(r"^(csel|cset|csetm|csinc|csinv|csneg|cinc|cinv|cneg|fcsel)$")
MEM_RE     = re.compile(r"^(ldr|ldrb|ldrh|ldrsb|ldrsh|ldrsw|ldur|ldp|ldnp|str|strb|strh|stur|stp|stnp)$")
SIMD_OP_RE = re.compile(r"\.(2d|4s|2s|4h|8h|8b|16b)\b|\bq(?:[0-9]|[12][0-9]|3[01])\b")
FP_MNEM_RE = re.compile(r"^f(add|sub|mul|div|madd|msub|nmadd|nmsub|sqrt|abs|neg|min|max|cmp|cvt|mov)")

# Branch-entropy thresholds.  ENTROPY_HOT_H mirrors cf_branch_entropy()'s own
# "HIGH (MUX)" class in src/opt.c; a branch counts as running "in the hot loop"
# when its executions reach ENTROPY_HOT_SHARE of the core's peak heat.
ENTROPY_HOT_H = 0.70
ENTROPY_HOT_SHARE = 0.10

# main() is treated as a hotspot only when it holds at least this share of the
# total CritCost, i.e. when the kernel was inlined into it.
MAIN_HOTSPOT_SHARE = 0.50

# A hotspot's critical path is worth calling out once it is deeper than this
# many latency units (roughly two 64-bit divides, or eight dependent ALU ops),
# which is when a dependency chain -- not instruction count -- limits it.
CRITPATH_MIN = 8


def strip_static_for(src: str, keep_public: set) -> str:
    """Expose only the non-inlined hotspot functions so inlining matches the real build 1:1."""
    out = []
    for line in src.splitlines(keepends=True):
        if line.startswith("static ") and "(" in line and not line.lstrip().startswith("static const"):
            m = re.search(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(", line)
            if m and m.group(1) in keep_public:
                out.append(line[len("static "):])
                continue
        out.append(line)
    return "".join(out)


def parse_heatmap(stderr: str):
    """Parse PGO --heatmap table -> list of (core, nodes, max_heat, crit_cost, spills, hot_spills, hot_calls)."""
    cores = []
    in_tbl = False
    for line in stderr.splitlines():
        if line.startswith("IP Core"):
            in_tbl = True
            continue
        if in_tbl:
            if line.startswith("---"):
                continue
            if not line.strip() or line.startswith("[PGO]"):
                in_tbl = False
                continue
            parts = [p.strip() for p in line.split("|")]
            if len(parts) >= 7:
                try:
                    cores.append({
                        "name": parts[0],
                        "nodes": int(parts[1]),
                        "max_heat": int(parts[2]),
                        "crit_cost": int(parts[3]),
                        "spills": int(parts[4]),
                        "hot_spills": int(parts[5]),
                        "hot_calls": int(parts[6]),
                    })
                except ValueError:
                    pass
    cores.sort(key=lambda c: c["crit_cost"], reverse=True)
    return cores


def parse_timing(stderr: str):
    """Parse the `--timing` table -> {core: {nodes, long, short, fmax, path}}.

    `long` is the setup critical path and `short` the hold proxy, both in
    abstract latency units; `short` is None when no flop-to-flop path exists.
    """
    rows = {}
    in_tbl = False
    for line in stderr.splitlines():
        if line.startswith("IP Core") and "Fmax" in line:
            in_tbl = True
            continue
        if not in_tbl:
            continue
        if line.startswith("---"):
            continue
        if not line.strip() or line.startswith("["):
            in_tbl = False
            continue
        parts = [p.strip() for p in line.split("|")]
        if len(parts) < 6:
            continue
        attrib = {}
        if len(parts) >= 7 and parts[6] != "-":
            for tok in parts[6].split():
                fam, _, val = tok.partition("=")
                try:
                    attrib[fam] = int(val)
                except ValueError:
                    pass
        try:
            rows[parts[0]] = {
                "nodes": int(parts[1]),
                "long": int(parts[2]),
                "short": None if parts[3] == "-" else int(parts[3]),
                "fmax": None if parts[4] == "-" else float(parts[4]),
                "path": parts[5],
                "attrib": attrib,
                "work": int(parts[7]) if len(parts) >= 8 else None,
                "ilp": (float(parts[8]) if len(parts) >= 9 and parts[8] != "-"
                        else None),
                "hot": (int(parts[9]) if len(parts) >= 10 and parts[9] != "-"
                        else None),
            }
        except ValueError:
            pass
    return rows


def parse_pnr_pressure(stderr: str):
    """Parse `[pnr-pressure]` lines emitted by CF_PNR_CHECK=1 -> dict[core_name, metrics]."""
    out = {}
    pat = re.compile(
        r"^\[pnr-pressure\]\s+(\S+)\s+"
        r"int=(\d+)/(\d+)\(loop=(\d+)\)\s+"
        r"fp=(\d+)/(\d+)\(loop=(\d+)\)\s+"
        r"comb=(\d+)i/(\d+)f\(loop=(\d+)i/(\d+)f\)\s+"
        r"call_cross=(\d+)i/(\d+)f\s+"
        r"spills=(\d+)\(int=(\d+),fp=(\d+),remat=(\d+)\)\s+"
        r"vec=(\d+)"
    )
    for line in stderr.splitlines():
        m = pat.match(line.strip())
        if not m:
            continue
        out[m.group(1)] = {
            "int_peak": int(m.group(2)), "int_bud": int(m.group(3)), "int_loop": int(m.group(4)),
            "fp_peak": int(m.group(5)),  "fp_bud": int(m.group(6)),  "fp_loop": int(m.group(7)),
            "comb_int": int(m.group(8)), "comb_fp": int(m.group(9)),
            "comb_int_loop": int(m.group(10)), "comb_fp_loop": int(m.group(11)),
            "call_cross_int": int(m.group(12)), "call_cross_fp": int(m.group(13)),
            "spills": int(m.group(14)), "int_spills": int(m.group(15)),
            "fp_spills": int(m.group(16)), "remat": int(m.group(17)),
            "vec": int(m.group(18)),
        }
    return out


def parse_simd_diag(stderr: str):
    """Parse `[simd]` lines emitted by CF_SIMD_DEBUG=1 / CF_VEC_DIAG=1."""
    hits = []
    misses = []
    pat = re.compile(r"^\[simd\]\s+(MATCH|no match)\s+core=(\S+)\s+L(\d+)\s+in_len=(\d+)\s+reason=(\S+)")
    for line in stderr.splitlines():
        m = pat.match(line.strip())
        if not m:
            continue
        entry = {"core": m.group(2), "line": int(m.group(3)),
                 "in_len": int(m.group(4)), "reason": m.group(5)}
        if m.group(1) == "MATCH":
            hits.append(entry)
        else:
            misses.append(entry)
    return {"hits": hits, "misses": misses}


def parse_par_diag(stderr: str, rc: int):
    """Parse `[par]` lines from CF_PAR_DIAG=1 and any `--parallel:` validator errors."""
    ready = []
    rejected = []
    val_errors = []
    pat = re.compile(r"^\[par\]\s+(\S+)\s+line=(\d+)\s+iv=(\S+)\s+(READY|REJECT):\s+(.+)$")
    for line in stderr.splitlines():
        s = line.strip()
        m = pat.match(s)
        if m:
            entry = {"core": m.group(1), "line": int(m.group(2)), "iv": m.group(3), "detail": m.group(5)}
            if m.group(4) == "READY":
                ready.append(entry)
            else:
                rejected.append(entry)
        elif "--parallel:" in s:
            val_errors.append(s)
    return {
        "rc": rc,
        "ready": ready,
        "rejected": rejected,
        "val_errors": val_errors,
    }


def parse_entropy(stderr: str):
    """Parse the `[PGO] Branch Entropy Report` block -> rows of (core, ord, taken, not_taken, p, H, class).

    The report is printed by `--profile-use ... --heatmap` after the core table that
    parse_heatmap() reads, so both come out of the same compiler run."""
    rows = []
    in_tbl = False
    for line in stderr.splitlines():
        if line.startswith("[PGO] Branch Entropy Report"):
            in_tbl = True
            continue
        if not in_tbl:
            continue
        parts = [p.strip() for p in line.split("|")]
        if len(parts) != 7:
            continue
        try:
            rows.append({
                "core": parts[0], "ord": int(parts[1]),
                "taken": int(parts[2]), "not_taken": int(parts[3]),
                "p": float(parts[4]), "h": float(parts[5]), "cls": parts[6],
            })
        except ValueError:
            continue  # the column header
    return rows


def summarize_entropy(ent_rows, core_name, max_heat):
    """Entropy view of one hotspot: class counts plus the unpredictable branches that run in the hot loop.

    `weighted` = (taken + not_taken) * H(p) scales a branch's executions by how unpredictable
    it is.  It is a mispredict-*exposure* proxy from the heat model, not a measured miss count."""
    mine = [r for r in ent_rows if r["core"] == core_name]
    floor = max(64, ENTROPY_HOT_SHARE * max_heat)
    hot_high = []
    for r in mine:
        r["exec"] = r["taken"] + r["not_taken"]
        r["weighted"] = r["exec"] * r["h"]
        if r["h"] >= ENTROPY_HOT_H and r["exec"] >= floor:
            hot_high.append(r)
    hot_high.sort(key=lambda r: r["weighted"], reverse=True)
    return {
        "branches": len(mine),
        "high": sum(1 for r in mine if r["cls"].startswith("HIGH")),
        "med": sum(1 for r in mine if r["cls"] == "MED"),
        "low": sum(1 for r in mine if r["cls"].startswith("LOW")),
        "weighted": sum(r["weighted"] for r in mine),
        "hot_high": [{"ord": r["ord"], "taken": r["taken"], "not_taken": r["not_taken"],
                      "p": r["p"], "h": r["h"], "cls": r["cls"],
                      "exec": r["exec"], "weighted": r["weighted"]} for r in hot_high[:3]],
    }


def fmt_count(n: float) -> str:
    if n >= 1e9:
        return f"{n / 1e9:.1f}G"
    if n >= 1e6:
        return f"{n / 1e6:.1f}M"
    if n >= 1e3:
        return f"{n / 1e3:.1f}k"
    return f"{int(n)}"


def entropy_tags(ent):
    """Root-cause tag for a hotspot whose hot loop contains a hard-to-predict branch."""
    if not ent or not ent["hot_high"]:
        return []
    top = ent["hot_high"][0]
    return [f"BRENTROPY(exec={fmt_count(top['exec'])},H={top['h']:.2f})"]


def _build_arm64_cfg(raw_insns):
    """Build lightweight ARM64 CFG & natural-loop metrics from [(pc, mnem, ops), ...]."""
    if not raw_insns:
        return {
            "bbs": 0, "loop_cnt": 0, "max_depth": 0,
            "loop_spills": 0, "loop_mem": 0, "loop_calls": 0, "loop_insns": 0,
            "redundant_edges": 0, "unreachable_bbs": 0, "hot_cold_overlaps": 0,
            "has_indirect_br": False,
        }
    pc_set = {pc for pc, _, _ in raw_insns}
    leaders = {raw_insns[0][0]}
    has_indirect_br = False
    parsed = []
    for idx, (pc, mnem, ops) in enumerate(raw_insns):
        target = None
        is_br = (mnem == "b" or bool(BR_COND_RE.match(mnem)))
        if is_br:
            # Extract branch target address (e.g. "0x1340 <_foo+0x20>" or "x0, 0x1340")
            m_tgt = re.search(r"0x([0-9a-fA-F]+)(?:\s*<[^>]*>)?\s*$", ops)
            if m_tgt:
                tpc = int(m_tgt.group(1), 16)
                if tpc in pc_set:
                    target = tpc
                    leaders.add(tpc)
        if mnem == "br":
            has_indirect_br = True
        if is_br or mnem in ("ret", "br"):
            if idx + 1 < len(raw_insns):
                leaders.add(raw_insns[idx + 1][0])
        parsed.append((pc, mnem, ops, target, is_br))

    # Split into basic blocks
    blocks = []
    pc_to_bb = {}
    cur_bb = None
    for pc, mnem, ops, target, is_br in parsed:
        if pc in leaders or cur_bb is None:
            cur_bb = {
                "id": len(blocks), "start_pc": pc, "end_pc": pc,
                "insns": 0, "spill": 0, "mem": 0, "call": 0, "has_ret": False,
                "last_mnem": mnem, "last_target": target, "last_is_br": is_br,
                "succs": [], "preds": [], "loop_depth": 0,
            }
            pc_to_bb[pc] = cur_bb["id"]
            blocks.append(cur_bb)
        cur_bb["end_pc"] = pc
        cur_bb["insns"] += 1
        cur_bb["last_mnem"] = mnem
        cur_bb["last_target"] = target
        cur_bb["last_is_br"] = is_br
        if mnem in ("bl", "blr"):
            cur_bb["call"] += 1
        elif mnem == "ret":
            cur_bb["has_ret"] = True
        elif MEM_RE.match(mnem):
            cur_bb["mem"] += 1
            if "[sp" in ops:
                cur_bb["spill"] += 1

    # Wire CFG edges
    n_bb = len(blocks)
    for i, bb in enumerate(blocks):
        lm = bb["last_mnem"]
        tgt = bb["last_target"]
        if tgt is not None and tgt in pc_to_bb:
            bb["succs"].append(pc_to_bb[tgt])
        if lm not in ("b", "ret", "br") and i + 1 < n_bb:
            if (i + 1) not in bb["succs"]:
                bb["succs"].append(i + 1)
        for s in bb["succs"]:
            blocks[s]["preds"].append(i)

    # Detect back-edges and natural loops
    loops = []
    for u, bb in enumerate(blocks):
        for h in bb["succs"]:
            if blocks[h]["start_pc"] <= bb["start_pc"]:
                body = {h, u}
                work = [u] if u != h else []
                while work:
                    cur = work.pop()
                    for p in blocks[cur]["preds"]:
                        if p not in body:
                            body.add(p)
                            work.append(p)
                loops.append((h, u, body))
                for b_id in body:
                    blocks[b_id]["loop_depth"] += 1

    # GIS-style topology rule counts
    redundant_edges = 0
    for i, bb in enumerate(blocks):
        if bb["last_mnem"] == "b" and bb["last_target"] is not None:
            t_id = pc_to_bb.get(bb["last_target"])
            if t_id == i + 1:
                redundant_edges += 1
            elif t_id is not None and blocks[t_id]["insns"] == 1 and blocks[t_id]["last_mnem"] == "b":
                redundant_edges += 1

    unreachable_bbs = 0
    if not has_indirect_br:
        for i in range(1, n_bb):
            if not blocks[i]["preds"]:
                unreachable_bbs += 1

    hot_cold_overlaps = 0
    for h, u, body in loops:
        lo_pc = blocks[h]["start_pc"]
        hi_pc = blocks[u]["end_pc"]
        for i, bb in enumerate(blocks):
            if i not in body and lo_pc < bb["start_pc"] < hi_pc:
                if bb["has_ret"] or bb["call"] > 0:
                    hot_cold_overlaps += 1

    loop_bbs = [bb for bb in blocks if bb["loop_depth"] > 0]
    return {
        "bbs": n_bb,
        "loop_cnt": len(loops),
        "max_depth": max((bb["loop_depth"] for bb in blocks), default=0),
        "loop_spills": sum(bb["spill"] for bb in loop_bbs),
        "loop_mem": sum(bb["mem"] for bb in loop_bbs),
        "loop_calls": sum(bb["call"] for bb in loop_bbs),
        "loop_insns": sum(bb["insns"] for bb in loop_bbs),
        "redundant_edges": redundant_edges,
        "unreachable_bbs": unreachable_bbs,
        "hot_cold_overlaps": hot_cold_overlaps,
        "has_indirect_br": has_indirect_br,
    }


def parse_objdump_arm64(obj_path: str):
    """Parse `objdump -d` on a Mach-O ARM64 object -> dict[func_name] -> counters + CFG/loop metrics."""
    r = subprocess.run(["objdump", "-d", obj_path], capture_output=True, text=True, check=True)
    funcs = {}
    raw_by_func = {}
    cur = None
    cur_raw = None
    for line in r.stdout.splitlines():
        m = re.match(r"^[0-9a-fA-F]+\s+<_?([^>]+)>:", line)
        if m:
            name = m.group(1)
            cur = {
                "insns": 0, "br_cond": 0, "br_uncond": 0, "select": 0,
                "mem": 0, "spill": 0, "call": 0, "simd": 0, "fp": 0, "nop": 0,
            }
            cur_raw = []
            funcs[name] = cur
            raw_by_func[name] = cur_raw
            continue
        if cur is None:
            continue
        # Match: "    1320: a9ba7bfd     \tstp\tx29, x30, [sp, #-0x60]!"
        im = re.match(r"^\s*([0-9a-fA-F]+):\s+[0-9a-fA-F]{8}\s+(\S+)(?:\s+(.*))?$", line)
        if not im:
            continue
        pc = int(im.group(1), 16)
        mnem = im.group(2).lower()
        ops = (im.group(3) or "").lower()
        cur_raw.append((pc, mnem, ops))
        cur["insns"] += 1
        if mnem == "nop":
            cur["nop"] += 1
        elif mnem == "bl" or mnem == "blr":
            cur["call"] += 1
        elif mnem == "b":
            cur["br_uncond"] += 1
        elif BR_COND_RE.match(mnem):
            cur["br_cond"] += 1
        elif SELECT_RE.match(mnem):
            cur["select"] += 1
        elif MEM_RE.match(mnem):
            cur["mem"] += 1
            if "[sp" in ops:
                cur["spill"] += 1
        if SIMD_OP_RE.search(ops):
            cur["simd"] += 1
        elif FP_MNEM_RE.match(mnem):
            cur["fp"] += 1
    for name, raw in raw_by_func.items():
        funcs[name].update(_build_arm64_cfg(raw))
    return funcs


def validate_topology_rules(cf_m, o3_m):
    """Validate CFG & natural-loop spatial rules; returns list of violation dicts."""
    viols = []
    if not cf_m or not o3_m:
        return viols
    if cf_m["loop_spills"] >= 2 and cf_m["loop_spills"] > o3_m["loop_spills"]:
        viols.append({
            "rule": "SPILL_IN_LOOP",
            "detail": f"cf={cf_m['loop_spills']} vs o3={o3_m['loop_spills']} (depth={cf_m['max_depth']})",
        })
    if cf_m["loop_calls"] > o3_m["loop_calls"]:
        viols.append({
            "rule": "CALL_IN_LOOP",
            "detail": f"cf={cf_m['loop_calls']} vs o3={o3_m['loop_calls']}",
        })
    if cf_m["redundant_edges"] > 0:
        viols.append({
            "rule": "REDUNDANT_EDGE",
            "detail": f"{cf_m['redundant_edges']} jump-to-fallthrough/trampoline edge(s)",
        })
    if cf_m["unreachable_bbs"] > 0:
        viols.append({
            "rule": "UNREACHABLE_GAP",
            "detail": f"{cf_m['unreachable_bbs']} unreachable basic block(s)",
        })
    if cf_m["hot_cold_overlaps"] > 0:
        viols.append({
            "rule": "HOT_COLD_OVERLAP",
            "detail": f"{cf_m['hot_cold_overlaps']} cold exit/call block(s) inside loop address span",
        })
    return viols


def classify_gaps(cf_m, o3_m, hot_calls_ir, timing=None):
    """Return list of general root-cause tags for a hotspot where CFabric lags Clang -O3."""
    tags = []
    if timing:
        # Prefer the hot path: the longest path in a hot function is often
        # cold solution/error code, and tagging it sends the next optimization
        # after code that never runs in the benchmark's hot loop.
        depth = timing["hot"] if timing.get("hot") is not None else timing["long"]
        if depth >= CRITPATH_MIN:
            attrib = timing.get("attrib") or {}
            top = max(attrib, key=attrib.get) if attrib else "-"
            extra = "" if depth == timing["long"] else f",long={timing['long']}"
            tags.append(f"CRITPATH(hot={depth}{extra},top={top})")
    if not cf_m or not o3_m:
        return tags
    if o3_m["simd"] >= 4 and cf_m["simd"] * 2 < o3_m["simd"]:
        tags.append(f"SIMD(cf={cf_m['simd']},o3={o3_m['simd']})")
    if cf_m["call"] > o3_m["call"] and (hot_calls_ir > 0 or cf_m["call"] >= 1):
        tags.append(f"INLINE(cf_bl={cf_m['call']},o3_bl={o3_m['call']})")
    if o3_m["select"] >= cf_m["select"] + 3 and cf_m["br_cond"] > o3_m["br_cond"]:
        tags.append(f"IFCONV(cf_sel={cf_m['select']},o3_sel={o3_m['select']})")
    if cf_m["spill"] >= o3_m["spill"] + 6:
        tags.append(f"SPILL(cf={cf_m['spill']},o3={o3_m['spill']})")
    if o3_m["mem"] > 0 and cf_m["mem"] > o3_m["mem"] * 1.25 and cf_m["mem"] - o3_m["mem"] >= 4:
        tags.append(f"MEM/LICM(cf={cf_m['mem']},o3={o3_m['mem']})")
    if cf_m["insns"] > 0 and o3_m["insns"] > cf_m["insns"] * 1.5 and o3_m["insns"] - cf_m["insns"] >= 40:
        tags.append(f"UNROLL(cf={cf_m['insns']},o3={o3_m['insns']})")
    elif o3_m["insns"] > 0 and cf_m["insns"] > o3_m["insns"] * 1.4 and cf_m["insns"] - o3_m["insns"] >= 30:
        tags.append(f"BLOAT(cf={cf_m['insns']},o3={o3_m['insns']})")
    return tags


def analyze_benchmark(name: str, src_code: str, reps: int,
                      want_escape: bool = False, parallel_probe: bool = False):
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "bench.c")
        pub = os.path.join(td, "bench_pub.c")
        prof = os.path.join(td, "bench.prof")
        cf_o = os.path.join(td, "cf.o")
        o3_o = os.path.join(td, "o3.o")
        o3_bin = os.path.join(td, "o3.bin")
        with open(src, "w") as f:
            f.write(src_code)

        # 1. Wall clock: CFabric vs Clang -O3
        subprocess.run(["clang", "-O3", "-lm", src, "-o", o3_bin], check=True)
        cf_times, o3_times = [], []
        cf_chk = o3_chk = None
        for _ in range(reps):
            rc = subprocess.run([CF, src], capture_output=True, text=True, check=True)
            p = rc.stdout.strip().splitlines()[-1].split()
            cf_chk, cf_t = p[0], float(p[1])
            cf_times.append(cf_t)
            ro = subprocess.run([o3_bin], capture_output=True, text=True, check=True)
            p2 = ro.stdout.strip().splitlines()[-1].split()
            o3_chk, o3_t = p2[0], float(p2[1])
            o3_times.append(o3_t)
        if cf_chk != o3_chk:
            raise RuntimeError(f"Checksum mismatch on {name}: cf={cf_chk} vs o3={o3_chk}")
        t_cf = statistics.median(cf_times)
        t_o3 = statistics.median(o3_times)

        # 2. PGO v2 heatmap on original source (with all `static` intact!)
        subprocess.run([CF, f"--profile-gen={prof}", src], capture_output=True, text=True, check=True)
        hm = subprocess.run([CF, f"--profile-use={prof}", "--heatmap", "--timing", src],
                            capture_output=True, text=True, check=True)
        cores = parse_heatmap(hm.stderr)
        ent_rows = parse_entropy(hm.stderr)
        tim_rows = parse_timing(hm.stderr)
        total_crit = sum(c["crit_cost"] for c in cores) or 1
        keep_pub = {c["name"] for c in cores if c["name"] not in ("main", "_now_ms", "__cf_init_globals")}
        with open(pub, "w") as f:
            f.write(strip_static_for(src_code, keep_pub))

        # 3. Compile both to .o (with CF_PNR_CHECK=1 + CF_VEC_DIAG=1) and disassemble
        pnr_env = dict(os.environ, CF_PNR_CHECK="1", CF_VEC_DIAG="1")
        cf_cc = subprocess.run([CF, "-c", "-o", cf_o, pub], env=pnr_env,
                               capture_output=True, text=True, check=True)
        pnr_pressure = parse_pnr_pressure(cf_cc.stderr)
        simd_diag = parse_simd_diag(cf_cc.stderr)
        subprocess.run(["clang", "-O3", "-c", pub, "-o", o3_o], capture_output=True, text=True, check=True)
        cf_asm = parse_objdump_arm64(cf_o)
        o3_asm = parse_objdump_arm64(o3_o)
        cf_simd_total = sum(m.get("simd", 0) for m in cf_asm.values())
        o3_simd_total = sum(m.get("simd", 0) for m in o3_asm.values())

        # 4. Compiler-backed --parallel escape diagnostics (and optional live probe)
        par_diag = None
        t_par = None
        if want_escape or parallel_probe:
            par_env = dict(os.environ, CF_PAR_DIAG="1")
            pr = subprocess.run([CF, "--parallel", "--emit-only", src], env=par_env,
                                capture_output=True, text=True)
            par_diag = parse_par_diag(pr.stderr, pr.returncode)
            if parallel_probe and par_diag["rc"] == 0 and par_diag["ready"]:
                par_times = []
                ok_par = True
                for _ in range(reps):
                    rp = subprocess.run([CF, "--parallel", src], capture_output=True, text=True)
                    if rp.returncode != 0 or not rp.stdout.strip():
                        ok_par = False
                        break
                    p3 = rp.stdout.strip().splitlines()[-1].split()
                    if p3[0] != cf_chk:
                        ok_par = False
                        break
                    par_times.append(float(p3[1]))
                if ok_par and par_times:
                    t_par = statistics.median(par_times)

        hotspots = []
        acc = 0.0
        for c in cores:
            share = c["crit_cost"] / total_crit
            if c["name"] == "main":
                # main is setup code unless the kernel was inlined into it; in that
                # case it *is* the hotspot and skipping it would hide the cost the
                # >= 90% coverage below is meant to find.
                if share < MAIN_HOTSPOT_SHARE:
                    continue
            elif c["name"] in ("_now_ms", "__cf_init_globals"):
                continue
            if share < 0.05 and hotspots:
                break
            cf_m = cf_asm.get(c["name"])
            o3_m = o3_asm.get(c["name"])
            ent = summarize_entropy(ent_rows, c["name"], c["max_heat"])
            tim = tim_rows.get(c["name"])
            tags = classify_gaps(cf_m, o3_m, c["hot_calls"], tim) + entropy_tags(ent)
            topo_viols = validate_topology_rules(cf_m, o3_m)
            hotspots.append({
                "name": c["name"],
                "crit_share": share,
                "hot_spills": c["hot_spills"],
                "hot_calls": c["hot_calls"],
                "cf": cf_m,
                "o3": o3_m,
                "tags": tags,
                "topo_violations": topo_viols,
                "entropy": ent,
                "timing": tim,
                "pressure": pnr_pressure.get(c["name"]),
            })
            acc += share
            if acc >= 0.90 or len(hotspots) >= 3:
                break

        return {
            "name": name,
            "t_cf": t_cf,
            "t_o3": t_o3,
            "t_par": t_par,
            "ratio": t_cf / t_o3 if t_o3 > 0 else 1.0,
            "cf_simd_total": cf_simd_total,
            "o3_simd_total": o3_simd_total,
            "simd_diag": simd_diag,
            "par_diag": par_diag,
            "hotspots": hotspots,
        }


def print_topo_inspector(results):
    """Print GIS-style Error Inspector table of CFG & loop-polygon violations."""
    print("\n=== Topology Error Inspector (CFG & Natural-Loop Violations) ===")
    any_v = False
    for r in results:
        for h in r["hotspots"]:
            viols = h.get("topo_violations") or []
            if not viols:
                continue
            any_v = True
            cf = h.get("cf") or {}
            hdr = f"{r['name']} :: {h['name']} ({r['ratio']:.3f}x, loops={cf.get('loop_cnt', 0)}, depth={cf.get('max_depth', 0)})"
            print(f"  {hdr}")
            for v in viols:
                print(f"    [{v['rule']:<16}] {v['detail']}")
    if not any_v:
        print("  0 topology violations detected.")


def print_entropy_inspector(results):
    """Print every hard-to-predict branch (H >= ENTROPY_HOT_H) that executes inside a hotspot's hot loop."""
    print(f"\n=== Branch Entropy Inspector (unpredictable branches in hot code, H >= {ENTROPY_HOT_H:.2f}) ===")
    ranked = []
    n_bench = 0
    for r in results:
        shown = False
        for h in r["hotspots"]:
            ent = h.get("entropy") or {}
            hot = ent.get("hot_high") or []
            if not hot:
                continue
            if not shown:
                print(f"  {r['name']} :: {h['name']} ({r['ratio']:.3f}x)  "
                      f"branches={ent['branches']} HIGH={ent['high']} MED={ent['med']} LOW={ent['low']}")
                shown = True
                n_bench += 1
            for b in hot:
                print(f"    ord {b['ord']:<4} exec={fmt_count(b['exec']):<8} p(tk)={b['p']:.3f} "
                      f"H={b['h']:.3f} exposure={fmt_count(b['weighted'])}  {b['cls']}")
                ranked.append((b["weighted"], r["name"], h["name"], b))
    if not ranked:
        print("  0 hot high-entropy branches detected.")
        return
    ranked.sort(key=lambda t: t[0], reverse=True)
    print(f"  -- {len(ranked)} hot high-entropy branches across {n_bench} benchmarks; worst exposure:")
    for w, bn, core, b in ranked[:5]:
        print(f"     {bn:<28} {core:<20} ord {b['ord']:<4} exec={fmt_count(b['exec']):<8} H={b['h']:.3f}")


def print_pressure_inspector(results):
    """Print loop-scoped register pressure & spill breakdown per hotspot."""
    print("\n=== Register Pressure Inspector (Peak Live Slots/Comb & Spill Causes) ===")
    print(f"{'Benchmark :: Hotspot':<44} | {'Int(lp/pk)':>10} | {'FP(lp/pk)':>10} | {'Comb(lp)':>9} | {'CallX':>7} | {'Spills(i/f/rm)':>14} | Flags")
    print("-" * 120)
    for r in results:
        for h in r["hotspots"]:
            pr = h.get("pressure")
            if not pr:
                continue
            flags = []
            if pr["int_loop"] >= int(pr["int_bud"] * 0.85) or pr["int_spills"] > 0:
                flags.append(f"INT_SAT({pr['int_loop']}/{pr['int_bud']})")
            if pr["fp_loop"] >= int(pr["fp_bud"] * 0.85) or pr["fp_spills"] > 0:
                flags.append(f"FP_SAT({pr['fp_loop']}/{pr['fp_bud']})")
            if pr["spills"] > 0 and pr["int_spills"] == 0 and pr["fp_spills"] == 0:
                flags.append(f"COMB_SPILL({pr['spills']})")
            if pr["call_cross_int"] > 10 or pr["call_cross_fp"] > 8:
                flags.append(f"CALL_CLOBBER({pr['call_cross_int']}i/{pr['call_cross_fp']}f)")
            if not flags and pr["spills"] == 0 and pr["int_loop"] < 8 and pr["fp_loop"] < 8:
                continue
            label = f"{r['name']} :: {h['name']}"
            if len(label) > 44:
                label = label[:41] + "..."
            int_s = f"{pr['int_loop']}/{pr['int_peak']}/{pr['int_bud']}"
            fp_s = f"{pr['fp_loop']}/{pr['fp_peak']}/{pr['fp_bud']}"
            comb_s = f"{pr['comb_int_loop']}i/{pr['comb_fp_loop']}f"
            cx_s = f"{pr['call_cross_int']}i/{pr['call_cross_fp']}f"
            sp_s = f"{pr['spills']}({pr['int_spills']}/{pr['fp_spills']}/{pr['remat']})"
            print(f"{label:<44} | {int_s:>10} | {fp_s:>10} | {comb_s:>9} | {cx_s:>7} | {sp_s:>14} | {', '.join(flags) or 'OK'}")


def print_escape_inspector(results):
    """Print compiler-backed SIMD & --parallel escape status and exact rejection reasons."""
    print("\n=== Parallelization & Escape-Hatch Inspector (SIMD & --parallel) ===")
    print(f"{'Benchmark':<28} | {'Ratio':>6} | {'SIMD Escape (128b)':<28} | {'--parallel Escape (Compiler Diag)':<38} | Par Speedup")
    print("-" * 126)
    for r in results:
        cf_simd = r.get("cf_simd_total", sum(((h.get("cf") or {}).get("simd", 0)) for h in r["hotspots"]))
        o3_simd = r.get("o3_simd_total", sum(((h.get("o3") or {}).get("simd", 0)) for h in r["hotspots"]))
        sd = r.get("simd_diag") or {}
        hits = sd.get("hits") or []
        misses = sd.get("misses") or []
        if cf_simd > 0 and cf_simd * 2 >= o3_simd:
            tag = f": {hits[0]['reason']}" if hits else ""
            simd_s = f"ACTIVE({cf_simd}{tag})"
        elif o3_simd >= 4:
            hot_names = {h["name"] for h in r["hotspots"]}
            hm = [m for m in misses if m["core"] in hot_names] or misses
            why = f": {hm[0]['reason']}" if hm else ""
            simd_s = f"GAP({cf_simd}/{o3_simd}{why})"
        elif cf_simd > 0:
            simd_s = f"PARTIAL({cf_simd}/{o3_simd})"
        else:
            simd_s = "-"
        if len(simd_s) > 28:
            simd_s = simd_s[:25] + "..."

        pd = r.get("par_diag") or {}
        ready = pd.get("ready") or []
        rej = pd.get("rejected") or []
        verr = pd.get("val_errors") or []
        if verr:
            par_s = f"VAL_ERR: {verr[0].split('--parallel:')[-1].strip()[:29]}"
        elif ready:
            cores = ", ".join(f"{x['core']}:{x['iv']}" for x in ready[:2])
            par_s = f"READY({len(ready)}: {cores})"
        elif rej:
            # Summarize unique rejection reasons in hotspots first, then any core
            hot_names = {h["name"] for h in r["hotspots"]}
            hot_rej = [x for x in rej if x["core"] in hot_names] or rej
            reasons = []
            seen = set()
            for x in hot_rej:
                if x["detail"] not in seen:
                    seen.add(x["detail"])
                    reasons.append(x["detail"])
            par_s = f"REJECT({', '.join(reasons[:3])})"
        else:
            par_s = "NO_COUNTED_FOR"
        if len(par_s) > 38:
            par_s = par_s[:35] + "..."

        t_par = r.get("t_par")
        if t_par is not None and t_par > 0:
            sp_s = f"{t_par:5.2f}ms ({r['t_cf']/t_par:.2f}x cf)"
        else:
            sp_s = "-"
        print(f"{r['name']:<28} | {r['ratio']:5.3f}x | {simd_s:<28} | {par_s:<38} | {sp_s}")


def print_baseline_diff(results, baseline_path: str):
    """Compare current scan against a saved --json baseline to flag dirty areas / regressions."""
    with open(baseline_path) as f:
        prev_list = json.load(f)
    prev_by_name = {r["name"]: r for r in prev_list}
    print(f"\n=== Consecutive-Scan Baseline Diff (vs {baseline_path}) ===")
    print(f"{'Benchmark':<28} | {'Prev':>7} | {'Curr':>7} | {'Delta':>7} | {'LoopSpill':>11} | Status")
    print("-" * 92)
    matched_prev, matched_curr = [], []
    dirty_cnt = 0
    for r in results:
        p = prev_by_name.get(r["name"])
        if not p:
            continue
        matched_prev.append(p["ratio"])
        matched_curr.append(r["ratio"])
        pct = (r["ratio"] / p["ratio"] - 1.0) * 100.0 if p["ratio"] > 0 else 0.0
        p_ls = sum(((h.get("cf") or {}).get("loop_spills", 0)) for h in p.get("hotspots", []))
        c_ls = sum(((h.get("cf") or {}).get("loop_spills", 0)) for h in r.get("hotspots", []))
        p_vc = sum(len(h.get("topo_violations") or []) for h in p.get("hotspots", []))
        c_vc = sum(len(h.get("topo_violations") or []) for h in r.get("hotspots", []))
        if pct > 2.0 or c_vc > p_vc:
            status = "DIRTY / REGRESSED"
            if c_vc > p_vc:
                status += f" (+{c_vc - p_vc} topo viol)"
            dirty_cnt += 1
        elif pct < -2.0 or c_vc < p_vc:
            status = "IMPROVED"
        else:
            status = "STABLE"
        ls_s = f"{p_ls}->{c_ls}"
        print(f"{r['name']:<28} | {p['ratio']:6.3f}x | {r['ratio']:6.3f}x | {pct:+6.2f}% | {ls_s:>11} | {status}")
    if matched_prev:
        gm_p = math.exp(sum(math.log(x) for x in matched_prev) / len(matched_prev))
        gm_c = math.exp(sum(math.log(x) for x in matched_curr) / len(matched_curr))
        gm_pct = (gm_c / gm_p - 1.0) * 100.0
        print("-" * 92)
        print(f"Geomean ({len(matched_prev)} matched): {gm_p:.3f}x -> {gm_c:.3f}x ({gm_pct:+.2f}%), dirty areas: {dirty_cnt}")


def main():
    ap = argparse.ArgumentParser(description="Corpus-wide CFabric vs. Clang -O3 gap analyzer")
    ap.add_argument("target", nargs="?", help="Benchmark substring or path to .c file")
    ap.add_argument("--all", action="store_true", help="Run all benchmarks in bench/benchmark_vs_clang.py")
    ap.add_argument("--examples", action="store_true",
                    help=f"Run every adapted algorithm example in {os.path.relpath(CF_EXAMPLES, ROOT)}/*.c")
    ap.add_argument("--reps", type=int, default=3, help="Timed runs per engine (default: 3)")
    ap.add_argument("--topo", action="store_true", help="Print CFG & natural-loop Topology Error Inspector")
    ap.add_argument("--entropy", action="store_true", help="Print the Branch Entropy Inspector")
    ap.add_argument("--pressure", action="store_true", help="Print Loop-Scoped Register Pressure Inspector")
    ap.add_argument("--escape", action="store_true", help="Print Compiler-Backed SIMD & --parallel Escape Inspector")
    ap.add_argument("--parallel-probe", action="store_true", help="Also run eligible benchmarks with --parallel to measure speedup")
    ap.add_argument("--deep", action="store_true", help="Run unified deep diagnostics (--topo --entropy --pressure --escape + tools/ suite)")
    ap.add_argument("--baseline", dest="baseline_in", help="Compare against a previous --json scan to flag dirty areas")
    ap.add_argument("--json", dest="json_out", help="Optional path to write JSON report")
    args = ap.parse_args()

    if args.deep:
        args.topo = True
        args.entropy = True
        args.pressure = True
        args.escape = True

    sys.path.insert(0, os.path.join(ROOT, "bench"))
    import benchmark_vs_clang as b

    items = []
    if args.all:
        for k, (w, t, code) in b.BENCHMARKS.items():
            items.append((k, b.build_source(w, t, code)))
    if args.examples:
        for p in sorted(glob.glob(os.path.join(CF_EXAMPLES, "*.c"))):
            with open(p) as f:
                items.append((os.path.splitext(os.path.basename(p))[0], f.read()))
    if args.target and os.path.isfile(args.target):
        with open(args.target) as f:
            items.append((os.path.basename(args.target), f.read()))
    elif args.target:
        for k, (w, t, code) in b.BENCHMARKS.items():
            if args.target.lower() in k.lower():
                items.append((k, b.build_source(w, t, code)))

    if not items:
        if args.target:
            print(f"No matching benchmark for '{args.target}'", file=sys.stderr)
        else:
            ap.print_help()
        sys.exit(1)

    print(f"{'Benchmark':<28} | {'CF ms':>7} | {'O3 ms':>7} | {'Ratio':>6} | {'Top Hotspot (%Crit)':<28} | Key Deltas")
    print("-" * 120)

    results = []
    cat_benches = collections.defaultdict(list)
    cat_excess_pct = collections.defaultdict(float)

    for name, src_code in items:
        res = analyze_benchmark(name, src_code, args.reps,
                                want_escape=args.escape,
                                parallel_probe=args.parallel_probe)
        results.append(res)
        top = res["hotspots"][0] if res["hotspots"] else None
        top_s = f"{top['name']} ({top['crit_share']*100:.0f}%)" if top else "-"
        all_tags = []
        for h in res["hotspots"]:
            all_tags.extend(h["tags"])
        # Deduplicate preserving order
        seen = set()
        uniq_tags = [t for t in all_tags if not (t in seen or seen.add(t))]
        tag_s = ", ".join(uniq_tags[:3]) if uniq_tags else "—"
        print(f"{name:<28} | {res['t_cf']:7.2f} | {res['t_o3']:7.2f} | {res['ratio']:5.3f}x | {top_s:<28} | {tag_s}")

        if res["ratio"] > 1.03:
            excess = (res["ratio"] - 1.0) * 100.0
            seen_cat = set()
            for t in uniq_tags:
                cat = t.split("(")[0]
                if cat not in seen_cat:
                    seen_cat.add(cat)
                    cat_benches[cat].append(f"{name} ({res['ratio']:.2f}x)")
                    cat_excess_pct[cat] += excess

    if len(results) > 1:
        gm = math.exp(sum(math.log(r["ratio"]) for r in results) / len(results))
        print("-" * 120)
        print(f"Geomean ({len(results)} benchmarks): {gm:.3f}x vs Clang -O3")

        print("\n=== Corpus-Wide Root-Cause Ranking (Benchmarks where CF > 1.03x Clang -O3) ===")
        if not cat_benches:
            print("  No benchmarks slower than 1.03x Clang -O3!")
        else:
            ranked = sorted(cat_benches.keys(), key=lambda c: cat_excess_pct[c], reverse=True)
            for cat in ranked:
                b_list = ", ".join(cat_benches[cat])
                print(f"  {cat:<10} | {len(cat_benches[cat]):2d} benches | sum_gap=+{cat_excess_pct[cat]:5.1f}% | {b_list}")

    if args.topo:
        print_topo_inspector(results)

    if args.entropy:
        print_entropy_inspector(results)

    if args.pressure:
        print_pressure_inspector(results)

    if args.escape or args.parallel_probe:
        print_escape_inspector(results)

    if args.baseline_in:
        print_baseline_diff(results, args.baseline_in)

    if args.deep:
        print("\n=== Unified Deep Diagnostics ===")
        with tempfile.TemporaryDirectory(prefix="cfabric-deep-bms-") as bdir:
            bm_files = []
            for idx, (bname, bsrc) in enumerate(items):
                slug = re.sub(r"[^a-zA-Z0-9]+", "_", bname).strip("_").lower()
                bp = os.path.join(bdir, f"bm_{idx:02d}_{slug}.c")
                with open(bp, "w") as bf:
                    bf.write(bsrc)
                bm_files.append(bp)
            tool_cmds = [
                ("cost_attribution.py", bm_files),
                ("simd_survey.py", ["--dir", bdir]),
                ("simd_value.py", ["--dir", bdir]),
                ("frame_check.py", bm_files),
                ("density_report.py", []),
            ]
            for tool, targs in tool_cmds:
                tpath = os.path.join(os.path.dirname(__file__), tool)
                if os.path.exists(tpath):
                    print(f"\n--- {tool} ---")
                    try:
                        r = subprocess.run([sys.executable, tpath, *targs],
                                           capture_output=True, text=True, timeout=180)
                        out = (r.stdout or "") + (r.stderr or "")
                        lines = [ln for ln in out.splitlines() if ln.strip()]
                        for ln in lines[:30]:
                            print(f"  {ln}")
                        if len(lines) > 30:
                            print(f"  ... ({len(lines) - 30} more lines)")
                    except subprocess.TimeoutExpired:
                        print(f"  [TIMEOUT] {tool} exceeded 180s")

    if args.json_out:
        with open(args.json_out, "w") as f:
            json.dump(results, f, indent=2)


if __name__ == "__main__":
    main()
