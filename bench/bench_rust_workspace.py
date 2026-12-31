#!/usr/bin/env python3
"""Multi-crate cold-build benchmark: cfpkg (cfabric) vs cargo (rustc).

Generates a deterministic ripgrep-shaped Rust workspace (layered dependency DAG,
structs, enums, traits, generics, closures, macros, match branches) and times
cold builds of `cfpkg build --no-cache` vs `cargo build`, verifying identical
runtime output.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CFABRIC = ROOT / "cfabric"
DEFAULT_CFPKG = ROOT / "cfpkg"


def build_dag(num_crates: int) -> list[tuple[str, list[str], bool]]:
    """Return [(crate_name, [dep_names], is_bin), ...] in topological order."""
    if num_crates < 2:
        return [("app", [], True)]
    lib_count = num_crates - 1
    # 4 library layers roughly matching ripgrep's fan-out/fan-in shape.
    l0 = max(1, (lib_count * 30) // 100)
    l1 = max(1, (lib_count * 25) // 100)
    l2 = max(1, (lib_count * 25) // 100)
    l3 = max(0, lib_count - l0 - l1 - l2)

    layers: list[list[str]] = [[], [], [], []]
    specs: list[tuple[str, list[str], bool]] = []
    idx = 0
    for i in range(l0):
        name = f"leaf_{i}"
        layers[0].append(name)
        specs.append((name, [], False))
        idx += 1
    for i in range(l1):
        name = f"syn_{i}"
        deps = [layers[0][i % len(layers[0])], layers[0][(i + 1) % len(layers[0])]]
        deps = list(dict.fromkeys(deps))
        layers[1].append(name)
        specs.append((name, deps, False))
        idx += 1
    for i in range(l2):
        name = f"auto_{i}"
        deps = [
            layers[0][i % len(layers[0])],
            layers[1][i % len(layers[1])],
            layers[1][(i + 1) % len(layers[1])],
        ]
        deps = list(dict.fromkeys(deps))
        layers[2].append(name)
        specs.append((name, deps, False))
        idx += 1
    for i in range(l3):
        name = f"search_{i}"
        deps = [
            layers[1][i % len(layers[1])],
            layers[2][i % len(layers[2])],
            layers[2][(i + 1) % len(layers[2])],
        ]
        deps = list(dict.fromkeys(deps))
        layers[3].append(name)
        specs.append((name, deps, False))
        idx += 1

    root_deps = list(layers[3]) if layers[3] else list(layers[2])
    if layers[0]:
        root_deps.append(layers[0][0])
    if layers[2]:
        root_deps.append(layers[2][0])
    root_deps = list(dict.fromkeys(root_deps))
    specs.append(("app", root_deps, True))
    return specs


def gen_lib_source(name: str, deps: list[str], fns_per_crate: int, seed: int) -> str:
    lines: list[str] = []
    lines.append(f"#[macro_export]\n")
    lines.append(f"macro_rules! mix_{name} {{\n")
    lines.append(f"    ($a:expr, $b:expr) => {{ (($a).wrapping_mul(31).wrapping_add($b)) }};\n")
    lines.append(f"}}\n\n")

    lines.append(f"pub struct State_{name} {{\n")
    lines.append(f"    pub a: i64,\n")
    lines.append(f"    pub b: i64,\n")
    lines.append(f"    pub tag: i64,\n")
    lines.append(f"}}\n\n")

    lines.append(f"pub enum Mode_{name} {{\n")
    lines.append(f"    Alpha(i64),\n")
    lines.append(f"    Beta(i64, i64),\n")
    lines.append(f"    Gamma,\n")
    lines.append(f"}}\n\n")

    lines.append(f"pub trait Scorer_{name} {{\n")
    lines.append(f"    fn score(&self, x: i64) -> i64;\n")
    lines.append(f"    fn doubled(&self, x: i64) -> i64 {{\n")
    lines.append(f"        self.score(x).wrapping_mul(2)\n")
    lines.append(f"    }}\n")
    lines.append(f"}}\n\n")

    lines.append(f"impl Scorer_{name} for State_{name} {{\n")
    lines.append(f"    fn score(&self, x: i64) -> i64 {{\n")
    lines.append(f"        let mut acc = self.a.wrapping_add(x);\n")
    lines.append(f"        acc = acc.wrapping_mul(3).wrapping_add(self.b);\n")
    lines.append(f"        acc ^ self.tag\n")
    lines.append(f"    }}\n")
    lines.append(f"}}\n\n")

    lines.append(f"impl State_{name} {{\n")
    lines.append(f"    pub fn new(a: i64, b: i64) -> Self {{\n")
    lines.append(f"        Self {{ a, b, tag: {seed + 7} }}\n")
    lines.append(f"    }}\n")
    lines.append(f"    pub fn step(&mut self, delta: i64) -> i64 {{\n")
    lines.append(f"        self.a = self.a.wrapping_add(delta);\n")
    lines.append(f"        self.b = self.b.wrapping_add(self.a & 255);\n")
    lines.append(f"        self.a ^ self.b\n")
    lines.append(f"    }}\n")
    lines.append(f"}}\n\n")

    lines.append(f"pub fn eval_mode_{name}(m: Mode_{name}, k: i64) -> i64 {{\n")
    lines.append(f"    match m {{\n")
    lines.append(f"        Mode_{name}::Alpha(v) => v.wrapping_add(k),\n")
    lines.append(f"        Mode_{name}::Beta(x, y) => x.wrapping_mul(3).wrapping_add(y).wrapping_add(k),\n")
    lines.append(f"        Mode_{name}::Gamma => k.wrapping_add(13),\n")
    lines.append(f"    }}\n")
    lines.append(f"}}\n\n")

    lines.append(f"pub fn gen_fold_{name}<T: Scorer_{name}>(s: &T, x: i64) -> i64 {{\n")
    lines.append(f"    s.score(x).wrapping_add(s.doubled(x + 1))\n")
    lines.append(f"}}\n\n")

    # Generate N functions with branches/match/borrows/macros/closures.
    for i in range(fns_per_crate):
        k1 = (seed * 17 + i * 13 + 5) & 1023
        k2 = (seed * 29 + i * 7 + 11) & 1023
        prev_call = f"fn_{name}_{i - 1}(acc)" if i > 0 and (i % 8 == 0) else "acc"
        lines.append(f"pub fn fn_{name}_{i}(x: i64) -> i64 {{\n")
        lines.append(f"    let mut acc = mix_{name}!(x, {k1});\n")
        lines.append(f"    let r = &acc;\n")
        lines.append(f"    acc = match (*r) & 3 {{\n")
        lines.append(f"        0 => acc.wrapping_add({k2}),\n")
        lines.append(f"        1 => acc.wrapping_sub({k2}),\n")
        lines.append(f"        2 => acc ^ {k1},\n")
        lines.append(f"        _ => acc.wrapping_mul(3).wrapping_add(1),\n")
        lines.append(f"    }};\n")
        if i % 16 == 0:
            lines.append(f"    let f = |v: i64| v.wrapping_add({k1});\n")
            lines.append(f"    acc = f(acc);\n")
        lines.append(f"    {prev_call}\n")
        lines.append(f"}}\n\n")

    lines.append(f"pub fn entry_{name}(x: i64) -> i64 {{\n")
    lines.append(f"    let mut st = State_{name}::new(x, {seed + 1});\n")
    lines.append(f"    let mut acc = gen_fold_{name}(&st, x);\n")
    lines.append(f"    acc = acc.wrapping_add(st.step(x & 15));\n")
    lines.append(f"    acc = acc.wrapping_add(eval_mode_{name}(Mode_{name}::Beta(acc, x), {seed + 3}));\n")
    stride = max(1, fns_per_crate // 8)
    for i in range(0, fns_per_crate, stride):
        lines.append(f"    acc = acc.wrapping_add(fn_{name}_{i}(acc));\n")
    for dep in deps:
        lines.append(f"    acc = acc.wrapping_add({dep}::entry_{dep}(acc));\n")
    lines.append(f"    acc\n")
    lines.append(f"}}\n")
    return "".join(lines)


def gen_bin_source(deps: list[str], fns_per_crate: int) -> str:
    lines: list[str] = []
    for i in range(fns_per_crate):
        k = (i * 37 + 19) & 1023
        lines.append(f"fn app_fn_{i}(x: i64) -> i64 {{\n")
        lines.append(f"    let y = x.wrapping_mul(5).wrapping_add({k});\n")
        lines.append(f"    match y & 3 {{\n")
        lines.append(f"        0 => y.wrapping_add(11),\n")
        lines.append(f"        1 => y ^ 0x55,\n")
        lines.append(f"        2 => y.wrapping_sub(7),\n")
        lines.append(f"        _ => y.wrapping_add(3),\n")
        lines.append(f"    }}\n")
        lines.append(f"}}\n\n")
    lines.append("fn main() {\n")
    lines.append("    let mut acc: i64 = 42;\n")
    stride = max(1, fns_per_crate // 8)
    for i in range(0, fns_per_crate, stride):
        lines.append(f"    acc = acc.wrapping_add(app_fn_{i}(acc));\n")
    for dep in deps:
        lines.append(f"    acc = acc.wrapping_add({dep}::entry_{dep}(acc));\n")
    lines.append('    println!("{}", acc);\n')
    lines.append("}\n")
    return "".join(lines)


def create_workspace(ws_dir: Path, num_crates: int, fns_per_crate: int) -> list[tuple[str, list[str], bool]]:
    specs = build_dag(num_crates)
    crates_dir = ws_dir / "crates"
    crates_dir.mkdir(parents=True, exist_ok=True)
    members = [f'"crates/{name}"' for name, _, _ in specs]

    # Root Cargo.toml
    (ws_dir / "Cargo.toml").write_text(
        "[workspace]\n"
        f"members = [{', '.join(members)}]\n"
        'resolver = "2"\n'
    )

    for idx, (name, deps, is_bin) in enumerate(specs):
        cdir = crates_dir / name
        src_dir = cdir / "src"
        src_dir.mkdir(parents=True, exist_ok=True)
        if is_bin:
            (src_dir / "main.rs").write_text(gen_bin_source(deps, fns_per_crate))
        else:
            (src_dir / "lib.rs").write_text(gen_lib_source(name, deps, fns_per_crate, idx + 1))

        dep_lines_cargo = "".join(f'{d} = {{ path = "../{d}" }}\n' for d in deps)
        (cdir / "Cargo.toml").write_text(
            "[package]\n"
            f'name = "{name}"\n'
            'version = "0.1.0"\n'
            'edition = "2021"\n\n'
            "[dependencies]\n"
            + dep_lines_cargo
        )

        dep_lines_cfpkg = "".join(f'{d} = {{ path = "../{d}" }}\n' for d in deps)
        kind_line = '' if is_bin else 'kind = "lib"\n'
        (cdir / "cfpkg.toml").write_text(
            "[package]\n"
            f'name = "{name}"\n'
            'version = "0.1.0"\n'
            'language = "rust"\n'
            + kind_line + "\n"
            "[dependencies]\n"
            + dep_lines_cfpkg
        )
    return specs


def run_timed(cmd: list[str], cwd: Path, env: dict[str, str]) -> tuple[float, subprocess.CompletedProcess]:
    t0 = time.perf_counter()
    res = subprocess.run(cmd, cwd=str(cwd), env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    dt = (time.perf_counter() - t0) * 1000.0
    return dt, res


def parse_timing_lines(stderr: str) -> dict[str, float]:
    phases: dict[str, float] = {}
    for line in stderr.splitlines():
        m = re.search(r"cfabric: timing phase=(\S+) ms=([0-9.]+)", line)
        if m:
            phases[m.group(1)] = phases.get(m.group(1), 0.0) + float(m.group(2))
        m2 = re.search(
            r"\[phase\] lex ([0-9.]+) synth ([0-9.]+) opt ([0-9.]+) pnr ([0-9.]+) emit ([0-9.]+) ms",
            line,
        )
        if m2:
            phases["opt"] = phases.get("opt", 0.0) + float(m2.group(3))
            phases["pnr"] = phases.get("pnr", 0.0) + float(m2.group(4))
            phases["emit"] = phases.get("emit", 0.0) + float(m2.group(5))
    return phases


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--crates", type=int, default=20)
    ap.add_argument("--fns-per-crate", type=int, default=250)
    ap.add_argument("--jobs", type=int, default=0, help="0 = tool default")
    ap.add_argument("--profile", choices=["dev", "release"], default="dev")
    ap.add_argument("--cfabric", default=str(DEFAULT_CFABRIC))
    ap.add_argument("--cfpkg", default=str(DEFAULT_CFPKG))
    ap.add_argument("--phases", action="store_true", help="also time single root crate phases")
    ap.add_argument("--skip-cargo", action="store_true")
    args = ap.parse_args()

    cfabric = str(Path(args.cfabric).resolve())
    cfpkg = str(Path(args.cfpkg).resolve())
    cargo = shutil.which("cargo")
    if not cargo:
        cand = Path.home() / ".cargo" / "bin" / "cargo"
        if cand.is_file():
            cargo = str(cand)

    with tempfile.TemporaryDirectory(prefix="cf-rust-ws-bench-") as tmp:
        ws = Path(tmp)
        specs = create_workspace(ws, args.crates, args.fns_per_crate)
        app_dir = ws / "crates" / "app"
        total_fns = args.crates * args.fns_per_crate
        print(f"Workspace: {args.crates} crates, ~{total_fns} functions (+ structs/enums/traits/generics/macros), profile={args.profile}")

        # 1. Cold cfpkg build --no-cache
        cf_env = dict(os.environ)
        cf_env["CFABRIC"] = cfabric
        cf_env["CFPKG_NO_CACHE"] = "1"
        if args.jobs > 0:
            cf_env["CFPKG_JOBS"] = str(args.jobs)
        cf_cmd = [cfpkg, "build", "--no-cache"]
        if args.profile == "release":
            cf_cmd.append("--release")
        if args.jobs > 0:
            cf_cmd += ["-j", str(args.jobs)]
        cf_ms, cf_res = run_timed(cf_cmd, app_dir, cf_env)
        if cf_res.returncode != 0:
            print(f"cfpkg build FAILED ({cf_res.returncode}):\n{cf_res.stderr[:2000]}", file=sys.stderr)
            return 1

        cf_bin = app_dir / "target" / "host" / args.profile / "bin" / "app"
        if not cf_bin.is_file():
            # fallback search
            found = list((app_dir / "target").rglob("app"))
            cf_bin = next((p for p in found if p.is_file() and os.access(p, os.X_OK)), cf_bin)
        cf_run = subprocess.run([str(cf_bin)], capture_output=True, text=True, check=True)
        cf_out = cf_run.stdout.strip()

        print(f"  cfpkg cold build : {cf_ms:8.1f} ms  (output={cf_out})")

        # Optional per-phase breakdown on root crate `app` using its generated graph
        if args.phases:
            graph_candidates = list((app_dir / "target").rglob("app.graph"))
            if graph_candidates:
                graph_path = graph_candidates[0]
                obj_out = ws / "app_phase_test.o"
                ph_env = dict(os.environ)
                ph_env["CF_LINK_TRACE"] = "1"
                ph_cmd = [
                    cfabric, "--timing", "--grow-buffers",
                    "--crate-graph", str(graph_path),
                    "-c", "-o", str(obj_out),
                    str(app_dir / "src" / "main.rs"),
                ]
                ph_ms, ph_res = run_timed(ph_cmd, app_dir, ph_env)
                phases = parse_timing_lines(ph_res.stderr)
                parts = ", ".join(f"{k}={v:.1f}ms" for k, v in phases.items())
                print(f"  root crate phases: {ph_ms:8.1f} ms  ({parts})")

        # 2. Cold cargo build
        if not args.skip_cargo and cargo:
            cargo_env = dict(os.environ)
            cargo_env["CARGO_TARGET_DIR"] = str(ws / "cargo-target")
            cargo_cmd = [cargo, "build", "-p", "app"]
            if args.profile == "release":
                cargo_cmd.append("--release")
            if args.jobs > 0:
                cargo_cmd += ["-j", str(args.jobs)]
            cg_ms, cg_res = run_timed(cargo_cmd, ws, cargo_env)
            if cg_res.returncode != 0:
                print(f"cargo build FAILED ({cg_res.returncode}):\n{cg_res.stderr[:2000]}", file=sys.stderr)
                return 1
            sub = "release" if args.profile == "release" else "debug"
            cg_bin = ws / "cargo-target" / sub / "app"
            cg_run = subprocess.run([str(cg_bin)], capture_output=True, text=True, check=True)
            cg_out = cg_run.stdout.strip()
            print(f"  cargo cold build : {cg_ms:8.1f} ms  (output={cg_out})")
            if cf_out != cg_out:
                print(f"MISMATCH: cfpkg={cf_out!r} vs cargo={cg_out!r}", file=sys.stderr)
                return 1
            print(f"  ratio (cf/cargo) : {cf_ms / cg_ms:8.2f}x")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
