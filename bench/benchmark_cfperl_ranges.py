"""Measure ordered output on short records, including process startup."""
import argparse
import hashlib
import shutil
import statistics
import subprocess
import tempfile
import time
from pathlib import Path

from benchmark_cfperl_grep import ENV, ROOT, SCRIPT


def digest(cmd, work):
    result = hashlib.sha256()
    with subprocess.Popen(cmd, cwd=work, env=ENV, stdout=subprocess.PIPE) as child:
        for chunk in iter(lambda: child.stdout.read(1 << 20), b""):
            result.update(chunk)
    if child.returncode:
        raise subprocess.CalledProcessError(child.returncode, cmd)
    return result.digest()


def benchmark(work, args):
    subprocess.run([ROOT / "cfabric", "--exe", "-o", "cfgrep", SCRIPT],
                   check=True, cwd=work, env=ENV)
    tools = {}
    if args.baseline:
        tools["baseline"] = [args.baseline.resolve()]
    tools["CFgrep"] = ["./cfgrep"]
    bgrep = shutil.which("bgrep")
    if bgrep:
        tools["bgrep"] = [Path(bgrep).resolve(), "--no-config", "-H"]
    print(f"16 MiB, 8 workers, median of {args.runs} runs in ns/input line")
    print("bytes  output    " + "".join(f"{name:>12}" for name in tools))
    for row in (b"x\n", b"x01\n", b"x012345\n", b"x0123456789abcd\n"):
        lines = (16 << 20) // len(row)
        (work / "tiny.txt").write_bytes(row * lines)
        for label, flags in (("plain", []), ("numbered", ["-n"])):
            search = [*flags, "x", "tiny.txt"]
            expected = digest(["./cfgrep", "-j", "1", *search], work)
            commands = {name: [*cmd, "-j", "8", *search] for name, cmd in tools.items()}
            samples = {name: [] for name in tools}
            for name, cmd in commands.items():
                if digest(cmd, work) != expected:
                    raise ValueError(f"{name} disagrees with serial {label} output for {row!r}")
            order = list(tools)
            for _ in range(args.runs):
                for name in order:
                    start = time.perf_counter_ns()
                    subprocess.run(commands[name], cwd=work, env=ENV, check=True,
                                   stdout=subprocess.DEVNULL)
                    samples[name].append(time.perf_counter_ns() - start)
                order = order[1:] + order[:1]
            values = (statistics.median(times) / lines for times in samples.values())
            print(f"{len(row):5}  {label:10}" + "".join(f"{ns:12.2f}" for ns in values), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline", type=Path, help="previous cfgrep executable")
    parser.add_argument("--runs", type=int, default=5)
    options = parser.parse_args()
    if options.runs < 1:
        parser.error("--runs must be positive")
    with tempfile.TemporaryDirectory() as tmp:
        benchmark(Path(tmp), options)
