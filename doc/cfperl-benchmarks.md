# Refresh the CFPerl grep benchmarks

Give an agent on each machine this instruction.

> From the CFabric repository root, follow doc/cfperl-benchmarks.md. Run
> `make bench-cfperl-readme` on an idle machine, verify the diff and commit
> README.md and only this machine’s benchmark JSON. Report the machine ID,
> compiler revision, and any failures. Keep all other machines’ results.

## Before measuring

Use a native Linux or macOS checkout with Git, Make, Python 3.9+, the normal
[CFabric build dependencies](../README.md#quick-start), bgrep and ripgrep.
Use a clean compiler and example checkout at the revision you want to test.
The recorded CFabric revision is the current Git HEAD. Avoid concurrent
builds, other benchmarks, power-saving modes and thermal throttling.

The corpus comes from Git commit `a6c249ca71086b7bc48c73361f04ba27d675f769`.
Check that `git cat-file -e a6c249ca7^{commit}` succeeds. Deepen a shallow
clone if needed. Allow about 200 MiB of temporary disk space for the input.

## Measure and publish locally

```sh
make bench-cfperl-readme
```

The default machine ID combines CPU model, OS and architecture. Look in
[`bench/cfperl-results/`](../bench/cfperl-results/) before running. Reuse an
existing ID to refresh it. For machines sharing the same model, assign
distinct stable IDs. Avoid personal names and private hostnames. An example
with all optional overrides follows.

```sh
make bench-cfperl-readme BENCH_MACHINE=m1-max-laptop BENCH_CPU='Apple M1 Max' \
    BGREP=/opt/bin/bgrep RG=/opt/bin/rg
```

The target builds the local compiler, compiles `examples/cfperl/grep.pl` in
a temporary directory and compares native binaries using `-j 8 -c`. The
input concatenates sorted, tracked, NUL-free C files under `src/` from the
pinned revision, adds LF after each file, then repeats the block ten times.
The runner checks its SHA-256 digest. It sets `LC_ALL=C` and
`BGREP_NO_CACHE=1`, disables competitor config files, rotates tool order
and discards one warmup per pattern and tool. Each timed invocation includes
process startup and captured stdout. The table shows median wall time over
nine runs in milliseconds and the same median divided by 3,968,690 input
lines in nanoseconds per line. A visible `␠` represents a literal space in a pattern.

A missing executable, failed command, corpus mismatch or inconsistent count
stops publication. Resolve the cause and rerun the whole target. Keep every
pattern, including losses. Review the printed JSON path and check that the
CPU, architecture, tool versions and date are correct.

```sh
git status --short
git diff -- README.md
make bench-cfperl-render
git diff --check
```

The render step should leave the same table. Stage README.md and the single
printed JSON path. Review the staged diff and commit. The JSON retains all
samples in nanoseconds, match counts, versions and one-minute system load
before and after timing. The README flags high load when either reading
exceeds the logical CPU count. On a busy host, repeat the complete run
when idle and report the conditions.

## Combine results from multiple agents

Each machine owns one JSON file. When merging branches, retain the JSON from
each machine. If README.md conflicts, resolve unrelated edits first and keep
one pair of `CFPERL-BENCH` markers. Run `make bench-cfperl-render` to rebuild
the marked region in machine ID order from the merged JSON files. This needs
only Python and does not run benchmarks. Review and stage the resolved README.
If two agents used the same ID for different machines, rename one JSON file
to a distinct stable ID before rendering.
