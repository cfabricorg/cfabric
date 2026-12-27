"""Probe one Swift target by retrying after individual declaration failures.

The first diagnostic is from the complete target. Subsequent diagnostics
are exploratory: an omitted declaration may have been referenced elsewhere.
The sandbox is discarded even when a reduced compilation succeeds.
"""
import argparse
from collections import Counter, defaultdict
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
COMPILER = HERE.parents[2] / "cfabric"


def build_indexer(tmp):
    swiftc = Path(subprocess.check_output(["xcrun", "--find", "swiftc"], text=True).strip())
    host = swiftc.parent.parent / "lib/swift/host"
    tool = tmp / "index"
    subprocess.run(["xcrun", "swiftc", "-module-cache-path", tmp / "cache", "-I", host, "-L", host,
                    "-Xlinker", "-rpath", "-Xlinker", host, HERE / "index_declarations.swift",
                    "-o", tool], check=True, timeout=120)
    return tool


def index_sources(tool, files, root):
    output = subprocess.check_output([tool, *files], cwd=root, text=True, timeout=120)
    ranges = defaultdict(list)
    for row in output.splitlines():
        for span in json.loads(row):
            for line in range(span["first"], span["last"] + 1):
                ranges[span["path"], line].append(span)
    return ranges


def diagnose(compiler, files, root, imports):
    result = subprocess.run([compiler, "-I", imports, "-c", "-o", root / "probe.o", *files],
                            cwd=root, env={**os.environ, "CFABRIC_SWIFT_TRACE_PHASES": "1"},
                            text=True, capture_output=True, timeout=60)
    if result.returncode == 0:
        return None
    if result.returncode < 0:
        raise RuntimeError(f"compiler exited with signal {-result.returncode}")
    phase = "unknown"
    for row in result.stderr.splitlines():
        if row.startswith("swift-phase: "):
            phase = row.split(": ", 1)[1]
        match = re.fullmatch(r"cfabric: (.+?):(\d+)(?::\d+)?: swift: (.*)", row)
        if match:
            name, number, message = match.groups()
            return dict(path=name, line=int(number), phase=phase, message=message)
    raise RuntimeError("unmapped compiler failure: " + result.stderr[-1000:])


def inventory(compiler, tool, imports, files, root, limit):
    for path in files:
        dest = root / path
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes((imports / path).read_bytes())
    ranges = index_sources(tool, files, root)
    records = []
    removed = set()
    stop = "limit"
    while len(records) < limit:
        try:
            error = diagnose(compiler, files, root, imports)
        except (RuntimeError, subprocess.TimeoutExpired) as exc:
            if not records:
                raise
            stop = str(exc)
            break
        if not error:
            stop = "reduced target compiled" if records else "target compiled"
            break
        name, number = error["path"], error["line"]
        candidates = ranges[name, number]
        if Path(name) in files:
            lines = (imports / name).read_bytes().split(b"\n")
            if 1 <= number <= len(lines):
                error["source"] = lines[number-1].decode().strip()
        records.append(error)
        if len(candidates) != 1:
            stop = "ambiguous declaration" if candidates else "outside indexed declarations"
            break
        span = candidates[0]
        start, end = span["start"], span["end"]
        if error["message"] == "async or throwing initializers are unsupported" and "effects" in span:
            # Keep the initializer for field validation and constructor resolution.
            start, end = span["effects"]
            span = dict(span, start=start, end=end, kind="initializerEffects")
        if (name, start) in removed:
            stop = "repeated diagnostic"
            break
        removed.add((name, start))
        error["omitted"] = span
        path = root / name
        data = path.read_bytes()
        # Byte offsets remain valid after non-ASCII text and multiline literals.
        path.write_bytes(data[:start] + re.sub(rb"[^\r\n]", b" ", data[start:end]) + data[end:])
    return dict(files=len(files), stop=stop, diagnostics=records)


def summarize(report):
    rows = report["diagnostics"]
    print(f'{report["files"]} input files, {len(rows)} diagnostics in {len({r["path"] for r in rows})} files')
    print("Stopped:", report["stop"])
    if not rows:
        return
    first = rows[0]
    print(f'Original: {first["path"]}:{first["line"]} {first["message"]}')
    print("Later errors may be caused by omitted declarations.")
    groups = Counter()
    examples = {}
    for row in rows:
        message = re.sub(r"^actor '[^']+' method ", "actor method ", row["message"])
        key = row["phase"], message
        groups[key] += 1
        examples.setdefault(key, row)
    for (phase, message), count in groups.most_common():
        row = examples[phase, message]
        print(f'{count:4} [{phase}] {message} ({row["path"]}:{row["line"]})')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path)
    parser.add_argument("--target", default="MaiCore")
    parser.add_argument("--compiler", type=Path, default=COMPILER)
    parser.add_argument("--limit", type=int, default=500)
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    imports = args.checkout.resolve() / "MaiCore/Sources"
    if args.limit < 1 or Path(args.target).name != args.target or args.target in ("", ".."):
        parser.error("expected a positive limit and a single target name")
    files = sorted(path.relative_to(imports) for path in (imports / args.target).rglob("*.swift"))
    if not files:
        parser.error("no Swift inputs")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        report = inventory(args.compiler.resolve(), build_indexer(root), imports, files, root, args.limit)
    if args.json:
        args.json.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n")
    summarize(report)


if __name__ == "__main__":
    main()
