#!/usr/bin/env python3
"""Compare a fused Chapel projection with a second, in-place CUDA activation."""
import argparse
from pathlib import Path
import statistics
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
EXAMPLES = ROOT/'examples/chapel'
sys.path[:0] = [str(ROOT/'runtime/python'), str(ROOT/'tests/backends/gpu'), str(EXAMPLES)]
from cfabric_cuda import Device
from project_cuda import TRIALS, fusion_sources, measure_fusion
from test_cuda_tiles import compile_ptx

BATCH = 8


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', type=int, nargs='+', default=[2048, 12288])
    parser.add_argument('--cols', type=int, nargs='+', default=[128, 512, 2048])
    parser.add_argument('--repeats', type=int, default=64)
    layouts = parser.add_mutually_exclusive_group()
    layouts.add_argument('--packed', action='store_true', help='pack weights before timing')
    layouts.add_argument('--compare-layouts', action='store_true', help='time both layouts and the packer')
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
        layout = 'auto' if args.compare_layouts else 'packed' if args.packed else 'row_major'
        activations = {}
        for kind in ('RELU', 'SILU'):
            activations[kind] = {name: compile_ptx(tmp/f'{kind}-{name}.ptx', src, *flags)
                                 for name, src, flags in fusion_sources(kind, 'BF16', layout)}
        print('rows,cols,batch,layout,activation,kernel,repeats,median_us,' +
              ','.join(f'us{i}' for i in range(TRIALS)))
        for rows in args.rows:
            for cols in args.cols:
                for kind, kernels in activations.items():
                    samples = measure_fusion(gpu, kernels, rows, cols, BATCH, 'BF16', kind, args.repeats)
                    for name, ns in samples.items():
                        times = [round(t/1000/args.repeats, 3) for t in ns]
                        mode, _, kernel = name.rpartition('-')
                        if not mode:
                            mode = 'packed' if name == 'pack' else layout
                        print(rows, cols, BATCH, mode, kind, kernel,
                              args.repeats, statistics.median(times), *times, sep=',', flush=True)


if __name__ == '__main__':
    main()
