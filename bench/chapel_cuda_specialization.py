#!/usr/bin/env python3
"""Time and verify dynamic, fixed and fully unrolled Chapel vector projections."""
import argparse
from pathlib import Path
import statistics
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT/'runtime/python'), str(ROOT/'tests/backends/gpu'), str(ROOT/'examples/chapel')]
from cfabric_cuda import Device
from project_cuda import TRIALS, measure_projections
from test_cuda_tiles import compile_ptx

SOURCE = ROOT/'examples/chapel/project.chpl'


def compare(gpu, rows, cols, fmt, repeats, cases):
    samples = measure_projections(gpu, cases, rows, cols, 'FP32', fmt, repeats)
    for name, ptx, threads, lanes in cases:
        times = [round(t / repeats / 1000, 3) for t in samples[f'{name}-{threads}']]
        print(rows, cols, fmt, name, threads, lanes, len(ptx), repeats,
              statistics.median(times), *times, sep=',', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', type=int, default=16384)
    parser.add_argument('--cols', type=int, nargs='+', default=[4, 8, 16, 32, 64, 128])
    parser.add_argument('--weights', choices=['FP32', 'FP16', 'BF16'], nargs='+',
                        default=['FP32', 'FP16', 'BF16'])
    parser.add_argument('--repeats', type=int, default=256)
    parser.add_argument('--schedules', action='store_true',
                        help='compare auto, thread and warp on the same runtime widths')
    parser.add_argument('--cache-dir', type=Path, help='reuse compiled PTX across runs')
    args = parser.parse_args()
    if not 0 < args.rows < 2**31 or any(c < 1 or c > 4096 for c in args.cols) or args.repeats < 1:
        parser.error('expected positive int32 rows, widths in 1..4096 and positive repeats')
    gpu = Device()
    print('rows,cols,weights,kernel,threads,lanes_per_row,ptx_bytes,repeats,median_us,' +
          ','.join(f'us{i}' for i in range(TRIALS)))
    with tempfile.TemporaryDirectory() as d:
        for fmt in args.weights:
            flags = ['--gpu-auto-loop', '-sweightFormat=' + fmt]
            if args.cache_dir:
                flags.append('--gpu-cache=' + str(args.cache_dir))
            if args.schedules:
                # All three kernels take runtime widths. Only grid sizing
                # follows the expected policy here, the PTX chooses the path.
                kernels = {s: compile_ptx(Path(d)/f'{s}.ptx', SOURCE, *flags, '--gpu-schedule=' + s)
                           for s in ('warp', 'thread', 'auto')}
                for cols in args.cols:
                    lanes = 1 if cols <= (16 if fmt == 'FP32' else 32) else 32
                    cases = [('warp', kernels['warp'], 128, 32), ('thread', kernels['thread'], 128, 1),
                             ('auto', kernels['auto'], 128, lanes)]
                    compare(gpu, args.rows, cols, fmt, args.repeats, cases)
                continue
            dynamic = compile_ptx(Path(d)/'dynamic.ptx', SOURCE, *flags)
            for cols in args.cols:
                opts = [*flags, f'-sfixedCols={cols}']
                fixed = compile_ptx(Path(d)/'fixed.ptx', SOURCE, *opts)
                unrolled = compile_ptx(Path(d)/'unrolled.ptx', SOURCE, *opts, '-sunroll')
                # A partial warp selects the reduction's single-thread fallback.
                # Compare both single-thread variants at 127 to hold the schedule fixed.
                cases = [('dynamic', dynamic, 128, 32), ('fixed', fixed, 128, 32),
                         ('unrolled', unrolled, 128, 1),
                         ('fixed', fixed, 127, 1), ('unrolled', unrolled, 127, 1)]
                compare(gpu, args.rows, cols, fmt, args.repeats, cases)


if __name__ == '__main__':
    main()
