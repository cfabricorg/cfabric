# Ruby benchmarks

Build the CLI and shared library and run the [comparison](compare.py).

```sh
make bench-ruby
python3 bench/ruby/compare.py --rounds 11 --warmups 2 --csv build/ruby-results.csv
```

The runner checks every output against the same expected value. Use
`--mode cli` or `--mode warm` to run a single part. For each engine it
discards two warmups and reports the median of 11 wall-clock measurements.

- **CLI** starts a fresh process for each sample, shuffling engine order
  between rounds. This includes startup, compilation where applicable,
  execution, output and exit. CF runs `./cfabric file.rb`. CF-exe runs
  the executable built once with `./cfabric -o app file.rb`.
- **Warm** loads or compiles each file once in its own process. Ruby
  repeats the script's final `puts run` with a monotonic timer. CF calls
  the JIT entry point through Python ctypes with a monotonic timer. Both
  include one line of buffered output and exclude initial loading and
  compilation. The timed CF entry point also releases its heap allocations.
- **Ruby** uses the default interpreter with `RUBYOPT` unset. The CLI
  comparison includes `ruby --disable-gems` to isolate RubyGems startup.
  **YJIT** uses `--disable-gems --yjit --yjit-call-threshold=1` so even
  a single call to a long-running method can trigger compilation.

The scripts exercise the statically specialized subset. They do not measure
the performance of general Ruby applications, dynamic dispatch, or gems.

## Sample results

Apple M1 Max, ARM64 macOS, Ruby 4.0.10 and CFabric 1.6.0. Times are in
milliseconds. Speedup divides the default Ruby median by the CF JIT median.

### Warm execution

| Workload | Ruby | YJIT | CF | Ruby / CF | YJIT / CF |
|---|---:|---:|---:|---:|---:|
| 4M block iterations | 250.565 | 46.559 | 2.050 | 122.22× | 22.71× |
| Recursive fib(32) | 256.388 | 37.389 | 8.483 | 30.22× | 4.41× |
| 5M harmonic terms | 292.183 | 58.667 | 6.160 | 47.44× | 9.52× |
| Collatz through 50,000 | 294.129 | 45.456 | 33.658 | 8.74× | 1.35× |
| 50,000 interpolations and join | 11.826 | 10.954 | 5.880 | 2.01× | 1.86× |

### Fresh processes

| Workload | Ruby | no-gems | YJIT | CF | CF-exe | Ruby / CF | YJIT / CF |
|---|---:|---:|---:|---:|---:|---:|---:|
| Squares example | 76.607 | 21.267 | 22.679 | 9.547 | 7.485 | 8.02× | 2.38× |
| 4M block iterations | 351.368 | 292.600 | 68.614 | 9.224 | 7.957 | 38.09× | 7.44× |
| Recursive fib(32) | 302.644 | 263.568 | 55.420 | 14.487 | 13.688 | 20.89× | 3.83× |
| 5M harmonic terms | 330.779 | 293.694 | 72.789 | 11.885 | 10.586 | 27.83× | 6.12× |
| Collatz through 50,000 | 344.942 | 307.142 | 61.564 | 40.281 | 38.237 | 8.56× | 1.53× |
| 50,000 interpolations and join | 69.709 | 30.053 | 30.003 | 12.775 | 11.633 | 5.46× | 2.35× |
