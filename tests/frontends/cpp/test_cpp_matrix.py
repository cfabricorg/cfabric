#!/usr/bin/env python3
"""C++ frontend comparison matrix: CFabric vs GNU (g++) vs Clang (clang++).

Runs every example corpus cell-by-cell across backends:

  cfabric-jit     ./cfabric <src>                      (JIT run)
  cfabric-exe     ./cfabric -o <exe> <src>            (native executable)
  cfabric-noopt   CF_NO_OPT=1 ./cfabric <src>         (optimizer disabled)
  g++-O0 / g++-O2                                     (host GNU compiler)
  clang++-O0 / clang++-O2                             (host Clang compiler)

Corpora (single source of truth, no duplication):
  * CASES / FAIL_CASES imported from test_cpp.py (baked expected output),
  * tests/programs-cpp/*.cpp (optional <stem>.in stdin sidecar),
  * examples/cpp/*.cpp big examples (optional <stem>.in stdin,
    <stem>.args argv, and <stem>.timeout sidecars; default timeout 60s).

Perf (--perf): per-backend compile time, artifact/code size and run time.
CFabric numbers come from `--stats` telemetry (stderr, stdout untouched);
host numbers are wall-clock build/run times and the executable file size.
JIT/noopt report code bytes as size (no artifact file exists).

Oracle: for corpus examples without baked expectations, the two host
compilers are the oracle — they must agree with each other (else the
example is quarantined, not counted against CFabric) and every CFabric
backend must match that consensus stdout + exit code. For CASES the baked
expectation is also checked against the hosts.

Exit status is nonzero only on CFabric failures (quarantined examples and
host disagreements are reported but do not fail the run).
"""
import argparse
import importlib.util
import json
import os
import re
import shlex
import shutil
import subprocess
import time
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"
CPP_DIR = Path(__file__).resolve().parent
PROGRAMS_DIR = ROOT / "tests" / "programs-cpp"
EXAMPLES_DIR = ROOT / "examples" / "cpp"


def sidecar_timeout(path, default):
    tf = path.with_suffix(".timeout")
    if tf.is_file():
        try:
            return max(1, int(tf.read_text().strip()))
        except ValueError:
            pass
    return default

GPP = shutil.which("g++")
CLANGXX = shutil.which("clang++")


def load_suite():
    spec = importlib.util.spec_from_file_location("test_cpp", CPP_DIR / "test_cpp.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def run(cmd, inp, timeout, env_extra=None):
    env = dict(os.environ)
    if env_extra:
        env.update(env_extra)
    try:
        r = subprocess.run(cmd, input=inp, capture_output=True, text=True,
                           timeout=timeout, env=env, cwd=ROOT)
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return "timeout", "", ""
    except Exception as e:  # noqa: BLE001
        return f"error:{e}", "", ""


def run_timed(cmd, inp, timeout, env_extra=None):
    t0 = time.perf_counter()
    rc, out, err = run(cmd, inp, timeout, env_extra)
    return rc, out, err, (time.perf_counter() - t0) * 1000.0


def parse_stats(err):
    """Extract (compile_ms, exec_ms, code_bytes) from CFabric `--stats`."""
    m = re.search(r"compile=([\d.]+)\s*(us|ms|s)", err or "")
    compile_ms = None
    if m:
        compile_ms = float(m.group(1)) * {"us": 0.001, "ms": 1.0, "s": 1000.0}[m.group(2)]
    m = re.search(r"exec=([\d.]+)\s*(us|ms|s)", err or "")
    exec_ms = None
    if m:
        exec_ms = float(m.group(1)) * {"us": 0.001, "ms": 1.0, "s": 1000.0}[m.group(2)]
    m = re.search(r"code=(\d+)\s*B", err or "")
    code_bytes = int(m.group(1)) if m else None
    return compile_ms, exec_ms, code_bytes


def sidecar_args(path):
    af = path.with_suffix(".args")
    if af.is_file():
        return shlex.split(af.read_text())
    return []


class Backend:
    def __init__(self, name, kind, cxx=None, opt=None):
        self.name = name
        self.kind = kind  # jit | exe | noopt | host
        self.cxx = cxx
        self.opt = opt

    def available(self):
        if self.kind == "host":
            return self.cxx is not None
        return CFABRIC.is_file()

    def build_and_run(self, src_path, inp, timeout, tmp, argv=()):
        metrics = {"compile_ms": None, "run_ms": None, "size_bytes": None}
        if self.kind in ("jit", "noopt"):
            env = {"CF_NO_OPT": "1"} if self.kind == "noopt" else None
            rc, out, err, wall = run_timed(
                [str(CFABRIC), "--stats", str(src_path), *argv], inp, timeout, env)
            compile_ms, exec_ms, code_bytes = parse_stats(err)
            metrics["compile_ms"] = compile_ms if compile_ms is not None else wall
            # --stats exec_ns can wrap to garbage for some programs;
            # fall back to wall minus compile in that case
            if exec_ms is not None and 0.0 <= exec_ms <= wall:
                metrics["run_ms"] = exec_ms
            else:
                metrics["run_ms"] = max(0.0, wall - metrics["compile_ms"])
            metrics["size_bytes"] = code_bytes
            return rc, out, err, metrics
        exe = tmp / f"{src_path.stem}.{self.name}.exe"
        if self.kind == "exe":
            rc, out, err, wall = run_timed(
                [str(CFABRIC), "--stats", "-o", str(exe), str(src_path)], "", timeout)
            compile_ms, _exec_ms, code_bytes = parse_stats(err)
            metrics["compile_ms"] = compile_ms if compile_ms is not None else wall
            metrics["code_bytes"] = code_bytes
        else:  # host
            rc, out, err, wall = run_timed(
                [self.cxx, "-std=c++17", "-w", f"-O{self.opt}",
                 "-o", str(exe), str(src_path)], "", timeout)
            metrics["compile_ms"] = wall
        if rc != 0:
            return rc, out, err, metrics
        if exe.is_file():
            metrics["size_bytes"] = exe.stat().st_size
        rc, out, err, wall = run_timed([str(exe), *argv], inp, timeout)
        metrics["run_ms"] = wall
        return rc, out, err, metrics


def backends():
    bs = [
        Backend("cfabric-jit", "jit"),
        Backend("cfabric-exe", "exe"),
        Backend("cfabric-noopt", "noopt"),
    ]
    for cxx, label in ((GPP, "g++"), (CLANGXX, "clang++")):
        for opt in (0, 2):
            bs.append(Backend(f"{label}-O{opt}", "host", cxx, opt))
    return bs


def collect_examples(only, suite):
    """Yield dicts: name, src_text (or path), stdin, expected (stdout, exit) or None."""
    examples = []
    for name, src, inp, out, code in suite.CASES:
        if only and only not in f"case:{name}":
            continue
        examples.append({"name": f"case:{name}", "kind": "case", "src_text": src,
                         "stdin": inp, "expected": (out, code), "timeout": 30,
                         "argv": []})
    if PROGRAMS_DIR.is_dir():
        for path in sorted(PROGRAMS_DIR.glob("*.cpp")):
            if only and only not in f"prog:{path.stem}":
                continue
            inp_file = path.with_suffix(".in")
            inp = inp_file.read_text() if inp_file.is_file() else ""
            examples.append({"name": f"prog:{path.stem}", "kind": "program",
                             "src_path": path, "stdin": inp, "expected": None,
                             "timeout": sidecar_timeout(path, 60),
                             "argv": sidecar_args(path)})
    if EXAMPLES_DIR.is_dir():
        for path in sorted(EXAMPLES_DIR.glob("*.cpp")):
            if only and only not in f"ex:{path.stem}":
                continue
            inp_file = path.with_suffix(".in")
            inp = inp_file.read_text() if inp_file.is_file() else ""
            examples.append({"name": f"ex:{path.stem}", "kind": "example",
                             "src_path": path, "stdin": inp, "expected": None,
                             "timeout": sidecar_timeout(path, 60),
                             "argv": sidecar_args(path)})
    return examples


def check_example(ex, bks, tmp):
    """Run one example on every backend; return per-backend verdicts."""
    src_path = ex.get("src_path")
    if src_path is None:
        src_path = tmp / f"{ex['name'].replace(':', '_')}.cpp"
        src_path.write_text(ex["src_text"])
    results = {}
    for bk in bks:
        if not bk.available():
            results[bk.name] = ("skip", "", "", {})
            continue
        rc, out, err, metrics = bk.build_and_run(
            src_path, ex["stdin"], ex["timeout"], tmp, ex.get("argv", ()))
        results[bk.name] = (rc, out, err, metrics)
    return results


def verdicts_for(ex, results, bnames):
    """Classify: returns (verdict per backend, quarantined bool, notes)."""
    hosts = [n for n in bnames if n.startswith(("g++", "clang++"))]
    host_results = {n: results[n] for n in hosts if results[n][0] != "skip"}
    quarantined = False
    notes = []
    consensus = None
    if ex["expected"] is not None:
        exp_out, exp_code = ex["expected"]
        consensus = (exp_code, exp_out)
        for n, (rc, out, err, _m) in host_results.items():
            if (rc, out) != consensus:
                notes.append(f"{n} disagrees with baked expectation")
                quarantined = True
    elif host_results:
        vals = {(rc, out) for rc, out, _e, _m in host_results.values()}
        if len(vals) == 1:
            consensus = next(iter(vals))
        else:
            quarantined = True
            notes.append("host compilers disagree: " +
                         ", ".join(f"{n}={r[0]}:{r[1][:40]!r}" for n, r in host_results.items()))
            # fall back to g++ if present as the least-bad oracle
            for pref in ("g++-O0", "g++-O2", "clang++-O0", "clang++-O2"):
                if pref in host_results:
                    consensus = (host_results[pref][0], host_results[pref][1])
                    break
    verdict = {}
    for n in bnames:
        rc, out, err = results[n][0], results[n][1], results[n][2]
        if rc == "skip":
            verdict[n] = "skip"
        elif consensus is None:
            verdict[n] = "?"
        elif (rc, out) == consensus:
            verdict[n] = "pass"
        else:
            verdict[n] = "FAIL"
    return verdict, quarantined, notes, consensus


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--only", default="", help="substring filter on example names")
    ap.add_argument("--jobs", type=int, default=1)
    ap.add_argument("--json", default="", help="write JSON report to this path")
    ap.add_argument("--timeout", type=int, default=0,
                    help="per-run timeout seconds (0 = per-example default)")
    ap.add_argument("--perf", action="store_true",
                    help="print compile/run time and size table for examples/cpp")
    args = ap.parse_args()

    assert CFABRIC.is_file(), "run `make cfabric` first"
    suite = load_suite()
    bks = backends()
    bnames = [b.name for b in bks]
    if not GPP and not CLANGXX:
        print("warning: no host C++ compiler found; oracle limited to baked CASES expectations",
              file=sys.stderr)

    examples = collect_examples(args.only, suite)
    if args.timeout:
        for ex in examples:
            ex["timeout"] = args.timeout

    rows = {}

    def do_example(ex):
        with tempfile.TemporaryDirectory(prefix="cf-matrix-") as td:
            results = check_example(ex, bks, Path(td))
        verdict, quarantined, notes, consensus = verdicts_for(ex, results, bnames)
        return ex["name"], verdict, quarantined, notes, {
            n: {"rc": str(results[n][0]), "stdout": results[n][1][:2000],
                "stderr": results[n][2][:2000],
                "metrics": results[n][3]} for n in bnames}

    if args.jobs > 1 and len(examples) > 1:
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            done = list(pool.map(do_example, examples))
    else:
        done = [do_example(ex) for ex in examples]
    for name, verdict, quarantined, notes, detail in done:
        rows[name] = {"verdict": verdict, "quarantined": quarantined,
                      "notes": notes, "detail": detail}

    # Negative cases: CFabric must reject; hosts are expected to accept.
    fail_rows = []
    for name, src, needle in suite.FAIL_CASES:
        if args.only and args.only not in name:
            continue
        with tempfile.TemporaryDirectory(prefix="cf-matrix-") as td:
            path = Path(td) / f"{name}.cpp"
            path.write_text(src)
            rc, out, err = run([str(CFABRIC), str(path)], "", 30)
            ok = rc != 0 and needle in (err + out)
            fail_rows.append((name, ok, rc, err))
            rows[f"neg:{name}"] = {
                "verdict": {n: ("pass" if ok else "FAIL") if n == "cfabric-jit" else "skip"
                            for n in bnames},
                "quarantined": False, "notes": [] if ok else [f"expected rejection containing {needle!r}"],
                "detail": {}}

    # Report table.
    colw = 13
    header = "example".ljust(38) + "".join(n[:12].ljust(colw) for n in bnames) + "notes"
    print(header)
    print("-" * len(header))
    sym = {"pass": "P", "FAIL": "F", "skip": "-", "?": "?"}
    totals = {n: [0, 0] for n in bnames}  # pass, total (non-quarantine, non-skip)
    cfabric_failures = 0
    for name in sorted(rows):
        r = rows[name]
        cells = ""
        for n in bnames:
            v = r["verdict"].get(n, "skip")
            if not r["quarantined"] and v in ("pass", "FAIL"):
                totals[n][1] += 1
                if v == "pass":
                    totals[n][0] += 1
            if n.startswith("cfabric") and v == "FAIL" and not r["quarantined"]:
                cfabric_failures += 1
            cells += sym.get(v, "?").ljust(colw)
        q = " [quarantined]" if r["quarantined"] else ""
        note = "; ".join(r["notes"])[:60]
        print(name[:37].ljust(38) + cells + q + (f" {note}" if note else ""))
    print("-" * len(header))
    for n in bnames:
        p, t = totals[n]
        print(f"{n:20s} {p}/{t} pass" + ("" if n.startswith("cfabric") else " (oracle)"))

    if args.perf:
        # Compact table: one row per program, representative backends only.
        # Fastest compile / run and smallest size per row are highlighted
        # (bold green); PASS green, FAIL red.
        use_color = (sys.stdout.isatty() or "CF_MATRIX_COLOR" in os.environ) \
            and "NO_COLOR" not in os.environ
        def win(txt):
            return f"\x1b[1;32m{txt}\x1b[0m" if use_color else txt
        def human_sz(v):
            if v is None:
                return "-"
            if v < 1024:
                return f"{v}B"
            return f"{v / 1024:.1f}K"
        def met_of(det):
            m = (det or {}).get("metrics") or {}
            return m.get("compile_ms"), m.get("run_ms"), m.get("size_bytes")
        def cell(mets, idx):
            toks = []
            for comp, val in enumerate(mets[idx]):
                txt = "-" if val is None else (f"{val:.0f}" if comp < 2 else human_sz(val))
                best = min((m[comp] for m in mets if m[comp] is not None), default=None)
                if use_color and val is not None and best is not None and val == best:
                    txt = win(txt)
                toks.append(txt)
            plain = "/".join("-" if v is None else (f"{v:.0f}" if c < 2 else human_sz(v))
                             for c, v in enumerate(mets[idx]))
            return " " * max(0, 15 - len(plain)) + "/".join(toks)
        print()
        hdr = (f"{'program':24s} {'result':7s} {'cfabric-jit':>15s} {'g++-O2':>15s} {'clang++-O2':>15s}")
        print("compile/run/size per backend (ms, bytes); bold green = row winner:")
        print(hdr)
        print("-" * len(hdr))
        for name in sorted(rows):
            if not name.startswith("ex:"):
                continue
            det = rows[name]["detail"]
            verdict = "PASS" if all(
                rows[name]["verdict"].get(n) in ("pass", "skip")
                for n in bnames if n.startswith("cfabric")) else "FAIL"
            if use_color:
                verdict = f"\x1b[32m{verdict}\x1b[0m" if verdict == "PASS" else f"\x1b[31m{verdict}\x1b[0m"
                pad = " " * (7 - len(rows[name]["verdict"].get("cfabric-jit", "")) - 3)
            else:
                pad = " " * (7 - len(verdict))
            mets = [met_of(det.get(n)) for n in ("cfabric-jit", "g++-O2", "clang++-O2")]
            print(f"{name:24s} {verdict}{pad} " + " ".join(cell(mets, i) for i in range(3)))

    if args.json:
        Path(args.json).write_text(json.dumps(
            {"backends": bnames, "examples": rows,
             "summary": {n: {"pass": totals[n][0], "total": totals[n][1]} for n in bnames},
             "cfabric_failures": cfabric_failures}, indent=1))
        print(f"json report: {args.json}")

    if cfabric_failures:
        print(f"{cfabric_failures} CFabric failure(s)")
        return 1
    print("no CFabric failures (host disagreements quarantined above)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
