#!/usr/bin/env python3
"""Frontend diagnosis/regression loop shared by every cfabric frontend.

The tool wraps cfabric's shared stage/filter/diagnostic contract and does not
contain language-specific compiler logic. Rust/cfpkg crate graphs get a focused
single-crate command; C/C++/Swift/C# and future frontends use the same staged
cfabric invocation through their own source files.

Typical use:
  tools/frontend_loop.py diagnose --project-dir proj --stage check
  tools/frontend_loop.py repro --project-dir proj --unit regex_automata --mode compile
  tools/frontend_loop.py compile --project-dir proj --unit regex_automata
  tools/frontend_loop.py fixture run tests/frontends/fixtures/**/*.toml
  tools/frontend_loop.py reduce failing.rs --signature "unsupported method"
"""
from __future__ import annotations

import argparse
import datetime as _dt
import json
import math
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def eprint(*args, **kwargs):
    print(*args, file=sys.stderr, **kwargs)


def find_cfabric(explicit: str | None) -> Path:
    candidates = []
    if explicit:
        candidates.append(Path(explicit))
    if os.environ.get("CFABRIC"):
        candidates.append(Path(os.environ["CFABRIC"]))
    candidates.append(ROOT / "cfabric")
    found = shutil.which("cfabric")
    if found:
        candidates.append(Path(found))
    for cand in candidates:
        if cand.is_file():
            return cand.resolve()
    raise SystemExit("frontend_loop: cannot find cfabric (use --cfabric or CFABRIC)")


def read_crate_graph(path: Path) -> dict[str, str]:
    crates: dict[str, str] = {}
    if not path.is_file():
        return crates
    for line in path.read_text(errors="replace").splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[0] == "crate":
            crates[parts[1]] = parts[2].strip()
    return crates


def default_graph(project_dir: Path, explicit: str | None) -> Path | None:
    if explicit:
        p = Path(explicit)
        if not p.is_absolute():
            p = project_dir / p
        return p
    for rel in ("target/cfg/rust-crates.txt", "cfg/rust-crates.txt"):
        p = project_dir / rel
        if p.is_file():
            return p
    return None


def manifest_default_source(project_dir: Path) -> Path | None:
    for name in ("cfpkg.toml", "cfabric.toml"):
        p = project_dir / name
        if not p.is_file():
            continue
        try:
            data = tomllib.loads(p.read_text())
        except Exception:
            continue
        bins = data.get("bin")
        if isinstance(bins, list) and bins:
            for entry in bins:
                if isinstance(entry, dict) and entry.get("path"):
                    return (project_dir / entry["path"]).resolve()
        pkg = data.get("package", {})
        if isinstance(pkg, dict):
            if pkg.get("language", "rust") == "rust":
                for rel in ("src/main.rs", "src/lib.rs"):
                    cand = project_dir / rel
                    if cand.is_file():
                        return cand.resolve()
        return project_dir / "src/main.rs"
    return None


def resolve_source(args, project_dir: Path, graph: Path | None) -> Path:
    if getattr(args, "source", None):
        p = Path(args.source)
        if not p.is_absolute():
            p = project_dir / p
        return p.resolve()
    crates = read_crate_graph(graph) if graph else {}
    unit = getattr(args, "unit", None)
    if unit:
        if unit in crates:
            return Path(crates[unit]).resolve()
        # accept a unique suffix / crate label match
        matches = [v for k, v in crates.items() if k.endswith(unit) or unit in k]
        if len(matches) == 1:
            return Path(matches[0]).resolve()
        raise SystemExit(f"frontend_loop: unit '{unit}' not found in crate graph {graph}")
    src = manifest_default_source(project_dir)
    if src:
        return src
    raise SystemExit("frontend_loop: no source file; pass SOURCE or --unit/--project-dir")


def add_common_options(p: argparse.ArgumentParser, *, stage_default: str | None = None,
                       recover_default: bool = False) -> None:
    p.add_argument("--cfabric", help="path to cfabric executable")
    p.add_argument("--project-dir", default=".", help="project/workspace directory")
    p.add_argument("--lang", help="frontend language id passed to --lang")
    p.add_argument("--crate-graph", help="Rust crate graph (default target/cfg/rust-crates.txt)")
    p.add_argument("--stage", default=stage_default,
                   help="stage for check/lower runs (parse|resolve|check|lower|codegen|emit)")
    p.add_argument("--filter-file", help="shared --filter-file value")
    p.add_argument("--unit", help="select a Rust crate/unit from the crate graph as SOURCE")
    p.add_argument("--filter-unit", help="shared --filter-unit value")
    p.add_argument("--filter-symbol", help="shared --filter-symbol value")
    p.add_argument("--recover-check", action=argparse.BooleanOptionalAction,
                   default=recover_default, help="batch recoverable checker errors")
    p.add_argument("--max-errors", type=int, help="recovery diagnostic budget")
    p.add_argument("--trace-resolution", action="store_true",
                   help="enable shared resolution tracing")
    p.add_argument("--artifacts-dir", help="directory for command/log/diagnostic artifacts")
    p.add_argument("--no-context", action="store_true",
                   help="omit source excerpts from diagnostic summaries")
    p.add_argument("source", nargs="?", help="source file (or use --unit/--project-dir)")


def append_common_flags(argv: list[str], args, *, jsonl: bool = True) -> list[str]:
    if getattr(args, "lang", None):
        argv.append(f"--lang={args.lang}")
    if getattr(args, "stage", None):
        argv.append(f"--stop-after={args.stage}")
    if getattr(args, "recover_check", False):
        argv.append("--recover-check")
    if getattr(args, "max_errors", None) is not None:
        argv += ["--max-errors", str(args.max_errors)]
    for opt, attr in (("--filter-file", "filter_file"),
                      ("--filter-unit", "filter_unit"),
                      ("--filter-symbol", "filter_symbol")):
        val = getattr(args, attr, None)
        if val:
            argv += [opt, val]
    if getattr(args, "trace_resolution", False):
        argv.append("--trace-resolution")
    if jsonl:
        argv.append("--diag-format=jsonl")
    return argv


def graph_for(args, project_dir: Path, source: Path) -> Path | None:
    is_rust = getattr(args, "lang", None) == "rust" or source.suffix == ".rs"
    return default_graph(project_dir, getattr(args, "crate_graph", None)) if is_rust else None


def build_command(args, project_dir: Path, source: Path, *, mode: str,
                  output: Path | None = None, jsonl: bool = True,
                  extra_args: list[str] | None = None) -> list[str]:
    cfabric = str(find_cfabric(getattr(args, "cfabric", None)))
    argv = [cfabric]
    append_common_flags(argv, args, jsonl=jsonl)
    graph = graph_for(args, project_dir, source)
    if graph and graph.is_file():
        argv += ["--crate-graph", str(graph)]
    if getattr(args, "trace_resolution", False) and "--trace-resolution" not in argv:
        argv.append("--trace-resolution")
    if extra_args:
        argv += extra_args
    if mode in ("compile", "link"):
        if output is None:
            raise ValueError("compile command requires an output path")
        if mode == "compile":
            argv.append("-c")
        argv += ["-o", str(output)]
    argv.append(str(source))
    return argv


def run_command(argv: list[str], *, env: dict | None = None, timeout: float | None = None,
                trace_commands: bool = False, cwd: Path | None = None):
    run_env = os.environ.copy()
    if env:
        run_env.update(env)
    if trace_commands:
        run_env["CFPKG_TRACE_COMMANDS"] = "1"
    try:
        proc = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              text=True, errors="replace", env=run_env,
                              cwd=str(cwd) if cwd else None, timeout=timeout)
        return proc.returncode, proc.stdout, proc.stderr
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode(errors="replace") if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err = exc.stderr.decode(errors="replace") if isinstance(exc.stderr, bytes) else (exc.stderr or "")
        return 124, out, err + "\nfrontend_loop: command timed out\n"


def parse_jsonl(*texts: str) -> list[dict]:
    records = []
    for text in texts:
        for line in text.splitlines():
            line = line.strip()
            if not line.startswith("{"):
                continue
            try:
                obj = json.loads(line)
            except json.JSONDecodeError:
                continue
            if isinstance(obj, dict) and obj.get("severity") in ("error", "warning", "note"):
                records.append(obj)
    return records


def source_excerpt(path: str | None, line: int | None, radius: int = 2) -> str:
    if not path or not line or line <= 0:
        return ""
    try:
        lines = Path(path).read_text(errors="replace").splitlines()
    except OSError:
        return ""
    start = max(1, line - radius)
    end = min(len(lines), line + radius)
    out = []
    for no in range(start, end + 1):
        mark = ">" if no == line else " "
        out.append(f"  {mark} {no:5d} | {lines[no - 1]}")
    return "\n".join(out)


def normalize_message(msg: str) -> str:
    return re.sub(r"\s+", " ", msg or "").strip()


def summarize_diagnostics(diags: list[dict], *, command: list[str], output: str,
                          context: bool = True, max_groups: int = 40) -> None:
    print("command:", shlex.join(command))
    if not diags:
        tail = [ln for ln in output.splitlines() if ln.strip()][-12:]
        if tail:
            print("no JSONL diagnostics; last output:")
            for ln in tail:
                print("  " + ln)
        else:
            print("no diagnostics emitted")
        return
    groups: dict[tuple, list[dict]] = {}
    for rec in diags:
        key = (
            rec.get("language"),
            rec.get("phase"),
            rec.get("unit"),
            rec.get("symbol"),
            rec.get("path"),
            normalize_message(rec.get("message", "")),
        )
        groups.setdefault(key, []).append(rec)
    print(f"unique diagnostics: {len(groups)} (total records: {len(diags)})")
    for gi, (key, recs) in enumerate(groups.items()):
        if gi >= max_groups:
            print(f"... {len(groups) - max_groups} more unique diagnostics omitted")
            break
        lang, phase, unit, symbol, path, msg = key
        first = recs[0]
        where = path or "<unknown>"
        if first.get("line"):
            where += f":{first.get('line')}"
            if first.get("column"):
                where += f":{first.get('column')}"
        print()
        print(f"[{lang or '?'}/{phase or '?'}] {msg}")
        print(f"  at {where}")
        meta = []
        if unit:
            meta.append(f"unit={unit}")
        if symbol:
            meta.append(f"symbol={symbol}")
        if len(recs) > 1:
            meta.append(f"occurrences={len(recs)}")
        if first.get("note"):
            meta.append(f"note={first['note']}")
        if meta:
            print("  " + " ".join(meta))
        if context and first.get("path") and first.get("line"):
            excerpt = source_excerpt(first["path"], first.get("line"))
            if excerpt:
                print(excerpt)


def make_artifact_dir(base: str | None, project_dir: Path, label: str) -> Path:
    if base:
        root = Path(base)
        if not root.is_absolute():
            root = project_dir / root
        root.mkdir(parents=True, exist_ok=True)
        return root
    stamp = _dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    root = project_dir / "target" / "frontend-loop" / f"{stamp}-{label}"
    root.mkdir(parents=True, exist_ok=True)
    return root


def write_artifacts(art_dir: Path, label: str, command: list[str] | None,
                    stdout: str, stderr: str, diags: list[dict]) -> None:
    art_dir.mkdir(parents=True, exist_ok=True)
    if command is not None:
        (art_dir / "command.txt").write_text(shlex.join(command) + "\n")
    combined = stdout + ("\n" if stdout and stderr else "") + stderr
    (art_dir / "output.log").write_text(combined)
    if diags:
        (art_dir / "diagnostics.jsonl").write_text(
            "".join(json.dumps(d, sort_keys=True) + "\n" for d in diags))


def cmd_diagnose(args) -> int:
    project_dir = Path(args.project_dir).resolve()
    graph = default_graph(project_dir, args.crate_graph)
    source = resolve_source(args, project_dir, graph)
    if not args.stage:
        args.stage = "check"
    command = build_command(args, project_dir, source, mode="check",
                            jsonl=True)
    art_dir = make_artifact_dir(args.artifacts_dir, project_dir, "diagnose")
    rc, out, err = run_command(command, cwd=project_dir)
    diags = parse_jsonl(out, err)
    write_artifacts(art_dir, "diagnose", command, out, err, diags)
    summarize_diagnostics(diags, command=command, output=out + err,
                          context=not args.no_context)
    print(f"artifacts: {art_dir}")
    return 0 if rc == 0 else (rc if rc > 0 else 1)


def cmd_repro(args) -> int:
    project_dir = Path(args.project_dir).resolve()
    graph = default_graph(project_dir, args.crate_graph)
    source = resolve_source(args, project_dir, graph)
    mode = args.mode
    if mode == "check" and not args.stage:
        args.stage = "check"
    elif mode == "lower" and not args.stage:
        args.stage = "lower"
    elif mode == "compile":
        args.stage = None
    out_path = None
    if mode == "compile":
        if args.output:
            out_path = Path(args.output)
            if not out_path.is_absolute():
                out_path = project_dir / out_path
        else:
            out_path = project_dir / "target" / "frontend-loop" / f"{source.stem}.o"
        out_path.parent.mkdir(parents=True, exist_ok=True)
    command = build_command(args, project_dir, source, mode=mode,
                            output=out_path, jsonl=True)
    print(shlex.join(command))
    if args.run:
        rc, out, err = run_command(command, trace_commands=True, cwd=project_dir)
        if out:
            sys.stdout.write(out)
        if err:
            sys.stderr.write(err)
        return rc
    return 0


def cmd_compile(args) -> int:
    project_dir = Path(args.project_dir).resolve()
    graph = default_graph(project_dir, args.crate_graph)
    source = resolve_source(args, project_dir, graph)
    args.stage = None
    out_path = Path(args.output) if args.output else (
        project_dir / "target" / "frontend-loop" / f"{source.stem}.o")
    if not out_path.is_absolute():
        out_path = project_dir / out_path
    out_path.parent.mkdir(parents=True, exist_ok=True)
    command = build_command(args, project_dir, source, mode="compile",
                            output=out_path, jsonl=True)
    art_dir = make_artifact_dir(args.artifacts_dir, project_dir, "compile")
    rc, out, err = run_command(command, trace_commands=True, cwd=project_dir)
    diags = parse_jsonl(out, err)
    write_artifacts(art_dir, "compile", command, out, err, diags)
    (art_dir / "compile-command.txt").write_text(shlex.join(command) + "\n")
    summarize_diagnostics(diags, command=command, output=out + err,
                          context=not args.no_context)
    print(f"object: {out_path}")
    print(f"artifacts: {art_dir}")
    return 0 if rc == 0 else (rc if rc > 0 else 1)


def fixture_check_expectations(fx: dict, *, build_rc: int, run_rc: int | None,
                               stdout: str, stderr: str, diags: list[dict]) -> list[str]:
    failures = []
    expect = fx.get("expect", {}) or {}
    if "expect_exit" in fx:
        actual = run_rc if run_rc is not None else build_rc
        if actual != fx["expect_exit"]:
            failures.append(f"exit {actual} != expected {fx['expect_exit']}")
    if run_rc is not None and "expect_build_exit" in fx and build_rc != fx["expect_build_exit"]:
        failures.append(f"build exit {build_rc} != expected {fx['expect_build_exit']}")
    combined = stdout + ("\n" if stdout and stderr else "") + stderr
    contains = expect.get("contains", fx.get("contains", []))
    if isinstance(contains, str):
        contains = [contains]
    for needle in contains:
        if needle not in combined:
            failures.append(f"output missing {needle!r}")
    not_contains = expect.get("not_contains", fx.get("not_contains", []))
    if isinstance(not_contains, str):
        not_contains = [not_contains]
    for needle in not_contains:
        if needle in combined:
            failures.append(f"output unexpectedly contains {needle!r}")
    out_contains = expect.get("stdout_contains", fx.get("stdout_contains", []))
    if isinstance(out_contains, str):
        out_contains = [out_contains]
    for needle in out_contains:
        if needle not in stdout:
            failures.append(f"stdout missing {needle!r}")
    jsonl_contains = expect.get("jsonl_contains", fx.get("jsonl_contains", []))
    if isinstance(jsonl_contains, dict):
        jsonl_contains = [jsonl_contains]
    for want in jsonl_contains:
        def record_matches(rec: dict) -> bool:
            for k, v in want.items():
                if k.endswith("_contains"):
                    field = k[:-len("_contains")]
                    if str(v) not in str(rec.get(field, "")):
                        return False
                elif rec.get(k) != v:
                    return False
            return True
        if not any(record_matches(rec) for rec in diags):
            failures.append(f"no JSONL diagnostic matching {want!r}")
    return failures


def run_fixture(path: Path) -> tuple[bool, str]:
    fx = tomllib.loads(path.read_text())
    base = path.parent
    name = fx.get("name", path.stem)
    source_rel = fx.get("source")
    if not source_rel:
        raise ValueError(f"{path}: fixture missing 'source'")
    source = (base / source_rel).resolve()
    if not source.is_file():
        raise ValueError(f"{path}: source not found: {source}")
    language = fx.get("language") or fx.get("lang")
    mode = fx.get("mode", "check")
    stage = fx.get("stage", "check" if mode == "check" else "lower")
    args = argparse.Namespace(
        cfabric=fx.get("cfabric"),
        project_dir=str(base),
        lang=language,
        crate_graph=fx.get("crate_graph"),
        stage=stage if mode in ("check", "lower") else None,
        unit=None,
        filter_file=None,
        filter_unit=None,
        filter_symbol=None,
        recover_check=bool(fx.get("recover_check", False)),
        max_errors=fx.get("max_errors"),
        trace_resolution=bool(fx.get("trace_resolution", False)),
    )
    extra = list(fx.get("args", []))
    jsonl = bool(fx.get("jsonl", False)) or bool((fx.get("expect") or {}).get("jsonl_contains"))
    if mode == "run":
        tmp = Path(tempfile.mkdtemp(prefix="frontend-loop-fixture-"))
        bin_path = tmp / (name + (".exe" if os.name == "nt" else ""))
        command = build_command(args, base, source, mode="link", output=bin_path,
                                jsonl=jsonl, extra_args=extra)
        build_rc, build_out, build_err = run_command(command, trace_commands=True, cwd=base)
        run_rc, run_out, run_err = None, "", ""
        if build_rc == 0 and bin_path.exists():
            if os.name != "nt" and not os.access(bin_path, os.X_OK):
                bin_path.chmod(bin_path.stat().st_mode | 0o111)
            run_rc, run_out, run_err = run_command([str(bin_path)] + list(fx.get("run_args", [])),
                                                   timeout=fx.get("timeout"))
        elif build_rc == 0:
            run_rc = 127
            run_err = f"fixture build produced no binary at {bin_path}\n"
        diags = parse_jsonl(build_out, build_err)
        failures = fixture_check_expectations(fx, build_rc=build_rc, run_rc=run_rc,
                                              stdout=run_out, stderr=build_err + run_err,
                                              diags=diags)
        shutil.rmtree(tmp, ignore_errors=True)
        if failures:
            return False, "; ".join(failures) + f"\ncommand: {shlex.join(command)}"
        return True, ""
    command = build_command(args, base, source, mode=mode, jsonl=jsonl, extra_args=extra)
    rc, out, err = run_command(command, trace_commands=True, cwd=base,
                               timeout=fx.get("timeout"))
    diags = parse_jsonl(out, err)
    failures = fixture_check_expectations(fx, build_rc=rc, run_rc=None,
                                          stdout=out, stderr=err, diags=diags)
    if failures:
        return False, "; ".join(failures) + f"\ncommand: {shlex.join(command)}\n{err}"
    return True, ""


def cmd_fixture(args) -> int:
    files = []
    for pat in args.files:
        p = Path(pat)
        if p.is_dir():
            files.extend(sorted(p.rglob("*.toml")))
        elif any(ch in pat for ch in "*?["):
            files.extend(sorted(Path().glob(pat)))
        else:
            files.append(p)
    if not files:
        eprint("frontend_loop: no fixture files found")
        return 2
    passed = failed = 0
    for path in files:
        try:
            ok, detail = run_fixture(path.resolve())
        except Exception as exc:
            ok, detail = False, str(exc)
        if ok:
            passed += 1
            print(f"ok   {path}")
        else:
            failed += 1
            print(f"FAIL {path}: {detail}")
    print(f"frontend fixtures: {passed} passed, {failed} failed")
    return 1 if failed else 0


def cmd_reduce(args) -> int:
    project_dir = Path(args.project_dir).resolve()
    graph = default_graph(project_dir, args.crate_graph)
    source = resolve_source(args, project_dir, graph)
    if not source.is_file():
        eprint(f"frontend_loop: source not found: {source}")
        return 2
    if args.signature is None:
        eprint("frontend_loop: reduce requires --signature")
        return 2
    tmp_dir = Path(tempfile.mkdtemp(prefix="frontend-loop-reduce-"))
    candidate_path = source.parent / (source.stem + ".frontend_loop_reduced" + source.suffix)
    output_obj = tmp_dir / "candidate.o"
    mode = args.mode
    if mode == "check":
        args.stage = args.stage or "check"
    elif mode == "lower":
        args.stage = args.stage or "lower"
    else:
        args.stage = None
    deadline = time.monotonic() + max(1.0, args.time_budget)
    original = source.read_text(errors="replace").splitlines(keepends=True)
    tests = 0
    last_ok = {"signature": False}

    def candidate_fails(lines: list[str]) -> bool:
        nonlocal tests
        if time.monotonic() >= deadline:
            return False
        tests += 1
        candidate_path.write_text("".join(lines))
        cmd = build_command(args, project_dir, candidate_path, mode=mode,
                            output=output_obj if mode == "compile" else None,
                            jsonl=True)
        remaining = max(0.1, min(30.0, deadline - time.monotonic()))
        rc, out, err = run_command(cmd, timeout=remaining, cwd=project_dir)
        combined = out + "\n" + err
        if rc == 0:
            return False
        if args.signature and args.signature not in combined:
            return False
        last_ok["signature"] = True
        return True

    try:
        if not candidate_fails(original):
            eprint("frontend_loop: baseline does not match failure/signature; nothing reduced")
            return 1
        lines = original[:]
        n = 2
        while len(lines) >= 2 and time.monotonic() < deadline:
            chunk = max(1, math.ceil(len(lines) / n))
            reduced = False
            for start in range(0, len(lines), chunk):
                if time.monotonic() >= deadline:
                    break
                cand = lines[:start] + lines[start + chunk:]
                if not cand:
                    continue
                if candidate_fails(cand):
                    lines = cand
                    n = max(2, n - 1)
                    reduced = True
                    break
            if not reduced:
                if n >= len(lines):
                    break
                n = min(len(lines), n * 2)
        out_path = Path(args.output) if args.output else (
            source.parent / (source.stem + ".reduced" + source.suffix))
        if not out_path.is_absolute():
            out_path = project_dir / out_path
        out_path.write_text("".join(lines))
        final_cmd = build_command(args, project_dir, out_path, mode=mode,
                                  output=tempfile.NamedTemporaryFile(delete=False, suffix=".o").name
                                  if mode == "compile" else None,
                                  jsonl=True)
        print(f"reduced {len(original)} lines -> {len(lines)} lines ({tests} runs)")
        print(f"saved: {out_path}")
        print("repro:", shlex.join(final_cmd))
        return 0
    finally:
        try:
            candidate_path.unlink()
        except OSError:
            pass
        shutil.rmtree(tmp_dir, ignore_errors=True)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Shared staged diagnosis, reproducibility, fixture and reduction loop for cfabric frontends")
    sub = parser.add_subparsers(dest="command", required=True)

    p = sub.add_parser("diagnose", help="run a staged check and summarize unique diagnostics")
    add_common_options(p, stage_default="check", recover_default=True)
    p.set_defaults(func=cmd_diagnose)

    p = sub.add_parser("repro", help="print or run the exact focused cfabric command")
    add_common_options(p)
    p.add_argument("--mode", choices=("check", "lower", "compile"), default="compile")
    p.add_argument("--output", help="object path for compile mode")
    p.add_argument("--run", action="store_true", help="execute the command instead of only printing")
    p.set_defaults(func=cmd_repro)

    p = sub.add_parser("compile", help="compile one focused source/unit and collect artifacts")
    add_common_options(p)
    p.add_argument("--output", help="object path (default target/frontend-loop/<stem>.o)")
    p.set_defaults(func=cmd_compile)

    p = sub.add_parser("fixture", help="run frontend regression fixtures")
    fsub = p.add_subparsers(dest="fixture_command", required=True)
    fr = fsub.add_parser("run", help="run .toml fixture files or directories")
    fr.add_argument("files", nargs="+", help="fixture file, directory, or glob")
    fr.set_defaults(func=cmd_fixture)

    p = sub.add_parser("reduce", help="line-based delta reduction preserving one diagnostic signature")
    add_common_options(p)
    p.add_argument("--mode", choices=("check", "lower", "compile"), default="check")
    p.add_argument("--signature", required=True,
                   help="substring that must remain in failing output (e.g. diagnostic message)")
    p.add_argument("--output", help="path for the reduced source file")
    p.add_argument("--time-budget", type=float, default=30.0,
                   help="maximum seconds to spend reducing")
    p.set_defaults(func=cmd_reduce)
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return int(args.func(args) or 0)
    except KeyboardInterrupt:
        eprint("frontend_loop: interrupted")
        return 130


if __name__ == "__main__":
    sys.exit(main())
