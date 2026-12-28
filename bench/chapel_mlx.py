"""Warm MLX projection timings, including Python dispatch and one sync per batch."""
from pathlib import Path
from statistics import median
import sys
import time

import mlx.core as mx

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "examples/chapel"))
from project_mlx import make_project


def measure(fn, x, w):
    mx.eval(fn(x, w))
    samples = []
    for _ in range(7):
        start = time.perf_counter_ns()
        mx.eval(*(fn(x, w) for _ in range(32)))
        samples.append((time.perf_counter_ns() - start) / 32000)
    return median(samples)


if __name__ == "__main__":
    print("dtype rows cols single_us simd_us")
    for dtype in (mx.float32, mx.float16, mx.bfloat16):
        serial = make_project(mx, dtype, cooperative=False)
        simd = make_project(mx, dtype)
        for m, k in ((64, 64), (257, 513), (1024, 1024), (4096, 4096)):
            x = mx.random.uniform(-1, 1, (k,))
            w = mx.random.uniform(-1, 1, (m, k)).astype(dtype)
            ref = w.astype(mx.float32) @ x
            for fn in (serial, simd):
                if not mx.allclose(fn(x, w), ref, atol=1e-3, rtol=1e-4).item():
                    raise AssertionError((dtype, m, k))
            print(dtype, m, k, f"{measure(serial, x, w):.2f}", f"{measure(simd, x, w):.2f}")
