#!/usr/bin/env python3
"""Compare a fused Chapel projection with a second, in-place CUDA activation."""
import argparse
import csv
from itertools import product
import json
from pathlib import Path
import statistics
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
EXAMPLES = ROOT/'examples/chapel'
sys.path[:0] = [str(ROOT/'runtime/python'), str(ROOT/'tests/backends/gpu'), str(EXAMPLES)]
from cfabric_cuda import Device
from project_cuda import LAYOUT_SAMPLES, TRIALS, compile_residual, fusion_sources, measure_fusion
from test_cuda_tiles import compile_ptx

BATCH = 8


def layout_row(run, plan):
    """Keep exact batch times so decisions can be checked at any reuse count."""
    cost = plan.comparison
    profile = json.loads(plan.profile_path.read_bytes())
    row = dict(run=run, rows=plan.rows, cols=plan.cols, batch=plan.batch, weights=plan.weights,
               activation=plan.activation, repeats=profile['key']['repeats'], weight_uses=cost.weight_uses,
               layout=plan.layout, schedule=plan.schedule, separate_wins=plan.separate_wins,
               row_major_schedule=cost.schedules['row_major'], packed_schedule=cost.schedules['packed'],
               packed_wins=cost.packed_wins, median_min_packed_uses=cost.median_min_packed_uses,
               min_packed_uses=cost.min_packed_uses)
    for name in sorted(LAYOUT_SAMPLES):
        for i, t in enumerate(profile['samples_ns'][name]):
            row[f'{name.replace("-", "_")}_ns{i}'] = t
    return row


def report_layouts(args, tmp):
    writer = None
    cases = product(range(1, args.runs+1), args.rows, args.cols, ('RELU', 'SILU'))
    for run, rows, cols, kind in cases:
        for i, uses in enumerate(args.weight_uses):
            plan = compile_residual(rows, cols, BATCH, activation=kind, weight_uses=uses,
                                    cache_dir=tmp, repeats=args.repeats, retune=i == 0)
            row = layout_row(run, plan)
            if writer is None:
                writer = csv.DictWriter(sys.stdout, fieldnames=list(row), lineterminator='\n')
                writer.writeheader()
            writer.writerow(row)
            sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', type=int, nargs='+', default=[2048, 12288])
    parser.add_argument('--cols', type=int, nargs='+', default=[128, 512, 2048])
    parser.add_argument('--repeats', type=int, default=64)
    layouts = parser.add_mutually_exclusive_group()
    layouts.add_argument('--packed', action='store_true', help='pack weights before timing')
    layouts.add_argument('--compare-layouts', action='store_true', help='time both layouts and the packer')
    layouts.add_argument('--weight-uses', type=int, nargs='+', metavar='N',
                         help='report layout choices for N uses of the same matrix, sharing trials')
    parser.add_argument('--runs', type=int, default=1, help='independent sweeps for --weight-uses')
    args = parser.parse_args()
    if args.runs < 1 or (args.runs != 1 and not args.weight_uses):
        parser.error('expected a positive --runs count with --weight-uses')
    if args.weight_uses and min(args.weight_uses) < 1:
        parser.error('expected positive weight use counts')
    if args.repeats < 1 or min(args.rows) < 1 or any(k < 1 or k % 16 for k in args.cols):
        parser.error('expected positive rows and repeats, and cols a positive multiple of 16')
    if max(args.rows + [BATCH])*max(args.cols) >= 2**31:
        parser.error('matrix indices must fit in int32')
    gpu = Device()
    if gpu.sm < 80:
        parser.error('requires sm_80 or later')
    with tempfile.TemporaryDirectory() as d:
        tmp = Path(d)
        if args.weight_uses:
            return report_layouts(args, tmp)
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
