"""Measure the native CFPerl grep example and render per-machine results."""
import argparse
import datetime
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess
import tarfile
import tempfile
import time

from benchmark_cfperl_grep import ENV, ROOT, SCRIPT

RESULTS = ROOT / "bench/cfperl-results"
README = ROOT / "README.md"
BEGIN = "<!-- CFPERL-BENCH:BEGIN -->"
END = "<!-- CFPERL-BENCH:END -->"
REV = "a6c249ca71086b7bc48c73361f04ba27d675f769"
SHA = "9e5a2d24f0c551c58ee89a6a6605b80851fbe1afaf7b8b1b286735108b1bd2ef"
PATTERNS = [
    "return", "^static ", "^static (inline )?[a-z_]+", "^(static|extern) ",
    "(return|break|continue)[ ;]", "(static|extern) [a-z]+",
    "(return|continue)[ ;]", "(TODO|FIXME)[: ]", "[a-z]+->[a-z]+",
    "^[A-Za-z_]", "[a-z]$", "[;{}]$", "^.$", r"\);$",
    "(if|in)", "(if|in|is|it)", "(==|!=|<=|>=)",
    "[0-9][0-9]", "[A-Z][a-z]+", "[a-z][a-z]$", "[a-z][a-z][0-9][0-9]",
]
TOOLS = ("CFgrep", "bgrep", "ripgrep")
RUNS = 9
JOBS = 8
LINES = 3_968_690


def corpus(path):
    archive = subprocess.check_output(["git", "archive", REV, "--", "src/*.c"], cwd=ROOT)
    block = bytearray()
    with tarfile.open(fileobj=io.BytesIO(archive)) as files:
        for member in sorted(files, key=lambda m: m.name):
            if member.isfile():
                data = files.extractfile(member).read()
                if b"\0" not in data:
                    block.extend(data + b"\n")
    digest = hashlib.sha256()
    with path.open("wb") as out:
        for _ in range(10):
            out.write(block)
            digest.update(block)
    if digest.hexdigest() != SHA or block.count(b"\n") * 10 != LINES:
        raise SystemExit("Unexpected corpus hash or line count. Check Git archive settings.")


def executable(key, default):
    name = os.environ.get(key, default)
    path = shutil.which(name)
    if not path:
        raise SystemExit(f"Cannot find {name}. Set {key} to the executable path.")
    return str(Path(path).absolute())


def cpu_model():
    if platform.system() == "Darwin":
        p = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"],
                           text=True, capture_output=True)
        if not p.returncode:
            return p.stdout.strip()
    if Path("/proc/cpuinfo").exists():
        for line in Path("/proc/cpuinfo").read_text().splitlines():
            if line.startswith(("model name", "Hardware")):
                return line.split(":", 1)[1].strip()
    raise SystemExit("Cannot detect CPU. Supply BENCH_CPU and BENCH_MACHINE.")


def measure(work):
    cpu = os.environ.get("BENCH_CPU") or cpu_model()
    system = f"{platform.system()} {platform.machine()}"
    machine = os.environ.get("BENCH_MACHINE") or re.sub("[^a-z0-9]+", "-", f"{cpu} {system}".lower()).strip("-")
    if not re.fullmatch("[a-z0-9][a-z0-9-]{0,99}", machine):
        raise SystemExit("Use a short lowercase BENCH_MACHINE with letters, digits and hyphens.")
    tools = {"bgrep": executable("BGREP", "bgrep"), "ripgrep": executable("RG", "rg")}
    versions = {k: subprocess.check_output([v, "--version"], text=True, env=ENV).splitlines()[0]
                for k, v in tools.items()}
    versions["CFgrep"] = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    corpus(work / "large.txt")
    subprocess.run([ROOT / "cfabric", "--exe", "-o", "cfgrep", SCRIPT], cwd=work, env=ENV, check=True)
    commands = {k: [v, "--no-config", "-H"] for k, v in tools.items()}
    commands["CFgrep"] = ["./cfgrep"]
    load = [round(os.getloadavg()[0], 2)]
    rows = []
    for pattern in PATTERNS:
        samples = {k: [] for k in TOOLS}
        expected = None
        for trial in range(RUNS + 1):
            start = trial % len(TOOLS)
            for name in TOOLS[start:] + TOOLS[:start]:
                cmd = commands[name] + ["-j", str(JOBS), "-c", pattern, "large.txt"]
                before = time.perf_counter_ns()
                result = subprocess.run(cmd, cwd=work, env=ENV, capture_output=True, check=True)
                elapsed = time.perf_counter_ns() - before
                if result.stderr or not re.fullmatch(rb"large\.txt:[1-9][0-9]*\n", result.stdout):
                    raise SystemExit(f"Unexpected {name} output for {pattern!r}: {result}")
                if expected is None:
                    expected = result.stdout
                if result.stdout != expected:
                    raise SystemExit(f"{name} disagrees for {pattern!r}: {result.stdout!r} vs {expected!r}")
                if trial:
                    samples[name].append(elapsed)
        print(pattern, *(f"{k} {statistics.median(v)/1e6:.2f} ms" for k, v in samples.items()))
        rows.append(dict(pattern=pattern, matches=int(expected.split(b":")[1]), ns=samples))
    load.append(round(os.getloadavg()[0], 2))
    return machine, dict(cpu=cpu, system=system, logical_cpus=os.cpu_count(),
                         load_1m=load, date=datetime.date.today().isoformat(),
                         versions=versions, corpus=SHA, jobs=JOBS, runs=RUNS, rows=rows)


def render(doc, records):
    if doc.count(BEGIN) != 1 or doc.count(END) != 1 or doc.index(BEGIN) > doc.index(END):
        raise SystemExit("Expected one ordered pair of CFPerl benchmark markers")
    if not records:
        raise SystemExit("No CFPerl results found")
    lines = []
    counts = None
    for machine, data in sorted(records.items()):
        rows = data["rows"]
        if (data["corpus"] != SHA or data["jobs"] != JOBS or data["runs"] != RUNS
                or [r["pattern"] for r in rows] != PATTERNS):
            raise SystemExit(f"Incompatible benchmark settings for {machine}")
        hits = [r["matches"] for r in rows]
        if counts is not None and counts != hits:
            raise SystemExit(f"Inconsistent match counts for {machine}")
        counts = hits
        v = data["versions"]
        warning = " · **High system load**" if max(data["load_1m"]) > data["logical_cpus"] else ""
        lines += ["", f"### {data['cpu']} · {data['system']} · [{machine}](bench/cfperl-results/{machine}.json)",
                  "", f"{data['date']} · CFabric `{v['CFgrep'][:9]}` · {v['bgrep']} · {v['ripgrep']}{warning}", "",
                  "| Count pattern | CFgrep | bgrep | ripgrep |", "| --- | ---: | ---: | ---: |"]
        for row in rows:
            values = []
            for name in TOOLS:
                samples = row["ns"][name]
                if len(samples) != RUNS or not all(type(x) is int and x > 0 for x in samples):
                    raise SystemExit(f"Invalid timings for {machine} {name}")
                values.append(statistics.median(samples))
            cells = []
            for v in values:
                timing = f"{v/1e6:.2f} ms ({v/LINES:.2f} ns)"
                cells.append(f"**{timing}**" if v == min(values) else timing)
            pattern = row["pattern"].replace("|", r"\|")
            if pattern.endswith(" "):
                pattern = pattern[:-1] + "␠"
            lines.append(f"| `{pattern}` | " + " | ".join(cells) + " |")
    return doc.split(BEGIN)[0] + BEGIN + "\n" + "\n".join(lines) + "\n\n" + END + doc.split(END)[1]


def replace(path, text):
    with tempfile.NamedTemporaryFile("w", dir=path.parent, delete=False, encoding="utf-8") as f:
        f.write(text)
    tmp = Path(f.name)
    tmp.chmod(0o644)
    tmp.replace(path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--render", action="store_true")
    args = parser.parse_args()
    if not args.render:
        with tempfile.TemporaryDirectory() as tmp:
            machine, data = measure(Path(tmp))
    records = {p.stem: json.loads(p.read_text()) for p in RESULTS.glob("*.json")}
    if not args.render:
        records[machine] = data
    updated = render(README.read_text(), records)
    if not args.render:
        RESULTS.mkdir(exist_ok=True)
        path = RESULTS / (machine + ".json")
        replace(path, json.dumps(data, indent=2) + "\n")
        print(path.relative_to(ROOT))
    replace(README, updated)


if __name__ == "__main__":
    main()
