# Direct-IR Python Benchmark Matrix

Compares **CFabric direct-IR Python** (both standalone `-o` and in-process JIT)
against **CPython 3** and **Numba `@njit`** (cold compile + warm steady-state).

## Usage

```sh
python3 bench/python/run.py
python3 bench/python/run.py --runs 5 --save bench/python/results.txt
python3 bench/python/run.py --python /opt/homebrew/bin/python3 --only fib_rec,mandelbrot
```

`run.py` auto-detects `numba` across `sys.executable`, `/opt/homebrew/bin/python3`,
and `PATH`. Latest saved output lives in [`results.txt`](results.txt).
