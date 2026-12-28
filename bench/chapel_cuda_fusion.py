#!/usr/bin/env python3
"""Compare a fused Chapel projection with a second, in-place CUDA activation."""
import argparse
import ctypes as C
import math
from pathlib import Path
import statistics
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
EXAMPLES = ROOT/'examples/chapel'
sys.path[:0] = [str(ROOT/'runtime/python'), str(ROOT/'tests/backends/gpu'), str(EXAMPLES)]
from cfabric_cuda import Device
from project_cuda import TRIALS, reference_inputs
from test_cuda_tiles import compile_ptx

BATCH = 8
INPLACE = """
    use CTypes;
    use Activations;
    export proc apply(y: c_ptr(real(32)), n: int(32)) {
        forall i in 0..<n {
            const z = y[i];
            y[i] = activate(z);
        }
    }
"""


def compare(gpu, rows, cols, repeats, pack, projection, activations):
    # Scaling by small multiples of 1/64 keeps every product exact in BF16.
    vector, w, dots = reference_inputs(rows, cols, 'BF16')
    dots = (C.c_float*rows).from_buffer_copy(dots)
    scales = [(2*t-7)/64 for t in range(BATCH)]
    x = (C.c_float*(BATCH*cols))(*(s*v for s in scales for v in vector))
    if pack:
        packed = (C.c_uint16*(((rows+15)//16)*16*cols))()
        gpu.run(pack, [w, packed], [(0, 0), (1, 0), rows, cols], (len(packed)+1023)//1024, 128,
                readback=[1])
        w = packed
    n = rows*BATCH
    bias = (C.c_float*rows)(*((i%9-4)/8 for i in range(rows)))
    skip = (C.c_float*n)(*((i%13-6)/4 for i in range(n)))
    y = (C.c_float*n)()
    z = [s*dots[r]+bias[r]+skip[t*rows+r] for t, s in enumerate(scales) for r in range(rows)]
    slots = [(0, 0), (1, 0), (2, 0), (3, 0), (4, 0), rows, cols, BATCH]

    def project(ptx):
        return ptx, slots, (rows+63)//64, 128

    def measure(launch):
        launch(repeats)
        start = time.perf_counter_ns()
        launch(repeats)
        times.append(round((time.perf_counter_ns()-start)/1000/repeats, 3))

    for kind, (fused, apply) in activations.items():
        cases = [('fused', [project(fused)]),
                 ('separate', [project(projection), (apply, [(4, 0), n], (n+127)//128, 128)])]
        samples = {name: [] for name, _ in cases}
        expected = None
        for trial in range(TRIALS):
            order = reversed(cases) if trial % 2 else cases
            for name, steps in order:
                times = samples[name]
                C.memset(y, 255, C.sizeof(y))
                gpu.run_sequence(steps, [x, w, bias, skip, y], measure, readback=[4])
                if expected is None:
                    for i, v in enumerate(z):
                        ref = max(v, 0.) if kind == 'RELU' else v/(1+math.exp(-v))
                        if not math.isclose(y[i], ref, rel_tol=2e-6, abs_tol=1e-7):
                            raise RuntimeError(f'{kind} at {i} got {y[i]}, expected {ref}')
                    expected = bytes(y)
                elif bytes(y) != expected:
                    raise RuntimeError(f'{kind} {name} mismatch at {rows}x{cols}')
        for name, times in samples.items():
            print(rows, cols, BATCH, 'packed' if pack else 'row_major', kind, name, repeats,
                  statistics.median(times), *times, sep=',', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', type=int, nargs='+', default=[2048, 12288])
    parser.add_argument('--cols', type=int, nargs='+', default=[128, 512, 2048])
    parser.add_argument('--repeats', type=int, default=64)
    parser.add_argument('--packed', action='store_true', help='pack weights before timing')
    args = parser.parse_args()
    if args.repeats < 1 or min(args.rows) < 1 or any(k < 1 or k % 16 for k in args.cols):
        parser.error('expected positive rows and repeats, and cols a positive multiple of 16')
    if max(args.rows + [BATCH])*max(args.cols) >= 2**31:
        parser.error('matrix indices must fit in int32')
    gpu = Device()
    if gpu.sm < 80:
        parser.error('requires sm_80 or later')
    with tempfile.TemporaryDirectory() as d:
        tmp = Path(d)
        pack = compile_ptx(tmp/'pack.ptx', ROOT/'examples/gpu/pack_mma.c') if args.packed else None
        flags = ['--gpu-auto-loop', '--gpu-tensor-cores=packed' if pack else '--gpu-tensor-cores']
        src = EXAMPLES/'project_residual.chpl'
        projection = compile_ptx(tmp/'projection.ptx', src, *flags)
        activations = {}
        for kind in ('RELU', 'SILU'):
            flag = '-sactivation=' + kind
            fused = compile_ptx(tmp/f'fused-{kind}.ptx', src, *flags, flag)
            apply = compile_ptx(tmp/f'apply-{kind}.ptx', INPLACE, '--gpu-auto-loop',
                                '--lang=chapel', '-M', EXAMPLES, flag)
            activations[kind] = fused, apply
        print('rows,cols,batch,layout,activation,kernel,repeats,median_us,' +
              ','.join(f'us{i}' for i in range(TRIALS)))
        for rows in args.rows:
            for cols in args.cols:
                compare(gpu, rows, cols, args.repeats, pack, projection, activations)


if __name__ == '__main__':
    main()
