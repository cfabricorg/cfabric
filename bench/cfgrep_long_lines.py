"""Check and time four records with a 64 MiB unterminated final line."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import statistics
import subprocess
import tempfile
import time

MIB = 1024 * 1024
PATTERNS = [
    '"level":"(INFO|WARN|ERROR|FATAL)"',
    '"level":"(DEBUG|TRACE)"',
    '"level":"(FATAL|ERROR)"$',
]


def prepare(path):
    # Split the first key across a MiB boundary. Include a near miss,
    # an early match, and a match at EOF without a trailing newline.
    with path.open("wb") as file:
        file.write(b"x" * (MIB-4) + b'"level":"ERROR"' + b"x" * MIB + b"\n")
        file.write(b"x" * (8*MIB) + b'"level":"WARNING"\n')
        file.write(b'"level":"INFO"' + b"y" * (16*MIB) + b"\n")
        file.write(b"z" * (64*MIB) + b'"level":"FATAL"')


def check_output(cmd, env, folder, expected, code):
    with tempfile.TemporaryFile() as output:
        run = subprocess.run(cmd, env=env, cwd=folder, stdout=output, stderr=subprocess.PIPE, timeout=90)
        output.seek(0)
        digest = hashlib.sha256()
        for block in iter(lambda: output.read(MIB), b""):
            digest.update(block)
        if run.returncode != code or run.stderr or digest.digest() != expected.digest():
            raise ValueError((cmd, run.returncode, run.stderr[:100], digest.hexdigest(), expected.hexdigest()))


def measure(folder, tools, runs):
    path = folder / "huge"
    prepare(path)
    env = dict(os.environ, BGREP_NO_CACHE="1", LC_ALL="C")
    for pattern, selected in zip(PATTERNS, [(1, 3, 4), (), (4,)]):
        digest = hashlib.sha256()
        with path.open("rb") as stream:
            for i, line in enumerate(stream, 1):
                if i in selected:
                    digest.update(f"huge:{i}:".encode())
                    digest.update(line)
                    if not line.endswith(b"\n"):
                        digest.update(b"\n")
        expected = f"huge:{len(selected)}\n".encode() if selected else b""
        for jobs in (1, 8):
            commands = {name: cmd + ["-j", str(jobs)] for name, cmd in tools.items()}
            for cmd in commands.values():
                check_output(cmd + ["-n", "--", pattern, "huge"], env, folder, digest, int(not selected))
            samples = {name: [] for name in tools}
            names = list(tools)
            for trial in range(runs+1):
                start = trial % len(names)
                for name in names[start:] + names[:start]:
                    cmd = commands[name] + ["-c", "--", pattern, "huge"]
                    t = time.perf_counter_ns()
                    result = subprocess.run(cmd, cwd=folder, env=env, capture_output=True, timeout=90)
                    elapsed = time.perf_counter_ns()-t
                    if result.returncode != int(not selected) or result.stderr or result.stdout != expected:
                        raise ValueError((cmd, result.returncode, result.stderr[:100], result.stdout[:100]))
                    if trial:
                        samples[name].append(elapsed)
            ms = {name: round(statistics.median(values)/1e6, 3) for name, values in samples.items()}
            print(pattern, jobs, ms, flush=True)
            yield dict(pattern=pattern, jobs=jobs, bytes=path.stat().st_size, selected=selected,
                       numbered_sha256=digest.hexdigest(), median_ms=ms, samples_ns=samples)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cfgrep", type=Path, required=True)
    parser.add_argument("--before", type=Path)
    parser.add_argument("--bgrep", type=Path)
    parser.add_argument("--runs", type=int, default=9)
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    tools = {}
    if args.before:
        tools["before"] = [str(args.before.resolve())]
    tools["cfgrep"] = [str(args.cfgrep.resolve())]
    if args.bgrep:
        tools["bgrep"] = [str(args.bgrep.resolve()), "--no-config", "-H"]
    with tempfile.TemporaryDirectory() as tmp:
        rows = list(measure(Path(tmp), tools, args.runs))
    if args.json:
        args.json.write_text(json.dumps(rows, indent=2)+"\n")
