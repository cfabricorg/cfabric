"""Time complete searches on a snapshot of the tracked src/ tree.
Use --single to compare constant and scalar patterns on one concatenated C file.
"""
import argparse
import os
from pathlib import Path
import platform
import random
import shutil
import statistics
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
ENV = dict(os.environ, LC_ALL="C")
SCRIPT = ROOT / "examples/cfperl/grep.pl"


def flag_builds(work):
    if platform.system() != "Linux":
        print("Note: --syscalls has no effect on this host (requires a supported Linux target).")
    builds = {"default": "./cfgrep"}
    for name, flags in (
        ("syscalls", ["--syscalls"]),
        ("no-free", ["--no-free"]),
        ("both", ["--syscalls", "--no-free"]),
    ):
        subprocess.run([ROOT / "cfabric", "--exe", *flags, "-o", name, SCRIPT],
                       check=True, cwd=work, env=ENV)
        builds[name] = "./" + name
    return builds


def snapshot(work):
    paths = subprocess.check_output(["git", "ls-files", "-z", "--", "src"], cwd=ROOT)
    total = files = 0
    for raw in paths.split(b"\0"):
        if not raw:
            continue
        rel = Path(os.fsdecode(raw))
        src = ROOT / rel
        if src.is_symlink() or not src.is_file():
            continue
        dest = work / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dest)
        total += dest.stat().st_size
        files += 1
    subprocess.run(["git", "init", "-q"], cwd=work, check=True)
    subprocess.run(["git", "add", "-f", "src"], cwd=work, check=True)
    print(f"{files} tracked files, {total / 2**20:.2f} MiB")
    subprocess.run([ROOT / "cfabric", "--exe", "-o", "cfgrep", SCRIPT], check=True, cwd=work, env=ENV)


def single_file(work):
    path = work / "input.txt"
    with path.open("wb") as out:
        for src in sorted((ROOT / "src").rglob("*.c")):
            data = src.read_bytes()
            if b"\0" not in data:
                out.write(data + b"\n")
    print(f"{path.stat().st_size / 2**20:.2f} MiB of C sources")


def commands(work, single, pattern):
    if single:
        for name, setup, read, test in (
            ("count", "", "<$fh>", f"/{pattern}/"),
            ("constant", "", "my $s = <$fh>", f"$s =~ /{pattern}/"),
            ("scalar", "my $pattern = shift @ARGV;\n", "my $s = <$fh>", "$s =~ /$pattern/"),
        ):
            script = work / (name + ".pl")
            script.write_text('open my $fh, "<", "input.txt" or die "open failed";\n'
                              + setup + 'my $n = 0;\n'
                              + f'while ({read}) {{ if ({test}) {{ $n++; }} }}\n'
                              + 'print $n, "\\n";\n')
            subprocess.run([ROOT / "cfabric", "--exe", "-o", name, script],
                           check=True, cwd=work, env=ENV)
        return {
            "CFPerl bare": ["./count"],
            "CFPerl constant": ["./constant"],
            "CFPerl scalar": ["./scalar", pattern],
            "Perl": ["perl", "count.pl"],
            "rg": ["rg", "--no-config", "-c", pattern, "input.txt"],
            "grep": ["grep", "-Ec", pattern, "input.txt"],
            "git grep": ["git", "grep", "--no-index", "-h", "-c", "-E", pattern, "--", "input.txt"],
        }
    return {
        "CFPerl": ["./cfgrep", "-c", pattern, "src"],
        "Perl": ["perl", SCRIPT, "-c", pattern, "src"],
        "rg": ["rg", "--no-config", "-c", pattern, "src"],
        "grep": ["grep", "-rEHc", pattern, "src"],
        "git grep": ["git", "grep", "-c", "-E", pattern, "--", "src"],
    }


def counts(data, single):
    if single:
        return {b"input.txt": int(data)}
    result = {}
    for line in data.splitlines():
        path, count = line.rsplit(b":", 1)
        if int(count):
            result[path] = int(count)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--single", action="store_true")
    mode.add_argument("--compare-flags", action="store_true",
                      help="compare grep.pl with --syscalls, --no-free and both flags")
    parser.add_argument("--runs", type=int, default=5, help="timed runs after one warmup")
    args = parser.parse_args()
    if args.runs < 1:
        parser.error("--runs must be positive")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        (single_file if args.single else snapshot)(work)
        builds = flag_builds(work) if args.compare_flags else None
        patterns = ["return", "^static ", "(return|break|continue)[ ;]"]
        if args.single:
            patterns.extend(["cf_re_[a-z]+", r"\)$"])
        for pattern in patterns:
            if builds:
                cmds = {name: [exe, "-c", pattern, "src"] for name, exe in builds.items()}
            else:
                cmds = commands(work, args.single, pattern)
            names = [name for name, cmd in cmds.items() if cmd[0].startswith("./") or shutil.which(cmd[0])]
            timings = {name: [] for name in names}
            expected = None
            rng = random.Random(42)
            for trial in range(args.runs + 1):
                rng.shuffle(names)
                for name in names:
                    start = time.perf_counter()
                    data = subprocess.check_output(cmds[name], cwd=work, env=ENV)
                    elapsed = time.perf_counter() - start
                    result = counts(data, args.single)
                    if expected is None:
                        expected = result
                    if result != expected:
                        diff = result.items() ^ expected.items()
                        raise ValueError((pattern, name, sorted(diff)[:10]))
                    if trial:
                        timings[name].append(elapsed * 1000)
            print(f"/{pattern}/  {sum(expected.values())} lines in {len(expected)} files, median of {args.runs} runs")
            for name, times in timings.items():
                print(f"  {name:16} {statistics.median(times):8.2f} ms")


if __name__ == "__main__":
    main()
