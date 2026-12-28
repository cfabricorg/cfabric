#!/usr/bin/env python3
"""Time synchronous Chapel projections with changing inputs and reusable CUDA buffers."""
import argparse
import ctypes as C
import math
from pathlib import Path
import statistics
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'examples/chapel'))
from project_cuda import TRIALS, compile_residual, reference_inputs


def compare(plan, repeats):
    rows, cols, batch = plan.rows, plan.cols, plan.batch
    vector, w, dots = reference_inputs(rows, cols, plan.weights)
    dots = (C.c_float*rows).from_buffer_copy(dots)
    bias = (C.c_float*rows)(*((i%5-2)/8 for i in range(rows)))
    prepared = plan.prepare_weights(w)
    inputs = []
    for sign in (-1, 1):
        scales = [sign*(2*(t%8)-7)/64 for t in range(batch)]
        x = (C.c_float*(batch*cols))(*(s*v for s in scales for v in vector))
        skip = (C.c_float*(batch*rows))(*(sign*(i%7-3)/4 for i in range(batch*rows)))
        y = plan(x, prepared, bias, skip)
        for i, value in enumerate(y):
            t, r = divmod(i, rows)
            z = scales[t]*dots[r]+bias[r]+skip[i]
            ref = max(0., z) if plan.activation == 'RELU' else z/(1+math.exp(-z))
            if not math.isclose(value, ref, rel_tol=2e-6, abs_tol=1e-7):
                raise RuntimeError(f'wrong reference output at {i}')
        inputs.append((x, skip, bytes(y)))

    def measure(run):
        run(*inputs[-1][:2])
        elapsed = 0
        for i in range(repeats):
            x, skip, expected = inputs[i%2]
            start = time.perf_counter_ns()
            y = run(x, skip)
            elapsed += time.perf_counter_ns()-start
            if bytes(y) != expected:
                raise RuntimeError(f'wrong output at call {i}')
        return round(elapsed/repeats/1000, 3)

    # Alternate which mode runs first. Exclude tuning and setup, include
    # argument transfers, synchronization and one full readback per call.
    samples = {'one_shot': [], 'resident': []}
    out = (C.c_float*(rows*batch))()
    for trial in range(TRIALS):
        for mode in reversed(samples) if trial % 2 else samples:
            if mode == 'one_shot':
                us = measure(lambda x, skip: plan(x, prepared, bias, skip))
            else:
                with plan.resident(w, bias) as run:
                    us = measure(lambda x, skip: run(x, skip, out=out))
            samples[mode].append(us)
    for mode, times in samples.items():
        print(rows, cols, batch, plan.weights, plan.layout, plan.activation, plan.schedule, mode,
              repeats, statistics.median(times), *times, sep=',', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', type=int, nargs='+', default=[2048, 12288])
    parser.add_argument('--cols', type=int, default=2048)
    parser.add_argument('--batch', type=int, default=8)
    parser.add_argument('--weights', choices=('BF16', 'FP16'), default='BF16')
    parser.add_argument('--activation', choices=('RELU', 'SILU'), default='SILU')
    parser.add_argument('--packed', action='store_true')
    parser.add_argument('--repeats', type=int, default=16)
    args = parser.parse_args()
    if args.repeats < 2:
        parser.error('expected at least two calls to exercise changing inputs')
    print('rows,cols,batch,weights,layout,activation,schedule,mode,repeats,median_us,' +
          ','.join(f'us{i}' for i in range(TRIALS)))
    with tempfile.TemporaryDirectory() as d:
        for rows in args.rows:
            plan = compile_residual(rows, args.cols, args.batch, weights=args.weights, packed=args.packed,
                                    activation=args.activation, cache_dir=d)
            compare(plan, args.repeats)


if __name__ == '__main__':
    main()
