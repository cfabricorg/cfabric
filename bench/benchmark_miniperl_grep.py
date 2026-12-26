"""Warm single-file line counting with fixed patterns. Run from any directory."""
from pathlib import Path
import os
import random
import shutil
import statistics
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
ENV = dict(os.environ, LC_ALL="C")


def main():
    with tempfile.TemporaryDirectory() as work:
        path = Path(work) / "input.txt"
        with path.open("wb") as out:
            for src in sorted((ROOT / "src").rglob("*.c")):
                data = src.read_bytes()
                if b"\0" not in data:
                    out.write(data + b"\n")
        print(f"{path.stat().st_size / 2**20:.2f} MiB of C sources")
        for pattern in ("return", "^static ", "(return|break|continue)[ ;]"):
            script = Path(work) / "count.pl"
            script.write_text('open my $fh, "<", "input.txt" or die "open failed";\n'
                              'my $n = 0;\nwhile (<$fh>) { if (/' + pattern + '/) { $n++; } }\n'
                              'print $n, "\\n";\n')
            subprocess.run([ROOT / "cfabric", "--exe", "-o", "count", "count.pl"],
                           check=True, cwd=work, env=ENV)
            commands = {
                "MiniPerl": ["./count"],
                "Perl": ["perl", "count.pl"],
                "rg": ["rg", "--no-config", "-c", pattern, "input.txt"],
                "grep": ["grep", "-Ec", pattern, "input.txt"],
                "git grep": ["git", "grep", "--no-index", "-h", "-c", "-E", pattern, "--", "input.txt"],
            }
            names = [name for name, cmd in commands.items() if name == "MiniPerl" or shutil.which(cmd[0])]
            timings = {name: [] for name in names}
            expected = None
            rng = random.Random(42)
            for trial in range(6):
                rng.shuffle(names)
                for name in names:
                    start = time.perf_counter()
                    result = subprocess.check_output(commands[name], cwd=work, env=ENV)
                    elapsed = time.perf_counter() - start
                    if expected is None:
                        expected = int(result)
                    if int(result) != expected:
                        raise ValueError((pattern, name, result, expected))
                    if trial:
                        timings[name].append(elapsed * 1000)
            print(f"/{pattern}/  {expected} lines, median of 5 runs")
            for name, times in timings.items():
                print(f"  {name:10} {statistics.median(times):8.2f} ms")


if __name__ == "__main__":
    main()
