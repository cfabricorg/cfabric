#!/usr/bin/env python3
"""Benchmark matrix for CFabric direct-IR Python vs CPython 3 and Numba @njit."""
import argparse
import math
import os
import py_compile
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")


def find_numba_python(explicit):
    cands = [explicit] if explicit else [
        sys.executable,
        "/opt/homebrew/bin/python3",
        "/opt/homebrew/bin/python3.15",
        shutil.which("python3") or "",
    ]
    seen = set()
    for py in cands:
        if not py or py in seen or not os.path.isfile(py) or not os.access(py, os.X_OK):
            continue
        seen.add(py)
        r = subprocess.run([py, "-c", "import numba; print(numba.__version__)"],
                           capture_output=True, text=True)
        if r.returncode == 0:
            return py, r.stdout.strip()
    return None, None


def median_ms(fn, runs):
    times = []
    out = None
    for _ in range(runs):
        t0 = time.perf_counter()
        out = fn()
        times.append((time.perf_counter() - t0) * 1000.0)
    return statistics.median(times), out


def geomean(vals):
    vals = [v for v in vals if v and v > 0]
    if not vals:
        return None
    return math.exp(sum(math.log(v) for v in vals) / len(vals))


def bench_numba(numba_py, src, runs):
    driver = (
        "import importlib.util, time, json, numba\n"
        f"spec = importlib.util.spec_from_file_location('b', {src!r})\n"
        "m = importlib.util.module_from_spec(spec)\n"
        "spec.loader.exec_module(m)\n"
        "for k in list(vars(m)):\n"
        "    if callable(getattr(m, k)) and not k.startswith('_'):\n"
        "        setattr(m, k, numba.njit(getattr(m, k)))\n"
        "t0 = time.perf_counter()\n"
        "res = m.run()\n"
        "cold = (time.perf_counter() - t0) * 1000.0\n"
        "warm = []\n"
        f"for _ in range({runs}):\n"
        "    tw = time.perf_counter()\n"
        "    res = m.run()\n"
        "    warm.append((time.perf_counter() - tw) * 1000.0)\n"
        "print(json.dumps({'out': str(res), 'cold_ms': cold, 'warm_ms': warm}))\n"
    )
    r = subprocess.run([numba_py, "-c", driver], capture_output=True, text=True)
    if r.returncode != 0:
        return None, None, None, r.stderr.strip().splitlines()[-1] if r.stderr.strip() else "error"
    import json
    data = json.loads(r.stdout.strip().splitlines()[-1])
    return data["out"], data["cold_ms"], statistics.median(data["warm_ms"]), None


def fmt_ms(v):
    if v is None:
        return "n/a"
    if v >= 1000.0:
        return f"{v / 1000.0:.2f}s"
    if v < 1.0:
        return f"{v:.3f}ms"
    return f"{v:.2f}ms"


def dir_size_bytes(path):
    total = 0
    if not path or not os.path.exists(path):
        return 0
    if os.path.isfile(path):
        return os.path.getsize(path)
    for root, _, files in os.walk(path):
        for fn in files:
            fp = os.path.join(root, fn)
            if os.path.isfile(fp) and not os.path.islink(fp):
                total += os.path.getsize(fp)
    return total


def measure_runtime_footprints(cpy, numba_py):
    """Return human-readable runtime footprint lines (bytes -> MB)."""
    out = []
    # CPython executable + shared library + stdlib
    code = (
        "import os, sys, sysconfig, json\n"
        "exe = os.path.realpath(sys.executable)\n"
        "libdir = sysconfig.get_config_var('LIBDIR') or ''\n"
        "ldlib = sysconfig.get_config_var('LDLIBRARY') or ''\n"
        "libpath = os.path.join(libdir, ldlib) if (libdir and ldlib) else ''\n"
        "stdlib = sysconfig.get_path('stdlib') or ''\n"
        "print(json.dumps({'exe': exe, 'lib': libpath, 'stdlib': stdlib}))\n"
    )
    r = subprocess.run([cpy, "-c", code], capture_output=True, text=True)
    if r.returncode == 0:
        import json
        info = json.loads(r.stdout.strip())
        exe_b = dir_size_bytes(info.get("exe", ""))
        lib_b = dir_size_bytes(info.get("lib", ""))
        std_b = dir_size_bytes(info.get("stdlib", ""))
        tot_mb = (exe_b + lib_b + std_b) / (1024.0 * 1024.0)
        out.append(
            f"CPython runtime footprint: {tot_mb:.1f} MB "
            f"(exe {exe_b / 1024.0:.0f} KB + libpython {lib_b / (1024.0 * 1024.0):.1f} MB + stdlib {std_b / (1024.0 * 1024.0):.1f} MB)"
        )
    if numba_py:
        ncode = (
            "import os, json, numba, llvmlite\n"
            "print(json.dumps({'numba': os.path.dirname(numba.__file__), 'llvmlite': os.path.dirname(llvmlite.__file__)}))\n"
        )
        rn = subprocess.run([numba_py, "-c", ncode], capture_output=True, text=True)
        if rn.returncode == 0:
            import json
            ninfo = json.loads(rn.stdout.strip())
            nb_b = dir_size_bytes(ninfo.get("numba", ""))
            ll_b = dir_size_bytes(ninfo.get("llvmlite", ""))
            out.append(
                f"Numba + llvmlite footprint: {(nb_b + ll_b) / (1024.0 * 1024.0):.1f} MB "
                f"(numba {nb_b / (1024.0 * 1024.0):.1f} MB + llvmlite {ll_b / (1024.0 * 1024.0):.1f} MB)"
            )
    return out


_RE_COMPILE_US = re.compile(r"compile=([0-9.]+)\s*us")
_RE_EXEC_MS = re.compile(r"exec=([0-9.]+)\s*ms")


def bench_cfabric_stats(src, runs):
    """Run `./cfabric --stats <src>` and return (out, compile_ms_med, exec_ms_med, wall_ms_med)."""
    comp_times = []
    exec_times = []
    wall_times = []
    out = ""
    for _ in range(runs):
        t0 = time.perf_counter()
        r = subprocess.run([CFABRIC, "--stats", src], capture_output=True, text=True)
        wall_times.append((time.perf_counter() - t0) * 1000.0)
        if r.returncode != 0:
            return None, None, None, None
        out = r.stdout.strip()
        m_c = _RE_COMPILE_US.search(r.stderr)
        m_e = _RE_EXEC_MS.search(r.stderr)
        if m_c:
            comp_times.append(float(m_c.group(1)) / 1000.0)
        if m_e:
            exec_times.append(float(m_e.group(1)))
    return (
        out,
        statistics.median(comp_times) if comp_times else None,
        statistics.median(exec_times) if exec_times else None,
        statistics.median(wall_times) if wall_times else None,
    )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--only", type=str, default="")
    ap.add_argument("--python", type=str, default="")
    ap.add_argument("--save", type=str, default="")
    args = ap.parse_args()

    only = {s.strip() for s in args.only.split(",") if s.strip()}
    files = sorted(f for f in os.listdir(HERE) if f.endswith(".py") and f not in ("run.py", "fastapi_load.py"))
    if only:
        files = [f for f in files if os.path.splitext(f)[0] in only]

    numba_py, numba_ver = find_numba_python(args.python)
    cpy = numba_py or sys.executable

    lines = []
    header = f"# CFabric Direct-IR Python Benchmark Matrix (runs={args.runs})"
    meta = f"Host Python: {cpy} | Numba: {numba_ver or 'not installed'}"
    lines.append(header)
    lines.append(meta)
    lines.append("")
    lines.append("| Benchmark | `.py` | `.pyc` | CF size | CF compile | CF `exec=` | CF `-o` wall | CPython | Numba cold | Numba warm | `exec=` vs Numba | Compile vs Numba |")
    lines.append("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")

    cf_vs_cpy = []
    cf_vs_numba_exec = []
    cf_vs_numba_wall = []
    cf_compiles = []
    nb_colds = []
    src_sizes = []
    pyc_sizes = []
    sizes = []

    tmpdir = tempfile.mkdtemp(prefix="cfabric_pybench_")
    try:
        for fname in files:
            name = os.path.splitext(fname)[0]
            src = os.path.join(HERE, fname)
            exe = os.path.join(tmpdir, name)

            # Source .py and CPython .pyc bytecode sizes
            src_b = os.path.getsize(src)
            pyc_path = os.path.join(tmpdir, f"{name}.pyc")
            try:
                py_compile.compile(src, cfile=pyc_path, doraise=True)
                pyc_b = os.path.getsize(pyc_path)
            except py_compile.PyCompileError:
                pyc_b = 0

            # Reference CPython
            cpy_ms, ref_res = median_ms(
                lambda: subprocess.run([cpy, src], capture_output=True, text=True), 1
            )
            ref_out = ref_res.stdout.strip()

            # CFabric standalone -o compile + run
            t0 = time.perf_counter()
            bld = subprocess.run([CFABRIC, "-o", exe, src], capture_output=True, text=True)
            cf_comp_ms = (time.perf_counter() - t0) * 1000.0
            if bld.returncode != 0:
                lines.append(f"| `{name}` | {src_b} B | {pyc_b} B | ERR | ERR | ERR | ERR | {fmt_ms(cpy_ms)} | - | - | - | - |")
                print(f"BUILD ERR {name}: {bld.stderr.strip()}", file=sys.stderr)
                continue
            sz_kb = os.path.getsize(exe) / 1024.0
            cf_run_ms, cf_res = median_ms(
                lambda: subprocess.run([exe], capture_output=True, text=True), args.runs
            )
            cf_out = cf_res.stdout.strip()
            if cf_out != ref_out:
                print(f"MISMATCH {name}: cpy={ref_out!r} cf={cf_out!r}", file=sys.stderr)

            # CFabric JIT --stats (pure compile + pure in-process exec=)
            jit_out, cf_jit_comp_ms, cf_exec_ms, _ = bench_cfabric_stats(src, args.runs)
            if jit_out is not None and jit_out != ref_out:
                print(f"JIT MISMATCH {name}: cpy={ref_out!r} cf={jit_out!r}", file=sys.stderr)

            nb_cold = nb_warm = None
            if numba_py:
                nb_out, nb_cold, nb_warm, nb_err = bench_numba(numba_py, src, args.runs)
                if nb_err:
                    print(f"NUMBA ERR {name}: {nb_err}", file=sys.stderr)
                elif nb_out != ref_out:
                    print(f"NUMBA MISMATCH {name}: cpy={ref_out!r} nb={nb_out!r}", file=sys.stderr)

            comp_shown = cf_jit_comp_ms if cf_jit_comp_ms is not None else cf_comp_ms
            sp_cpy = (cpy_ms / cf_exec_ms) if (cf_exec_ms and cf_exec_ms > 0) else None
            sp_nb_exec = (nb_warm / cf_exec_ms) if (nb_warm and cf_exec_ms and cf_exec_ms > 0) else None
            sp_nb_wall = (nb_warm / cf_run_ms) if (nb_warm and cf_run_ms > 0) else None
            sp_comp = (nb_cold / comp_shown) if (nb_cold and comp_shown and comp_shown > 0) else None
            if sp_cpy:
                cf_vs_cpy.append(sp_cpy)
            if sp_nb_exec:
                cf_vs_numba_exec.append(sp_nb_exec)
            if sp_nb_wall:
                cf_vs_numba_wall.append(sp_nb_wall)
            if comp_shown:
                cf_compiles.append(comp_shown)
            if nb_cold:
                nb_colds.append(nb_cold)
            src_sizes.append(src_b)
            if pyc_b:
                pyc_sizes.append(pyc_b)
            sizes.append(sz_kb)

            row = (
                f"| `{name}` | {src_b} B | {f'{pyc_b} B' if pyc_b else 'n/a'} | {sz_kb:.0f} KB | "
                f"{fmt_ms(comp_shown)} | {fmt_ms(cf_exec_ms)} | {fmt_ms(cf_run_ms)} | "
                f"{fmt_ms(cpy_ms)} | {fmt_ms(nb_cold)} | {fmt_ms(nb_warm)} | "
                f"{f'{sp_nb_exec:.2f}x' if sp_nb_exec else 'n/a'} | {f'{sp_comp:.0f}x' if sp_comp else 'n/a'} |"
            )
            lines.append(row)
            print(row, flush=True)

        lines.append("")
        gm_cpy = geomean(cf_vs_cpy)
        gm_nb_exec = geomean(cf_vs_numba_exec)
        gm_nb_wall = geomean(cf_vs_numba_wall)
        gm_comp = geomean(cf_compiles)
        gm_nb_cold = geomean(nb_colds)
        gm_src = geomean(src_sizes)
        gm_pyc = geomean(pyc_sizes)
        gm_sz = geomean(sizes)
        summary = [
            f"Geometric mean CFabric JIT compile (`--stats`): {fmt_ms(gm_comp)}",
            f"Geometric mean Numba cold compile+1st call: {fmt_ms(gm_nb_cold)}"
            + (f" (CFabric is {gm_nb_cold / gm_comp:.0f}x faster to compile)" if gm_nb_cold and gm_comp else ""),
            f"Geometric mean CFabric `exec=` vs CPython: {f'{gm_cpy:.1f}x faster' if gm_cpy else 'n/a'}",
            f"Geometric mean CFabric `exec=` vs Numba warm: {f'{gm_nb_exec:.2f}x' if gm_nb_exec else 'n/a'}",
            f"Geometric mean CFabric `-o` wall vs Numba warm: {f'{gm_nb_wall:.2f}x' if gm_nb_wall else 'n/a'}",
            f"Geometric mean `.py` source size: {f'{gm_src:.0f} B' if gm_src else 'n/a'}",
            f"Geometric mean `.pyc` bytecode size: {f'{gm_pyc:.0f} B' if gm_pyc else 'n/a'}",
            f"Geometric mean CFabric standalone binary size: {f'{gm_sz:.0f} KB' if gm_sz else 'n/a'} (zero runtime dependency)",
        ]
        summary.extend(measure_runtime_footprints(cpy, numba_py))
        lines.extend(summary)
        for s in summary:
            print(s)
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)

    if args.save:
        with open(args.save, "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
