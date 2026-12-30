"""Compare cfgrep and bgrep using a pinned source corpus and deterministic records."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import random
import re
import statistics
import subprocess
import time

CASES = {
    "source": [
        r"^ *[A-Za-z_][A-Za-z_0-9]*.*[;{}] *$",
        r"^ *(if|while) *[(].*(&&|[|][|]).*[)] *[{]?$",
        r"(memcpy|memmove|memset) *[(][^;]*sizeof *[(]",
        r"^ *# *(if|ifdef|ifndef|elif) +.*(__linux__|__APPLE__|_WIN32)",
        r"^ *return +(-?[0-9]+|true|false|NULL|[a-z_][a-z0-9_]*); *$",
    ],
    "access": [
        r"^[0-9]+[.][0-9]+[.][0-9]+[.][0-9]+ .*HTTP/1[.]1 2[0-9][0-9]",
        r"(GET|POST) /api/v[12]/[a-z]+/[0-9]+ HTTP/1[.]1 5[0-9][0-9]",
        r"HTTP/1[.]1 [45][0-9][0-9]",
        r"HTTP/1[.]1 (401|403|429) [0-9]+",
        r"^(10|172)[.].*(POST|DELETE) .*(timeout|denied)$",
        r"/api/v[12]/(orders|users)/[0-9]+ .*ms=[0-9]+",
    ],
    "events": [
        r'"level":"(INFO|WARN|ERROR|FATAL)"',
        r'"level":"[A-Z]+","retry":[1-9]',
        r'"level":"[A-Z]+".*"elapsed":[89][0-9][0-9]',
        r'"level":"(INFO|WARN)".*"ok":true',
        r'"service":"(cache|auth)".*"level":"(ERROR|FATAL)"',
        r'"level":"(WARN|ERROR)".*"retry":[1-9]',
        r'"region":"(eu|us)-[a-z]+-[0-9]".*"ok":false',
        r'"id":[0-9]+,"service":"[a-z]+"',
    ],
    "csv": [
        r",[0-9]+[.][0-9][0-9],(paid|pending),",
        r"^[0-9]+,(EU|US),[A-Z]+,[0-9]+[.][0-9][0-9],(failed|refunded),",
        r",(GBP|USD),[0-9]+[.]00,(paid|pending),",
        r",(failed|refunded),[a-z]+[0-9]+@example[.]org$",
        r"^[0-9]+,[A-Z][A-Z],[A-Z]+,[0-9]+[.][0-9][0-9],paid,",
    ],
}


def records(kind, target):
    rng = random.Random(412)
    choose = rng.choice
    statuses = [200]*90 + [304, 400, 401, 403, 404, 429, 500, 502, 503, 504]
    levels = ["INFO"]*94 + ["WARN"]*4 + ["ERROR", "FATAL"]
    states = ["paid"]*85 + ["pending"]*12 + ["failed", "refunded", "failed"]
    size = 0
    i = 0
    while size < target:
        i += 1
        if kind == "access":
            host = f"{choose([10, 172, 192])}.{i % 251}.{i % 31}.{i % 233}"
            method = choose(["GET", "GET", "POST", "PUT", "DELETE"])
            path = choose(["orders", "users", "cart", "catalog", "search"])
            status = choose(statuses)
            reason = "timeout" if status >= 500 else "denied" if status in (401, 403) else "ok"
            row = (f'{host} [{i % 28 + 1:02}/Dec/2026:12:{i % 60:02}:01 +0000] '
                   f'{method} /api/v{1+i%2}/{path}/{i} HTTP/1.1 {status} {i%65536} ms={i%997} {reason}')
        elif kind == "events":
            service = choose(["cache", "auth", "web", "worker", "queue"])
            level = choose(levels)
            region = choose(["eu-west-1", "us-east-1", "ap-south-2"])
            ok = level not in ("ERROR", "FATAL")
            retry = 0 if level == "INFO" else i % 5
            row = (f'{{"id":{i},"service":"{service}","region":"{region}","level":"{level}",'
                   f'"retry":{retry},"ok":{str(ok).lower()},"elapsed":{i%3011}}}')
        else:
            region = choose(["EU", "US", "JP", "CA"])
            currency = choose(["GBP", "USD", "EUR", "CAD", "JPY"])
            state = choose(states)
            row = f'{i},{region},{currency},{i%9991}.{i%100:02},{state},user{i}@example.org'
        data = (row + "\n").encode()
        size += len(data)
        yield data


def prepare(folder, mib):
    from cfperl_readme import corpus
    if not 1 <= mib <= 164:
        raise ValueError("--mib must be between 1 and 164")
    folder.mkdir(parents=True)
    target = mib * 1048576
    corpus(folder / "source")
    with (folder / "source").open("r+b") as f:
        f.seek(target)
        f.readline()
        f.truncate()
    for kind in ("access", "events", "csv"):
        with (folder / kind).open("wb") as f:
            f.writelines(records(kind, target))


def measure(folder, tools, runs, jobs, verify):
    env = dict(os.environ, LC_ALL="C", BGREP_NO_CACHE="1")
    for kind, patterns in CASES.items():
        data = (folder / kind).read_bytes()
        rows = data.split(b"\n")
        if rows.pop() != b"":
            raise ValueError(f"{kind} must end with LF")
        digest = hashlib.sha256(data).hexdigest()
        del data
        for pattern in patterns:
            regex = re.compile(pattern.encode())
            matched = [i for i, row in enumerate(rows, 1) if regex.search(row)]
            if not matched:
                raise ValueError(f"No reference hits for {kind} {pattern}")
            expected = f"{kind}:{len(matched)}\n".encode()
            if verify and ("cfgrep" in tools or "before" in tools):
                numbered = b"".join(f"{kind}:{i}:".encode()+rows[i-1]+b"\n" for i in matched)
                for name, tool in tools.items():
                    if name == "bgrep":
                        continue
                    actual = subprocess.check_output(tool + ["-j", str(jobs), "-n", "--", pattern, kind],
                                                     env=env, cwd=folder, timeout=60)
                    if actual != numbered:
                        raise ValueError((kind, pattern, name, len(actual), len(numbered)))
                del numbered, actual
            samples = {name: [] for name in tools}
            names = list(tools)
            for trial in range(runs+1):
                start = trial % len(names)
                for name in names[start:] + names[:start]:
                    args = tools[name] + ["-j", str(jobs), "-c", "--", pattern, kind]
                    t = time.perf_counter_ns()
                    result = subprocess.run(args, cwd=folder, env=env, capture_output=True, timeout=60)
                    elapsed = time.perf_counter_ns() - t
                    if result.returncode or result.stderr or result.stdout != expected:
                        raise ValueError((args, result.stderr[:200], result.stdout[:100], expected))
                    if trial:
                        samples[name].append(elapsed)
            medians = {k: round(statistics.median(v)/len(rows), 3) for k, v in samples.items()}
            print(kind, pattern, len(matched), medians, flush=True)
            yield dict(dataset=kind, pattern=pattern, matches=len(matched), lines=len(rows),
                       sha256=digest, bytes=(folder / kind).stat().st_size, ns_per_line=medians, samples_ns=samples)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data", type=Path, required=True)
    parser.add_argument("--prepare", action="store_true", help="generate datasets in a new directory")
    parser.add_argument("--mib", type=int, default=32)
    parser.add_argument("--cfgrep", type=Path)
    parser.add_argument("--before", type=Path)
    parser.add_argument("--bgrep", type=Path)
    parser.add_argument("--runs", type=int, default=9)
    parser.add_argument("--jobs", type=int, default=8)
    parser.add_argument("--verify", action="store_true", help="also check numbered cfgrep output against Python")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()
    if args.runs < 1 or args.jobs < 1:
        parser.error("--runs and --jobs must be positive")
    if not (args.prepare or args.before or args.cfgrep or args.bgrep):
        parser.error("specify --prepare or at least one executable")
    if args.prepare:
        prepare(args.data, args.mib)
    tools = {}
    if args.before:
        tools["before"] = [str(args.before.resolve())]
    if args.cfgrep:
        tools["cfgrep"] = [str(args.cfgrep.resolve())]
    if args.bgrep:
        tools["bgrep"] = [str(args.bgrep.resolve()), "--no-config", "-H"]
    if tools:
        rows = list(measure(args.data, tools, args.runs, args.jobs, args.verify))
        if args.json:
            args.json.write_text(json.dumps(rows, indent=2)+"\n")
