"""Measure grep.pl costs on a private snapshot with controlled script variants.

Run python3 bench/profile_cfperl_grep.py. Times include process startup.
Probe scripts are only valid on the benchmark's tracked text corpus.
"""
from pathlib import Path
import random
import resource
import statistics
import subprocess
import tempfile
import time

from benchmark_cfperl_grep import ROOT, SCRIPT, ENV, counts, snapshot


def build(work, name, source):
    script = work / (name + ".pl")
    script.write_text(source)
    subprocess.run([ROOT / "cfabric", "--exe", "-o", name, script], cwd=work, check=True)


def variants(work):
    # Keep the actual CLI and file selection logic. Change one stage at a time.
    source = SCRIPT.read_text()
    source = source[:source.index("sub count_files")] + source[source.index("my $found = 0;"):]
    source = source.replace("    if ($parallel) { push @batch, $file; next; }", "")
    start = source.index("    my $line = 0;")
    end = source.index("    close INPUT;", start)
    head = source[:start]
    tail = source[end:source.index("if (scalar @batch)")] + "exit ($found ? 0 : 1);\n"
    probe = tail.replace("if ($count && $hits)", "if ($count)").replace("exit ($found ? 0 : 1);", "exit 0;")
    binary = "    if (-B INPUT) { close INPUT; next; }"
    assert binary in head
    build(work, "serial", head + "    while (my $text = <INPUT>) { if ($text =~ /$pattern/) { $hits++; } }\n"
          "    if ($hits) { $found = 1; }\n" + tail)
    build(work, "open", head.replace(binary, "") + probe)
    build(work, "binary", head + probe)
    build(work, "lines", head + "    while (my $text = <INPUT>) { $hits++; }\n" + probe)
    build(work, "dynamic", head + "    while (my $text = <INPUT>) { if ($text =~ /$pattern/) { $hits++; $found = 1; } }\n" + tail)
    return head, tail


def cpu():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def measure(work, jobs):
    samples = {name: [] for name in jobs}
    order = list(jobs)
    rng = random.Random(42)
    for trial in range(6):
        rng.shuffle(order)
        for name in order:
            cmd, expected = jobs[name]
            before = cpu()
            start = time.perf_counter()
            data = subprocess.check_output(cmd, cwd=work, env=ENV)
            wall = time.perf_counter() - start
            used = cpu() - before
            if isinstance(expected, set):
                actual = set(data.splitlines())
                wanted = expected
            else:
                actual, wanted = counts(data, False), expected
            if actual != wanted:
                raise ValueError(f"{name} produced different results")
            if trial:
                samples[name].append((wall, used))
    for name, pairs in samples.items():
        wall, used = map(statistics.median, zip(*pairs))
        print(f"  {name:23} {1000*wall:7.2f} ms wall  {1000*used:7.2f} ms CPU")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        snapshot(work)
        head, tail = variants(work)
        lines = {}
        for path in (work / "src").rglob("*"):
            if path.is_file():
                data = path.read_bytes()
                if b"\0" in data:
                    raise ValueError(f"expected a text corpus, found NUL in {path}")
                lines[path.relative_to(work).as_posix().encode()] = data.count(b"\n") + int(bool(data) and not data.endswith(b"\n"))
        print(f"{sum(lines.values())} lines, median of five warm runs")
        files = set(lines)
        measure(work, {
            "Git enumeration": (["git", "-c", "core.quotepath=false", "ls-files", "--cached", "--others", "--exclude-standard", "--", "src"], files),
            "rg enumeration": (["rg", "--no-config", "--files", "src"], files),
            "CFPerl enumeration": (["./cfgrep", "--files", "src"], files),
            "open + close": (["./open", "-c", "return", "src"], {}),
            "also binary probe": (["./binary", "-c", "return", "src"], {}),
            "also count all lines": (["./lines", "-c", "return", "src"], lines),
        })
        for pattern in ("return", "^static ", "(return|break|continue)[ ;]"):
            build(work, "constant", head + "    while (my $text = <INPUT>) { if ($text =~ /" + pattern +
                  "/) { $hits++; $found = 1; } }\n" + tail)
            rg = ["rg", "--no-config", "-c", pattern, "src"]
            git = ["git", "grep", "-c", "-E", pattern, "--", "src"]
            expected = counts(subprocess.check_output(rg, cwd=work, env=ENV), False)
            print(f"/{pattern}/  {sum(expected.values())} matching lines")
            jobs = {
                "rg default": (rg, expected),
                "rg --no-ignore": (rg[:2] + ["--no-ignore"] + rg[2:], expected),
                "rg -j1": (rg[:2] + ["-j1"] + rg[2:], expected),
                "git grep default": (git, expected),
                "git grep --threads=1": (git[:2] + ["--threads=1"] + git[2:], expected),
                "grep.pl": (["./cfgrep", "-c", pattern, "src"], expected),
                "grep.pl -j 1": (["./cfgrep", "-j", "1", "-c", pattern, "src"], expected),
                "serial Perl loop": (["./serial", "-c", pattern, "src"], expected),
                "grep.pl --no-ignore": (["./cfgrep", "--no-ignore", "-c", pattern, "src"], expected),
                "minimal count loop": (["./dynamic", "-c", pattern, "src"], expected),
                "same, constant regex": (["./constant", "-c", pattern, "src"], expected),
            }
            measure(work, jobs)


if __name__ == "__main__":
    main()
