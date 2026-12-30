# Complex cfgrep searches

These tests compare the previous cfgrep build (CFabric `f6f09bae2`),
the updated build (`424d6c566`) and bgrep 0.1.9 on an Apple M1 Max.
Linux ran in a local ARM64 Docker container using `node:24-bookworm`.
Compare tools within a table. Mapping, filesystem behavior and process
startup differ between macOS and the Linux VM.

Timings report median wall **nanoseconds per input line** for nine warm
`-j 8 -c` runs, including process startup and captured output. The runner
rotates tool order and sets `LC_ALL=C` and `BGREP_NO_CACHE=1`. Speedup
divides the previous time by the updated cfgrep time. Bold marks the faster
of updated cfgrep and bgrep. Python byte regexes independently check every
count and both cfgrep builds' numbered output outside the timed interval.

Each size applies to one file. Source uses the first complete records of the
[pinned C corpus](cfperl-benchmarks.md). The other files are synthetic,
generated with seed 412. Access logs mix HTTP methods and status codes.
JSON events contain frequent INFO records and occasional errors. CSV rows
mix currencies, payment states and email addresses. The distributions affect
filter selection, so these results apply to the specified data.

## Findings

* On macOS, bgrep won case 12 at both sizes. All JSON records had one of
  the four listed severity levels. The filter could not eliminate records.
  At 96 MiB bgrep took 27.07 ns per line and cfgrep took 36.84.
* Case 16 selected a small fraction of JSON records by region and status.
  It ran 3.47× faster than the previous cfgrep at 96 MiB on macOS and
  7.22× faster at 32 MiB on Linux. No macOS 32 MiB case improved by 3×.
* The cost of the new filter varied. On Linux, case 4 slowed from 2.12 to
  2.56 ns per line. Small differences between medians may reflect run
  variability. The raw samples are linked below each table heading.

## Reproduce

From the repository root, save the previous executable before rebuilding
cfgrep against the updated compiler. Use a fresh directory for each size.

```sh
python3 bench/cfgrep_complex.py --prepare --data /tmp/cfgrep-32 --mib 32 \
  --before /path/to/previous-cfgrep --cfgrep ../cfgrep/cfgrep \
  --bgrep "$(command -v bgrep)" --verify --json /tmp/cfgrep-32.json
```

Omit `--prepare` to reuse the generated files. Omit `--before` to compare
only cfgrep and bgrep. Change `--mib` and both paths for the 96 MiB run.
The JSON files contain dataset hashes, byte and line counts, expressions,
match counts and individual elapsed times in nanoseconds.

## macOS ARM64, 32 MiB

[Raw timings](../bench/cfgrep-results/macos-32.json)

| Case | Matches | Previous | cfgrep | bgrep | Speedup |
|---|---:|---:|---:|---:|---:|
| 1 · source | 464,911 | 15.39 | **15.96** | 27.45 | 0.96× |
| 2 · source | 18,131 | 17.76 | **14.10** | 17.80 | 1.26× |
| 3 · source | 2,746 | 9.93 | **9.59** | 11.02 | 1.04× |
| 4 · source | 325 | 9.40 | **9.76** | 11.03 | 0.96× |
| 5 · source | 10,711 | 10.81 | **10.28** | 13.97 | 1.05× |
| 6 · access | 309,713 | 55.29 | **55.23** | 61.78 | 1.00× |
| 7 · access | 8,262 | 55.84 | **31.96** | 47.79 | 1.75× |
| 8 · access | 31,128 | 26.68 | **26.21** | 26.90 | 1.02× |
| 9 · access | 10,406 | 30.48 | **24.01** | 25.33 | 1.27× |
| 10 · access | 5,525 | 48.59 | **25.38** | 43.01 | 1.91× |
| 11 · access | 137,659 | 42.23 | **42.01** | 52.69 | 1.01× |
| 12 · events | 328,098 | 48.88 | 49.40 | **40.77** | 0.99× |
| 13 · events | 321,519 | 56.64 | 57.56 | **57.29** | 0.98× |
| 14 · events | 2,747 | 55.77 | **25.69** | 30.24 | 2.17× |
| 15 · events | 13,176 | 54.74 | **26.78** | 27.08 | 2.04× |
| 16 · events | 4,376 | 62.92 | **25.14** | 59.21 | 2.50× |
| 17 · events | 328,098 | 40.83 | **41.77** | 57.05 | 0.98× |
| 18 · csv | 650,936 | 19.93 | **20.18** | 28.77 | 0.99× |
| 19 · csv | 10,139 | 15.99 | **12.29** | 13.62 | 1.30× |
| 20 · csv | 2,617 | 12.87 | **13.11** | 19.27 | 0.98× |
| 21 · csv | 20,180 | 18.59 | **12.71** | 13.79 | 1.46× |
| 22 · csv | 570,152 | 17.93 | **18.04** | 31.68 | 0.99× |

## macOS ARM64, 96 MiB

[Raw timings](../bench/cfgrep-results/macos-96.json)

| Case | Matches | Previous | cfgrep | bgrep | Speedup |
|---|---:|---:|---:|---:|---:|
| 1 · source | 1,404,436 | 10.74 | **10.76** | 22.31 | 1.00× |
| 2 · source | 54,313 | 12.65 | **9.63** | 12.75 | 1.31× |
| 3 · source | 8,161 | 5.32 | **5.26** | 6.11 | 1.01× |
| 4 · source | 1,001 | 5.03 | **5.43** | 5.82 | 0.93× |
| 5 · source | 32,576 | 5.99 | **6.12** | 8.59 | 0.98× |
| 6 · access | 926,728 | 40.83 | **40.91** | 45.14 | 1.00× |
| 7 · access | 24,729 | 43.77 | **19.22** | 34.31 | 2.28× |
| 8 · access | 92,787 | 16.57 | 16.82 | **15.55** | 0.99× |
| 9 · access | 31,071 | 21.86 | **14.60** | 14.89 | 1.50× |
| 10 · access | 16,252 | 35.79 | **15.07** | 27.49 | 2.38× |
| 11 · access | 411,371 | 31.05 | **31.38** | 40.60 | 0.99× |
| 12 · events | 982,148 | 36.73 | 36.84 | **27.07** | 1.00× |
| 13 · events | 962,507 | 42.55 | 42.80 | **38.81** | 0.99× |
| 14 · events | 8,084 | 43.05 | **14.67** | 16.86 | 2.94× |
| 15 · events | 39,480 | 42.08 | **15.69** | 15.76 | 2.68× |
| 16 · events | 13,132 | 50.26 | **14.50** | 45.03 | 3.47× |
| 17 · events | 982,148 | 28.56 | **28.87** | 41.59 | 0.99× |
| 18 · csv | 1,906,971 | 14.22 | **14.23** | 21.52 | 1.00× |
| 19 · csv | 29,512 | 11.58 | **7.30** | 8.33 | 1.59× |
| 20 · csv | 7,677 | 7.60 | **7.64** | 11.66 | 1.00× |
| 21 · csv | 59,126 | 13.36 | **7.50** | 7.97 | 1.78× |
| 22 · csv | 1,670,631 | 12.63 | **12.38** | 24.60 | 1.02× |

## Linux ARM64 Docker, 32 MiB

[Raw timings](../bench/cfgrep-results/linux-32.json)

| Case | Matches | Previous | cfgrep | bgrep | Speedup |
|---|---:|---:|---:|---:|---:|
| 1 · source | 464,911 | 8.47 | **8.45** | 23.89 | 1.00× |
| 2 · source | 18,131 | 10.37 | **6.45** | 16.55 | 1.61× |
| 3 · source | 2,746 | 2.29 | **2.30** | 12.96 | 1.00× |
| 4 · source | 325 | 2.12 | **2.56** | 12.54 | 0.83× |
| 5 · source | 10,711 | 3.06 | **2.99** | 9.76 | 1.03× |
| 6 · access | 309,713 | 35.47 | **35.38** | 60.32 | 1.00× |
| 7 · access | 8,262 | 41.54 | **11.35** | 54.29 | 3.66× |
| 8 · access | 31,128 | 9.21 | **8.96** | 37.29 | 1.03× |
| 9 · access | 10,406 | 15.11 | **6.79** | 33.52 | 2.23× |
| 10 · access | 5,525 | 29.04 | **7.37** | 59.86 | 3.94× |
| 11 · access | 137,659 | 24.74 | **25.17** | 49.93 | 0.98× |
| 12 · events | 328,098 | 27.86 | **28.99** | 49.67 | 0.96× |
| 13 · events | 321,519 | 35.15 | **35.45** | 64.10 | 0.99× |
| 14 · events | 2,747 | 34.74 | **6.00** | 56.69 | 5.79× |
| 15 · events | 13,176 | 32.68 | **6.86** | 32.22 | 4.76× |
| 16 · events | 4,376 | 43.13 | **5.97** | 66.62 | 7.22× |
| 17 · events | 328,098 | 21.45 | **21.34** | 54.60 | 1.00× |
| 18 · csv | 650,936 | 9.66 | **9.61** | 29.23 | 1.01× |
| 19 · csv | 10,139 | 6.72 | **2.97** | 12.78 | 2.26× |
| 20 · csv | 2,617 | 2.92 | **2.76** | 25.96 | 1.06× |
| 21 · csv | 20,180 | 8.27 | **3.02** | 12.92 | 2.74× |
| 22 · csv | 570,152 | 7.72 | **7.65** | 28.16 | 1.01× |

## Expressions

1. source `^ *[A-Za-z_][A-Za-z_0-9]*.*[;{}] *$`
2. source `^ *(if|while) *[(].*(&&|[|][|]).*[)] *[{]?$`
3. source `(memcpy|memmove|memset) *[(][^;]*sizeof *[(]`
4. source `^ *# *(if|ifdef|ifndef|elif) +.*(__linux__|__APPLE__|_WIN32)`
5. source `^ *return +(-?[0-9]+|true|false|NULL|[a-z_][a-z0-9_]*); *$`
6. access `^[0-9]+[.][0-9]+[.][0-9]+[.][0-9]+ .*HTTP/1[.]1 2[0-9][0-9]`
7. access `(GET|POST) /api/v[12]/[a-z]+/[0-9]+ HTTP/1[.]1 5[0-9][0-9]`
8. access `HTTP/1[.]1 [45][0-9][0-9]`
9. access `HTTP/1[.]1 (401|403|429) [0-9]+`
10. access `^(10|172)[.].*(POST|DELETE) .*(timeout|denied)$`
11. access `/api/v[12]/(orders|users)/[0-9]+ .*ms=[0-9]+`
12. events `"level":"(INFO|WARN|ERROR|FATAL)"`
13. events `"level":"(INFO|WARN)".*"ok":true`
14. events `"service":"(cache|auth)".*"level":"(ERROR|FATAL)"`
15. events `"level":"(WARN|ERROR)".*"retry":[1-9]`
16. events `"region":"(eu|us)-[a-z]+-[0-9]".*"ok":false`
17. events `"id":[0-9]+,"service":"[a-z]+"`
18. csv `,[0-9]+[.][0-9][0-9],(paid|pending),`
19. csv `^[0-9]+,(EU|US),[A-Z]+,[0-9]+[.][0-9][0-9],(failed|refunded),`
20. csv `,(GBP|USD),[0-9]+[.]00,(paid|pending),`
21. csv `,(failed|refunded),[a-z]+[0-9]+@example[.]org$`
22. csv `^[0-9]+,[A-Z][A-Z],[A-Z]+,[0-9]+[.][0-9][0-9],paid,`
