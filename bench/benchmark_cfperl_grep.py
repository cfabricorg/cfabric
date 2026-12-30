"""Time complete searches on a snapshot of the tracked src/ tree.
Speed is relative to ripgrep when available. Put bgrep on PATH to include it.
Use --single to compare constant and scalar patterns on one concatenated C file.
"""
import argparse
import os
from pathlib import Path
import platform
import random
import shlex
import shutil
import statistics
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
ENV = dict(os.environ, LC_ALL="C", BGREP_NO_CACHE="1")
SCRIPT = ROOT / "examples/cfperl/grep.pl"

# Shared ERE syntax for the native tools, Perl, grep and git grep.
PATTERNS = [
    ('Literal control', 'return'),
    ('Prefix control', '^static '),
    ('Keyword alternatives', '(return|break|continue)[ ;]'),
]
MODE_PATTERNS = [
    ('Fixed string', 'return', ['-F']),
    ('Folded literal', 'return', ['-i']),
    ('Inverted literal', 'return', ['-v']),
    ('Inverted folded literal', 'return', ['-v', '-i']),
    ('Inverted digits', '[0-9]+', ['-v']),
    ('Short alternatives', '(if|while|for)', []),
    ('Folded pair', 'if', ['-i']),
    ('Inverted folded pair', 'if', ['-i', '-v']),
    ('Pair alternatives', '(if|in|is|it)', []),
    ('Inverted pair alternatives', '(if|in|is|it)', ['-v']),
]
DENSE_PATTERNS = [
    ('Leading letter or underscore', '^[A-Za-z_]'),
    ('Two leading spaces', '^  '),
    ('Call endings', r'\);$'),
    ('Final punctuation', '[;{}]$'),
    ('Trailing lowercase letter', '[a-z]$'),
    ('Single character', '^.$'),
    ('Common letter', 'e'),
    ('Space', ' '),
    ('Semicolon', ';'),
    ('Rare letter', 'Z'),
    ('Two spaces', '  '),
    ('Short literal', 'if'),
    ('Adjacent digits', '[0-9][0-9]'),
    ('Capital followed by lowercase', '[A-Z][a-z]+'),
    ('Two trailing letters', '[a-z][a-z]$'),
    ('Two letters and two digits', '[a-z][a-z][0-9][0-9]'),
    ('Mixed letters', '[A-Za-z]+'),
    ('Identifier bytes', '[A-Za-z0-9_]+'),
    ('Hexadecimal digits', '[a-fA-F0-9]+'),
    ('Digits', '[0-9]+'),
    ('Uppercase letters', '[A-Z]'),
    ('Lowercase letters', '[a-z]+'),
    ('Any character', '.'),
    ('Nonempty lines', '.+'),
]
SEPARATOR_PATTERNS = [
    ('Lowercase identifiers', '[a-z]+_[a-z]+'),
    ('Uppercase identifiers', '[A-Z]+_[A-Z]+'),
    ('Decimal values', '[0-9]+[.][0-9]+'),
    ('Assignments', '[a-z]+=[a-z]+'),
    ('Adjacent words', '[a-z]+ [a-z]+'),
    ('Field accesses', '[a-z]+->[a-z]+'),
    ('Return statements', 'return[ ;]'),
    ('Assignment targets', '[a-z]+='),
    ('Numeric assignments', '=[0-9]+'),
    ('Pointer names', '[a-z]+->'),
    ('Member names', '[-]>[a-z]+'),
    ('Words after spaces', ' [a-z]+'),
    ('Statement endings', '[a-z]+;'),
    ('CFabric names', 'cf_[a-z]+'),
]
EXTRA_PATTERNS = [
    ('CFabric definitions', '^(static +)?(inline +)?[A-Za-z_][A-Za-z0-9_ *]+ +cf_[a-z0-9_]+[(]'),
    ('Regex API references', 'cf_re_(compile|compile_ex|compile_plan|literal_bytes) *[(]'),
    ('String helper references', 'cf_str_(eq|starts|ends|find|from)[a-z_]* *[(]'),
    ('CLI flag checks', '(CLI_[A-Z_]+|g_cf[.]cli_flags) *[&|]'),
    ('Early exits', '(if|while) *[(](!|[^)]*== *NULL).*([Rr]eturn|goto|exit)'),
    ('Review markers', '(TODO|FIXME|HACK|XXX)[: (]'),
    ('Sized memory operations', '(memcpy|memmove|memset) *[(][^;]*sizeof *[(]'),
    ('Platform guards', '^ *# *(if|ifdef|ifndef|elif) +.*(__linux__|__APPLE__|_WIN32)'),
    ('Stale symbol check', 'cf_re_(compile_legacy|compile_v1) *[(]'),
    ('Conditional directives', '^ *# *(if|ifdef|ifndef|elif) +[A-Za-z_][A-Za-z0-9_]*'),
    ('Function declarations', '^static (inline )?(const )?[A-Za-z_][A-Za-z_0-9]* +[*]?[a-z_][a-z_0-9]*[(]'),
    ('Allocation calls', '(malloc|calloc|realloc|free) *[(][^;)]+[)]'),
    ('Chained fields', '[A-Za-z_][A-Za-z0-9_]*->[A-Za-z_][A-Za-z0-9_]*(->|[.])[A-Za-z_][A-Za-z0-9_]*'),
    ('Hex constants', '0[xX][0-9a-fA-F]+(ULL|LL|UL|U|L)?([,;)]| +[&|])'),
    ('Compound conditions', '^ *(if|while) *[(].*(&&|[|][|]).*[)] *[{]?$'),
    ('Simple returns', '^ *return +(-?[0-9]+|true|false|NULL|[a-z_][a-z0-9_]*); *$'),
    ('Quoted strings', r'"(\\.|[^"\\])*"'),
    ('Calls with commas', 'cf_[a-z0-9_]+[(][^)]*, *[^)]*[)]'),
    ('Dense output', '^ *[A-Za-z_][A-Za-z_0-9]*.*[;{}] *$'),
    ('Sparse control', 'TODO'),
]


def flag_builds(work):
    if platform.system() not in ("Linux", "Darwin"):
        print("Note: --syscalls has no effect on this host (requires a supported Linux or macOS target).")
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


def large_file(work):
    path = work / "large.txt"
    block = bytearray()
    for src in sorted((work / "src").rglob("*")):
        if src.is_file():
            data = src.read_bytes()
            if data and b"\0" not in data:
                block.extend(data)
                if not data.endswith(b"\n"):
                    block.extend(b"\n")
    copies = 12
    with path.open("wb") as out:
        for _ in range(copies):
            out.write(block)
    records = copies * block.count(b"\n")
    size = path.stat().st_size
    print(f"{size / 2**20:.2f} MiB in one file, {records} input lines")
    return size, records


def commands(work, single, pattern, output="count", builds=None, large=False, options=()):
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
            "rg": ["rg", "--no-config", "-c", pattern, "input.txt"],
            "bgrep": ["bgrep", "--no-config", "-c", pattern, "input.txt"],
            "CFPerl bare": ["./count"],
            "CFPerl constant": ["./constant"],
            "CFPerl scalar": ["./scalar", pattern],
            "Perl": ["perl", "count.pl"],
            "grep": ["grep", "-Ec", pattern, "input.txt"],
            "git grep": ["git", "grep", "--no-index", "-h", "-c", "-E", pattern, "--", "input.txt"],
        }
    flags = {"count": ["-c"], "lines": [], "numbered": ["-n"]}[output]
    if large:
        args = [*flags, *options, pattern, "large.txt"]
        return {
            "rg": ["rg", "--no-config", "-H", *args],
            "bgrep": ["bgrep", "--no-config", "-H", *args],
            "CFPerl -j 1": ["./cfgrep", "-j", "1", *args],
            "CFPerl": ["./cfgrep", *args],
        }
    args = [*flags, pattern, "src"]
    refs = {
        "rg": ["rg", "--no-config", *args],
        "bgrep": ["bgrep", "--no-config", *args],
    }
    if builds:
        refs.update({name: [exe, *args] for name, exe in builds.items()})
        return refs
    return {
        **refs,
        "CFPerl": ["./cfgrep", *args],
        "Perl": ["perl", SCRIPT, *args],
        "grep": ["grep", "-rEH", *args],
        "git grep": ["git", "grep", "-E", *flags, pattern, "--", "src"],
    }


def counts(data, single):
    if single:
        return {b"input.txt": int(data or b"0")}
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
    mode.add_argument("--large-file", action="store_true",
                      help="compare default and serial grep.pl with ripgrep and bgrep on one large file")
    mode.add_argument("--native", action="store_true",
                      help="compare only ripgrep, bgrep and native grep.pl")
    mode.add_argument("--compare-flags", action="store_true",
                      help="compare grep.pl with --syscalls, --no-free and both flags")
    mode.add_argument("--compare-simd", action="store_true",
                      help="compare default and --no-simd grep.pl with ripgrep and bgrep")
    output = parser.add_mutually_exclusive_group()
    output.add_argument("--lines", dest="output", action="store_const", const="lines",
                        help="time printing matching lines")
    output.add_argument("--numbers", dest="output", action="store_const", const="numbered",
                        help="time printing numbered matches")
    parser.set_defaults(output="count")
    parser.add_argument("--modes", action="store_true",
                        help="include fixed, case-insensitive, inverted and short alternative searches on --large-file")
    parser.add_argument("--dense", action="store_true",
                        help="include single bytes, character ranges and dot")
    parser.add_argument("--separators", action="store_true",
                        help="include regexes with sparse and dense literal separators")
    parser.add_argument("--complex", action="store_true",
                        help="include code navigation, refactoring and more complex regex searches")
    parser.add_argument("--memory", action="store_true",
                        help="report peak RSS in MiB and user/system CPU time alongside elapsed time")
    parser.add_argument("--runs", type=int, default=5, help="timed runs after one warmup")
    args = parser.parse_args()
    lines = args.output != "count"
    if lines and args.single:
        parser.error("--single only counts matches, use --large-file to print them")
    if args.modes and not args.large_file:
        parser.error("--modes requires --large-file")
    if args.runs < 1:
        parser.error("--runs must be positive")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        (single_file if args.single else snapshot)(work)
        if args.large_file:
            input_bytes, input_lines = large_file(work)
        prefix = []
        if args.memory:
            cc = shlex.split(os.environ.get("CC", "cc"))
            subprocess.run([*cc, ROOT / "bench/measure_rss.c", "-o", "measure-rss"],
                           cwd=work, check=True)
            prefix = ["./measure-rss", "metrics"]
        builds = flag_builds(work) if args.compare_flags else None
        if args.compare_simd:
            subprocess.run([ROOT / "cfabric", "--exe", "--no-simd", "-o", "scalar", SCRIPT],
                           check=True, cwd=work, env=ENV)
            builds = {"default": "./cfgrep", "no-simd": "./scalar"}
        if args.native:
            builds = {"CFPerl": "./cfgrep"}
        patterns = PATTERNS.copy()
        if args.dense:
            patterns.extend(DENSE_PATTERNS)
        if args.separators:
            patterns.extend(SEPARATOR_PATTERNS)
        if args.complex:
            patterns.extend(EXTRA_PATTERNS)
        if args.single:
            patterns.extend([("Regex symbols", "cf_re_[a-z]+"), ("Closing parenthesis", r"\)$")])
        cases = [(label, pattern, []) for label, pattern in patterns]
        if args.modes:
            cases.extend(MODE_PATTERNS)
        for label, pattern, options in cases:
            cmds = commands(work, args.single, pattern, args.output, builds, args.large_file, options)
            names = [name for name, cmd in cmds.items() if cmd[0].startswith("./") or shutil.which(cmd[0])]
            timings = {name: [] for name in names}
            resources = {name: [] for name in names}
            expected = None
            rng = random.Random(42)
            for trial in range(args.runs + 1):
                rng.shuffle(names)
                for name in names:
                    cmd = prefix + cmds[name]
                    start = time.perf_counter()
                    child = subprocess.run(cmd, cwd=work, env=ENV, stdout=subprocess.PIPE)
                    elapsed = time.perf_counter() - start
                    status, data = child.returncode, child.stdout
                    if status not in (0, 1):
                        child.check_returncode()
                    if args.memory:
                        elapsed, peak, user, system = map(float, (work / "metrics").read_text().split())
                    if not lines:
                        result = counts(data, args.single)
                    elif args.large_file:
                        result = data  # Check order and exact record boundaries, including duplicates.
                    else:
                        result = sorted(data.splitlines(keepends=True))
                    # grep -c can print zero counts and exit 1 for a successful no-match search.
                    if status == 1 and (result if lines else any(result.values())):
                        raise subprocess.CalledProcessError(status, cmds[name], output=data)
                    if expected is None:
                        expected = result
                    if result != expected:
                        if lines:
                            raise ValueError(f"{name} printed different lines for /{pattern}/")
                        diff = result.items() ^ expected.items()
                        raise ValueError((pattern, name, sorted(diff)[:10]))
                    if trial:
                        timings[name].append(elapsed * 1000)
                        if args.memory:
                            cpu = 100 * (user + system) / elapsed if elapsed else 0
                            resources[name].append((peak, user * 1000, system * 1000, cpu))
            if lines:
                total = expected.count(b"\n") if args.large_file else len(expected)
                matches = f"{total} lines"
            else:
                files = "file" if len(expected) == 1 else "files"
                matches = f"{sum(expected.values())} lines in {len(expected)} {files}"
            print(f"{label} ({args.output}) /{pattern}/  {matches}, median of {args.runs} runs")
            medians = {name: statistics.median(times) for name, times in timings.items()}
            for name, ms in medians.items():
                speed = f"  {medians['rg'] / ms:5.2f}x rg" if "rg" in medians else ""
                if args.large_file and input_lines:
                    speed += (f"  {ms * 1e6 / input_lines:6.2f} ns/input line"
                              f"  {ms * 64e6 / input_bytes:6.2f} ns/64 B")
                if args.memory:
                    rss, user, system, cpu = map(statistics.median, zip(*resources[name]))
                    speed += (f"  {rss:7.2f} MiB peak RSS  {user:7.2f} ms user"
                              f"  {system:7.2f} ms system  {cpu:5.0f}% CPU")
                if (args.compare_flags or args.compare_simd) and name in builds and name != "default":
                    speed += f"  {ms / medians['default'] - 1:+6.1%} time vs default"
                print(f"  {name:16} {ms:8.2f} ms{speed}")


if __name__ == "__main__":
    main()
