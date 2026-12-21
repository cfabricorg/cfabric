#!/usr/bin/env python3
"""Compare CFabric native TypeScript with Bun.

Part 1 times the micro-probes in bench/ts/codegen.ts: CFabric's shared library is
called from codegen.c; Bun runs codegen_bun.ts directly, as `--compile` and as
`--compile --aot` executables.

Part 2 builds and runs each program in bench/ts/programs/*.ts with:
  - CFabric `--exe`
  - Bun `run` (source/JIT)
  - Bun `build --compile`
  - Bun `build --compile --aot` (experimental Bun 1.5+)
and reports build wall time, executable size, and startup-subtracted execution
wall time. All four modes must produce byte-identical stdout.
"""
import argparse
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "bench" / "ts" / "codegen.ts"
BUN_HARNESS = ROOT / "bench" / "ts" / "codegen_bun.ts"
C_HOST = ROOT / "bench" / "ts" / "codegen.c"
PROGRAM_DIR = ROOT / "bench" / "ts" / "programs"
STARTUP_SOURCE = ROOT / "examples" / "ts" / "hello.ts"

PROBES = (
    "choice", "branch", "truth", "textLength",
    "sumFor", "sumWhile", "sumClosure", "sumArray", "sumDynamic",
)
UNITS = {
    "choice": "call", "branch": "call", "truth": "call", "textLength": "call",
    "sumFor": "iteration", "sumWhile": "iteration", "sumClosure": "iteration",
    "sumArray": "iteration", "sumDynamic": "iteration",
}
PROBE_LINE = re.compile(r"^(\w+)\s+([0-9.]+)(?:\s+ns)?$")


def run(cmd, *, cwd=ROOT):
    start = time.perf_counter()
    result = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    elapsed_ms = (time.perf_counter() - start) * 1000.0
    if result.returncode != 0:
        raise RuntimeError(
            f"{' '.join(map(str, cmd))} failed ({result.returncode})\n"
            f"{result.stdout}{result.stderr}"
        )
    return elapsed_ms, result.stdout


def parse_probe_output(text):
    values = {}
    for line in text.splitlines():
        match = PROBE_LINE.match(line.strip())
        if match:
            values[match.group(1)] = float(match.group(2))
    missing = [name for name in PROBES if name not in values]
    if missing:
        raise RuntimeError(f"missing probe timings {missing} in:\n{text}")
    return {name: values[name] for name in PROBES}


def median_probes(runs):
    return {
        name: statistics.median(run[name] for run in runs)
        for name in PROBES
    }


def median_size(sizes):
    return int(statistics.median(sizes))


def build_repeated(build, *, runs, tmp, prefix):
    """Run a build command repeatedly; return (median ms, median bytes, path).

    Each build reuses one output path so large Bun executables do not pile up.
    """
    out = tmp / prefix
    times = []
    sizes = []
    for _ in range(runs):
        if out.exists():
            out.unlink()
        ms, _ = build(out)
        times.append(ms)
        sizes.append(out.stat().st_size)
    return statistics.median(times), median_size(sizes), out


def time_process(cmd, *, runs):
    """Warm up once, then return (median wall ms, stdout) over timed runs."""
    _, stdout = run(cmd)
    times = []
    for _ in range(runs):
        ms, out = run(cmd)
        if out != stdout:
            raise RuntimeError(f"non-deterministic output from {' '.join(cmd)}")
        times.append(ms)
    return statistics.median(times), stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default=str(ROOT / "cfabric"),
                        help="CFabric executable (default: ./cfabric)")
    parser.add_argument("--cc", default="cc", help="C compiler for codegen.c")
    parser.add_argument("--runs", type=int, default=3,
                        help="process runs per execution timing (default: 3)")
    parser.add_argument("--probe-runs", type=int, default=5,
                        help="process runs per probe timing (default: 5)")
    parser.add_argument("--build-runs", type=int, default=3,
                        help="build iterations for wall/artifact medians (default: 3)")
    parser.add_argument("--startup-runs", type=int, default=15,
                        help="rounds for the empty-program startup baseline (default: 15)")
    parser.add_argument("--programs", nargs="+",
                        help="program sources (default: bench/ts/programs/*.ts)")
    parser.add_argument("--out", help="write the Markdown result here")
    args = parser.parse_args()

    compiler = Path(args.compiler).resolve()
    if not compiler.exists():
        print(f"SKIP: CFabric executable not found: {compiler}", file=sys.stderr)
        return 77

    bun = shutil.which("bun")
    if not bun:
        print("SKIP: bun not installed on PATH", file=sys.stderr)
        return 0

    if args.programs:
        programs = [
            Path(path) if Path(path).is_absolute() else (ROOT / path).resolve()
            for path in args.programs
        ]
    else:
        programs = sorted(PROGRAM_DIR.glob("*.ts"))
    if not programs:
        raise RuntimeError(f"no TypeScript programs found in {PROGRAM_DIR}")
    for path in programs:
        if not path.exists():
            raise RuntimeError(f"program not found: {path}")

    bun_version = subprocess.check_output([bun, "--version"], text=True).strip()
    cfabric_version = subprocess.check_output(
        [str(compiler), "--version"], text=True, stderr=subprocess.DEVNULL
    ).strip()

    probe_results = {}
    probe_builds = {}
    program_rows = []
    startup = {}

    with tempfile.TemporaryDirectory(prefix="cfabric-ts-matrix-") as directory:
        tmp = Path(directory)

        # --- Part 1: codegen probes -------------------------------------
        suffix = ".dylib" if sys.platform == "darwin" else ".so"
        lib_path = tmp / f"codegen{suffix}"

        def shared_build(out):
            return run([str(compiler), "-shared", "-o", str(out), str(SOURCE)])

        cf_ms, cf_size, lib_path = build_repeated(
            shared_build, runs=args.build_runs, tmp=tmp, prefix=f"codegen{suffix}"
        )
        probe_builds["CFabric `-shared`"] = (cf_ms, cf_size)

        host = tmp / "codegen-host"
        host_cmd = [
            args.cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            f"-I{ROOT / 'include'}", f"-I{ROOT / 'src'}",
            str(C_HOST), str(lib_path), "-o", str(host),
        ]
        if sys.platform.startswith("linux"):
            host_cmd.append("-lm")
        run(host_cmd)

        def probe_median(cmd):
            run(cmd)  # discarded warm-up process
            return median_probes([
                parse_probe_output(run(cmd)[1]) for _ in range(args.probe_runs)
            ])

        probe_results["cfabric"] = probe_median([str(host)])
        probe_results["bun_run"] = probe_median([bun, "run", str(BUN_HARNESS)])

        def bun_probe_build(label, label_text, extra_flags):
            def build(out):
                return run([
                    bun, "build", *extra_flags, str(BUN_HARNESS),
                    "--outfile", str(out),
                ])

            ms, size, binary = build_repeated(
                build, runs=args.build_runs, tmp=tmp, prefix=f"codegen-{label}"
            )
            probe_builds[label_text] = (ms, size)
            result = probe_median([str(binary)])
            binary.unlink(missing_ok=True)
            return result

        probe_results["bun_compile"] = bun_probe_build(
            "compile", "Bun `--compile`", ["--compile"]
        )
        probe_results["bun_aot"] = bun_probe_build(
            "aot", "Bun `--compile --aot`", ["--compile", "--aot"]
        )

        # --- Part 2: full programs --------------------------------------
        for source in programs:
            name = source.stem
            row = {"name": name, "build": {}, "size": {}, "exec": {}, "output": None}

            def cf_build(out, source=source):
                return run([str(compiler), "--exe", "-o", str(out), str(source)])

            def compile_build(out, source=source):
                return run([bun, "build", "--compile", str(source),
                            "--outfile", str(out)])

            def aot_build(out, source=source):
                return run([bun, "build", "--compile", "--aot", str(source),
                            "--outfile", str(out)])

            cf_ms, cf_size, cf_bin = build_repeated(
                cf_build, runs=args.build_runs, tmp=tmp, prefix=f"{name}-cf"
            )
            bc_ms, bc_size, bc_bin = build_repeated(
                compile_build, runs=args.build_runs, tmp=tmp, prefix=f"{name}-bc"
            )
            aot_ms, aot_size, aot_bin = build_repeated(
                aot_build, runs=args.build_runs, tmp=tmp, prefix=f"{name}-aot"
            )
            row["build"] = {
                "cfabric": cf_ms, "bun_compile": bc_ms, "bun_aot": aot_ms,
            }
            row["size"] = {
                "cfabric": cf_size, "bun_compile": bc_size, "bun_aot": aot_size,
            }

            outputs = {}
            for engine, cmd in (
                ("cfabric", [str(cf_bin)]),
                ("bun_run", [bun, "run", str(source)]),
                ("bun_compile", [str(bc_bin)]),
                ("bun_aot", [str(aot_bin)]),
            ):
                wall_ms, output = time_process(cmd, runs=args.runs)
                outputs[engine] = output
                row["exec"][engine] = wall_ms

            if len(set(outputs.values())) != 1:
                details = "\n".join(
                    f"  {engine}: {output!r}" for engine, output in outputs.items()
                )
                raise RuntimeError(f"stdout mismatch for {source}:\n{details}")
            row["output"] = outputs["cfabric"]
            for path in (cf_bin, bc_bin, aot_bin):
                path.unlink(missing_ok=True)
            program_rows.append(row)

        # Startup baselines (built like the program executables, run once).
        startup_bins = {
            "cfabric": tmp / "startup-cf",
            "bun_compile": tmp / "startup-bc",
            "bun_aot": tmp / "startup-aot",
        }
        run([str(compiler), "--exe", "-o", str(startup_bins["cfabric"]),
             str(STARTUP_SOURCE)])
        run([bun, "build", "--compile", str(STARTUP_SOURCE),
             "--outfile", str(startup_bins["bun_compile"])])
        run([bun, "build", "--compile", "--aot", str(STARTUP_SOURCE),
             "--outfile", str(startup_bins["bun_aot"])])
        startup_cmds = {
            "cfabric": [str(startup_bins["cfabric"])],
            "bun_run": [bun, "run", str(STARTUP_SOURCE)],
            "bun_compile": [str(startup_bins["bun_compile"])],
            "bun_aot": [str(startup_bins["bun_aot"])],
        }
        for cmd in startup_cmds.values():
            run(cmd)  # warm up each mode
        startup_times = {engine: [] for engine in startup_cmds}
        for _ in range(args.startup_runs):
            for engine, cmd in startup_cmds.items():
                startup_times[engine].append(run(cmd)[0])
        for engine, times in startup_times.items():
            # Fastest observed startup is the least contaminated by scheduler
            # noise; a transiently loaded median can exceed a short program's
            # whole wall time and clamp its startup-subtracted cost to zero.
            startup[engine] = min(times)

    modes = [
        ("cfabric", "CFabric"),
        ("bun_run", "Bun run"),
        ("bun_compile", "Bun `--compile`"),
        ("bun_aot", "Bun `--compile --aot`"),
    ]
    lines = [
        "# TypeScript benchmark matrix (CFabric vs Bun)",
        "",
        f"- Host: {platform.machine()} · {platform.system()} {platform.release()}",
        f"- CFabric: {cfabric_version}",
        f"- Bun: {bun_version}",
        f"- Method: probe timings are medians of {args.probe_runs} process runs; "
        f"program execution timings are medians of {args.runs} process runs; "
        f"build timings are medians of {args.build_runs} builds; startup baseline "
        f"is the fastest of {args.startup_runs} runs: "
        + ", ".join(f"{label} {startup[key]:.2f} ms" for key, label in modes),
        f"- Probe source: `bench/ts/codegen.ts`, `bench/ts/codegen.c`, "
        f"`bench/ts/codegen_bun.ts`",
        "",
        "## Probe execution (bench/ts/codegen.ts)",
        "",
        "| Probe | Unit | " + " | ".join(label for _, label in modes) + " |",
        "| :--- | :---: | " + " | ".join("---:" for _ in modes) + " |",
    ]
    for probe in PROBES:
        cells = [f"{probe_results[key][probe]:.2f}" for key, _ in modes]
        lines.append(
            f"| `{probe}` | {UNITS[probe]} | " + " | ".join(cells) + " |"
        )
    lines += [
        "",
        "Times are nanoseconds per call or iteration. Lower is better.",
        "",
        "## Probe build and artifact",
        "",
        "| Build | Wall (ms) | Artifact (bytes) |",
        "| :--- | ---: | ---: |",
    ]
    for label, (ms, size) in probe_builds.items():
        lines.append(f"| {label} | {ms:.2f} | {size:,} |")

    lines += [
        "",
        f"## Program build time (ms, median of {args.build_runs})",
        "",
        "| Program | CFabric `--exe` | Bun `--compile` | Bun `--compile --aot` |",
        "| :--- | ---: | ---: | ---: |",
    ]
    for row in program_rows:
        lines.append(
            f"| `{row['name']}` | {row['build']['cfabric']:.2f} "
            f"| {row['build']['bun_compile']:.2f} "
            f"| {row['build']['bun_aot']:.2f} |"
        )

    lines += [
        "",
        "## Program binary size (bytes)",
        "",
        "| Program | CFabric `--exe` | Bun `--compile` | Bun `--compile --aot` |",
        "| :--- | ---: | ---: | ---: |",
    ]
    for row in program_rows:
        lines.append(
            f"| `{row['name']}` | {row['size']['cfabric']:,} "
            f"| {row['size']['bun_compile']:,} "
            f"| {row['size']['bun_aot']:,} |"
        )

    lines += [
        "",
        "## Program execution time (ms, startup-subtracted)",
        "",
        "| Program | " + " | ".join(label for _, label in modes) + " |",
        "| :--- | " + " | ".join("---:" for _ in modes) + " |",
    ]
    for row in program_rows:
        cells = []
        for key, _ in modes:
            net = max(0.0, row["exec"][key] - startup[key])
            cells.append(f"{net:.2f}")
        lines.append(f"| `{row['name']}` | " + " | ".join(cells) + " |")

    lines += [
        "",
        "Startup baselines subtracted above (fastest wall time of "
        f"`{STARTUP_SOURCE.relative_to(ROOT)}` built/run the same way): "
        + ", ".join(f"{label} {startup[key]:.2f} ms" for key, label in modes) + ".",
        "",
        "## Gap vs fastest Bun (execution; higher = larger CFabric gap)",
        "",
        "| Program | Fastest Bun | CFabric / best Bun |",
        "| :--- | :--- | ---: |",
    ]
    bun_modes = [key for key, _ in modes if key != "cfabric"]
    gaps = []
    for row in program_rows:
        nets = {key: max(0.0, row["exec"][key] - startup[key]) for key in bun_modes}
        positive = [key for key in bun_modes if nets[key] > 0]
        best_key = min(positive or bun_modes, key=lambda key: nets[key])
        best = nets[best_key]
        cf = max(0.0, row["exec"]["cfabric"] - startup["cfabric"])
        label = dict(modes)[best_key]
        ratio = cf / best if best > 0 else None
        sort_key = ratio if ratio is not None else float("inf")
        gaps.append((sort_key, ratio, row["name"], label))
    for _, ratio, name, label in sorted(gaps, reverse=True):
        shown = f"**{ratio:.2f}×**" if ratio is not None else "**n/a**"
        lines.append(f"| `{name}` | {label} | {shown} |")

    lines += [
        "",
        f"Correctness: all {len(program_rows)} programs produced byte-identical "
        "stdout across CFabric and all three Bun modes.",
        "",
    ]
    output = "\n".join(lines)
    print(output)
    if args.out:
        Path(args.out).write_text(output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
