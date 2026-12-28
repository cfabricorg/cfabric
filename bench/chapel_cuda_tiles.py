#!/usr/bin/env python3
"""Compare CUDA BF16 tile layouts on the same integral data. No SDK needed."""
import argparse
import ctypes as C
from pathlib import Path
import statistics
import struct
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'tests/backends/gpu'))
from test_cuda_tiles import Device, check, compile_ptx

K = 2048
BATCH = 8


def timer(name, rows, repeats):
    def measure(launch):
        # Exclude allocation, upload, download, JIT and GPU clock ramp-up.
        launch(repeats)
        samples = []
        for _ in range(7):
            start = time.perf_counter_ns()
            launch(repeats)
            samples.append(round((time.perf_counter_ns()-start)/1000/repeats, 2))
        print(rows, name, repeats, statistics.median(samples), *samples, sep=',', flush=True)
    return measure


def compare(gpu, rows, pack, kernels):
    # Repeat 16 different weight rows. All products and partial sums fit
    # exactly in FP32, even with different reduction trees.
    w = (C.c_uint16*(rows*K))()
    tile = [(i*13+i//K*3) % 17-8 for i in range(16*K)]
    bits = b''.join(struct.pack('<f', v)[2:] for v in tile)
    for i in range(0, rows, 16):
        C.memmove(C.byref(w, 2*i*K), bits, 2*min(16, rows-i)*K)
    packed = (C.c_uint16*(((rows+15)//16)*16*K))()
    x = (C.c_float*(K*BATCH))(*(i % 5-2 for i in range(K*BATCH)))
    y = (C.c_float*(rows*BATCH))()
    ref = []
    for t in range(BATCH):
        first = [sum(x[t*K+j]*tile[r*K+j] for j in range(K)) for r in range(16)]
        ref.append((struct.pack('<16f', *first)*((rows+15)//16))[:4*rows])
    expected = b''.join(ref)
    reps = 3 if rows > 16384 else 24
    gpu.run(pack, [w, packed], [(0, 0), (1, 0), rows, K], (len(packed)+1023)//1024, 128,
            timer('pack', rows, reps), [1])
    for name in [*kernels, *reversed(kernels)]:
        C.memset(y, 255, C.sizeof(y))
        baseline = name == 'prefill8'
        stride = 4 if baseline else 64
        inputs = [(1, 0), (0, 0)] if baseline else [(0, 0), (1, 0)]
        slots = inputs+[(2, 0), rows, K]
        if not baseline:
            slots.append(BATCH)
        gpu.run(kernels[name], [x, packed if name == 'packed' else w, y],
                slots, (rows+stride-1)//stride, 128, timer(name, rows, reps), [2])
        if bytes(y) != expected:
            raise RuntimeError(f'{name} projection mismatch at {rows} rows')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', nargs='+', type=int, default=[2048, 12288])
    parser.add_argument('--prefill8', type=Path, help='optional CFLLM build/prefill8.ptx')
    args = parser.parse_args()
    if any(n <= 0 or n > 2**31//K-1 for n in args.rows):
        parser.error('rows must be positive and rows * 2048 must fit in int32')
    cu = C.CDLL('libcuda.so.1')
    check(cu.cuInit(0))
    gpu = Device(cu)
    if gpu.sm < 80:
        parser.error('requires sm_80 or later')
    with tempfile.TemporaryDirectory() as d:
        pack = compile_ptx(Path(d)/'pack.ptx', ROOT/'examples/gpu/pack_mma.c')
        kernels = {}
        if args.prefill8:
            kernels['prefill8'] = args.prefill8.read_text()
        for name, flag in [('row_major', '--gpu-tensor-cores'),
                           ('packed', '--gpu-tensor-cores=packed')]:
            kernels[name] = compile_ptx(Path(d)/f'{name}.ptx',
                                        ROOT/'examples/chapel/project_batch.chpl',
                                        '--gpu-auto-loop', flag)
        print('rows,kernel,repeats,median_us,'+','.join(f'us{i}' for i in range(7)))
        for rows in args.rows:
            compare(gpu, rows, pack, kernels)


if __name__ == '__main__':
    main()
