#!/usr/bin/env python3
"""Time and verify dynamic, fixed and fully unrolled Chapel vector projections."""
import argparse
import csv
from hashlib import sha256
import json
from pathlib import Path
import statistics
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT/'runtime/python'), str(ROOT/'tests/backends/gpu'), str(ROOT/'examples/chapel')]
from cfabric_cuda import Device
from project_cuda import LANES, THREADS, TRIALS, auto_schedule, compile_projection, measure_projections, vector_sources
from test_cuda_tiles import compile_ptx

SOURCE = ROOT/'examples/chapel/project.chpl'


def compare(gpu, rows, cols, fmt, repeats, cases):
    samples = measure_projections(gpu, cases, rows, cols, 'FP32', fmt, repeats)
    for name, ptx, threads, lanes in cases:
        times = [round(t / repeats / 1000, 3) for t in samples[f'{name}-{threads}']]
        print(rows, cols, fmt, name, threads, lanes, len(ptx), repeats,
              statistics.median(times), *times, sep=',', flush=True)


def compare_policies(gpu, plan, kernels, profile, run):
    """Retime the two decisions on the same inputs, independently of tuning."""
    snapshot = json.loads(profile.read_bytes())
    samples, key = snapshot['samples_ns'], snapshot['key']
    for mode in LANES:
        if sha256(kernels[mode].encode()).hexdigest() != key['ptx'][mode]:
            raise RuntimeError(f'{mode} PTX differs from the tuning profile')
    median = min(samples, key=lambda k: (statistics.median(samples[k]), k))
    paired = f'{plan.schedule}-{plan.threads}'
    choice = plan.comparison
    cases = [('auto', kernels['auto'], 128, LANES[choice.auto_schedule])]
    # When both policies select the same launch, give them the same timing.
    for name in dict.fromkeys((median, paired)):
        mode, size = name.split('-')
        cases.append((mode, kernels[mode], int(size), LANES[mode]))
    fresh = measure_projections(gpu, cases, plan.rows, plan.cols, plan.features, plan.weights, key['repeats'])
    row = dict(run=run, rows=plan.rows, cols=plan.cols, weights=plan.weights, repeats=key['repeats'],
               auto_schedule=choice.auto_schedule, median=median, paired=paired,
               thread_block=choice.threads['thread'], warp_block=choice.threads['warp'],
               thread_wins=choice.schedule_wins['thread'], warp_wins=choice.schedule_wins['warp'])
    for name, wins in choice.block_wins.items():
        row[name.replace('-', '_')+'_wins'] = wins
    for name in sorted(samples):
        for i, t in enumerate(samples[name]):
            row[f'{name.replace("-", "_")}_ns{i}'] = t
    for policy, name in (('auto', 'auto-128'), ('median', median), ('paired', paired)):
        for i, t in enumerate(fresh[name]):
            row[f'fresh_{policy}_ns{i}'] = t
    return row


def compare_specializations(gpu, plan, cache, profile, run):
    """Retime the selected block size and mapping for every available bound."""
    snapshot = json.loads(profile.read_bytes())
    samples, key = snapshot['samples_ns'], snapshot['key']
    choice = plan.comparison
    sources = vector_sources(plan.cols)
    flags = ['--gpu-auto-loop', '--gpu-cache='+str(cache/'ptx'),
             '-sinputFormat='+plan.features, '-sweightFormat='+plan.weights]
    cases = []
    for kind, name in choice.candidates.items():
        kernel, size = name.rsplit('-', 1)
        ptx = compile_ptx(profile.with_suffix('.ptx'), SOURCE, *flags, *sources[kernel])
        if sha256(ptx.encode()).hexdigest() != key['ptx'][kernel]:
            raise RuntimeError(f'{kernel} PTX differs from the tuning profile')
        cases.append((kernel, ptx, int(size), LANES[kernel.rsplit('-', 1)[-1]]))
    fresh = measure_projections(gpu, cases, plan.rows, plan.cols, plan.features, plan.weights, key['repeats'])
    row = dict(run=run, rows=plan.rows, cols=plan.cols, weights=plan.weights, repeats=key['repeats'],
               specialization=plan.specialization, schedule=plan.schedule, threads=plan.threads)
    for kind in ('dynamic', 'fixed', 'unrolled'):
        name = choice.candidates.get(kind)
        row[kind] = name
        if kind != 'dynamic':
            row[kind+'_wins'] = choice.specialization_wins.get(kind)
        row['fresh_'+kind+'_us'] = statistics.median(fresh[name])/key['repeats']/1000 if name else None
        for i in range(TRIALS):
            row[f'fresh_{kind}_ns{i}'] = fresh[name][i] if name else None
    # Keep one CSV schema across the unrolling cutoff.
    for kernel in vector_sources(1):
        for size in THREADS:
            times = samples.get(f'{kernel}-{size}')
            for i in range(TRIALS):
                row[f'{kernel.replace("-", "_")}_{size}_ns{i}'] = times[i] if times else None
    return row


def policy_report(gpu, args, tmp):
    """Keep the original tuning trials for each shape across fresh sweeps."""
    cache = args.cache_dir or tmp/'tuning'
    kernels = {}
    if args.compare_policies:
        for fmt in args.weights:
            flags = ['--gpu-auto-loop', '-sweightFormat=' + fmt, '--gpu-cache=' + str(cache/'ptx')]
            kernels[fmt] = {s: compile_ptx(tmp/f'{fmt}-{s}.ptx', SOURCE, *flags, '--gpu-schedule=' + s)
                            for s in ('warp', 'thread', 'auto')}
    writer = None
    for run in range(1, args.runs+1):
        for fmt in args.weights:
            for cols in args.cols:
                # Another process can retune the shared cache between sweeps.
                profile = tmp/f'{fmt}-{cols}.json'
                plan = compile_projection(args.rows, cols, weights=fmt, repeats=args.repeats,
                                          cache_dir=cache, specialize=args.compare_specializations,
                                          profile_out=profile if run == 1 else None,
                                          profile_in=profile if run > 1 else None)
                if args.compare_specializations:
                    row = compare_specializations(gpu, plan, cache, profile, run)
                else:
                    row = compare_policies(gpu, plan, kernels[fmt], profile, run)
                if writer is None:
                    writer = csv.DictWriter(sys.stdout, fieldnames=list(row), lineterminator='\n')
                    writer.writeheader()
                writer.writerow(row)
                sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', type=int, default=16384)
    parser.add_argument('--cols', type=int, nargs='+', default=[4, 8, 16, 32, 64, 128])
    parser.add_argument('--weights', choices=['FP32', 'FP16', 'BF16'], nargs='+',
                        default=['FP32', 'FP16', 'BF16'])
    parser.add_argument('--repeats', type=int, default=256)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--schedules', action='store_true',
                       help='compare auto, thread and warp on the same runtime widths')
    modes.add_argument('--autotune', action='store_true',
                       help='compare a measured schedule to auto using fresh timing samples')
    modes.add_argument('--compare-policies', action='store_true',
                       help='retime auto, median-only and paired choices and report raw batch times')
    modes.add_argument('--compare-specializations', action='store_true',
                       help='retime tuned dynamic, fixed and unrolled vectors on fresh trials')
    parser.add_argument('--runs', type=int, default=1, help='fresh sweeps for either comparison mode')
    parser.add_argument('--cache-dir', type=Path, help='reuse compiled PTX and tuning profiles across runs')
    args = parser.parse_args()
    if not 0 < args.rows < 2**31 or any(c < 1 or c > 4096 for c in args.cols) or args.repeats < 1:
        parser.error('expected positive int32 rows, widths in 1..4096 and positive repeats')
    comparison = args.compare_policies or args.compare_specializations
    if args.runs < 1 or (args.runs != 1 and not comparison):
        parser.error('expected a positive --runs count with a comparison mode')
    gpu = Device()
    with tempfile.TemporaryDirectory() as d:
        if comparison:
            return policy_report(gpu, args, Path(d))
        print('rows,cols,weights,kernel,threads,lanes_per_row,ptx_bytes,repeats,median_us,' +
              ','.join(f'us{i}' for i in range(TRIALS)))
        for fmt in args.weights:
            flags = ['--gpu-auto-loop', '-sweightFormat=' + fmt]
            if args.cache_dir:
                flags.append('--gpu-cache=' + str(args.cache_dir))
            if args.schedules or args.autotune:
                # The auto kernel takes runtime widths. Only its launch
                # grid follows the expected policy here.
                schedules = ('auto',) if args.autotune else ('warp', 'thread', 'auto')
                kernels = {s: compile_ptx(Path(d)/f'{s}.ptx', SOURCE, *flags, '--gpu-schedule=' + s)
                           for s in schedules}
                for cols in args.cols:
                    lanes = LANES[auto_schedule(cols, fmt, args.rows)]
                    if args.autotune:
                        plan = compile_projection(args.rows, cols, weights=fmt, repeats=args.repeats,
                                                  cache_dir=args.cache_dir or Path(d)/'tuning')
                        label = plan.comparison.candidates[plan.specialization].rsplit('-', 1)[0]
                        cases = [('tuned_' + label, plan.ptx, plan.threads, LANES[plan.schedule])]
                    else:
                        cases = [('warp', kernels['warp'], 128, 32), ('thread', kernels['thread'], 128, 1)]
                    cases.append(('auto', kernels['auto'], 128, lanes))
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
