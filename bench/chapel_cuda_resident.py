#!/usr/bin/env python3
"""Time synchronous Chapel projections with changing inputs and reusable CUDA buffers."""
import argparse
from contextlib import contextmanager, nullcontext
import ctypes as C
import json
import math
from pathlib import Path
import statistics
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'examples/chapel'))
from project_cuda import (AutoGraph, Layer, ResidualProjection, TRIALS, compile_residual,
                          load_package, reference_inputs, resident_chain, save_package)


def measure(run, inputs, repeats):
    run(*inputs[-1][0])
    elapsed = 0
    for i in range(repeats):
        args, expected = inputs[i%2]
        start = time.perf_counter_ns()
        y = run(*args)
        elapsed += time.perf_counter_ns()-start
        if bytes(y) != expected:
            raise RuntimeError(f'wrong output at call {i}')
    return round(elapsed/repeats/1000, 3)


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
        inputs.append(((x, skip), bytes(y)))

    # Alternate which mode runs first. Exclude tuning and setup, include
    # argument transfers, synchronization and one full readback per call.
    samples = {'one_shot': [], 'resident': []}
    out = (C.c_float*(rows*batch))()
    for trial in range(TRIALS):
        for mode in reversed(samples) if trial % 2 else samples:
            if mode == 'one_shot':
                us = measure(lambda x, skip: plan(x, prepared, bias, skip), inputs, repeats)
            else:
                with plan.resident(w, bias) as run:
                    us = measure(lambda x, skip: run(x, skip, out=out), inputs, repeats)
            samples[mode].append(us)
    for mode, times in samples.items():
        print(rows, cols, batch, plan.weights, plan.layout, plan.activation, plan.schedule, mode,
              repeats, statistics.median(times), *times, sep=',', flush=True)


def measure_graph(layers, inputs, out, repeats):
    """Compare warmed chains both with changing inputs and with just one sync per batch."""
    samples = {'direct_call': [], 'graph_call': [], 'direct_launch': [], 'graph_launch': []}
    with resident_chain(*layers) as direct, resident_chain(*layers, graph=True) as graph:
        modes = [('direct', direct), ('graph', graph)]
        for trial in range(TRIALS):
            for name, run in modes:
                us = measure(lambda x: run(x, out=out), inputs, repeats)
                samples[name+'_call'].append(us)

            args, expected = inputs[trial%2]
            for name, run in modes:
                run.upload(*args)
                run.launch()
                start = time.perf_counter_ns()
                run.launch(count=repeats)
                elapsed = time.perf_counter_ns()-start
                if bytes(run.read(out)) != expected:
                    raise RuntimeError(f'wrong {name} result after {repeats} passes')
                samples[name+'_launch'].append(round(elapsed/repeats/1000, 3))
            modes.reverse()
    return samples


def calibrate_native(layers, inputs, cost, uses):
    """Measure the C launch loop against this exact Python graph profile."""
    data = [array for layer in layers for array in (layer.weights, layer.bias)]
    for (x,), expected in inputs:
        data.extend((x, expected))
    with tempfile.TemporaryDirectory() as d:
        path = Path(d)/'chain.json'
        save_package(path, *(layer.plan for layer in layers), graph=cost)
        result = subprocess.run([ROOT/'build/chapel_cuda_native', path, str(uses)],
                                input=b''.join(data), capture_output=True)
    if result.returncode:
        raise RuntimeError(f'native calibration failed: {result.stderr.decode().strip()}')
    samples = json.loads(result.stdout)
    threshold, replay = samples.pop('min_uses'), samples.pop('replay')
    calibrated = cost.with_native_samples(samples)
    if (calibrated.native_cost(uses).min_graph_uses or 0) != threshold or replay != (0 < threshold <= uses):
        raise RuntimeError('native graph selection disagrees with exported timings')
    return calibrated


def report_graph_choices(layers, inputs, out, count, policies, native):
    """Use one set of timings for several expected call counts and check the results."""
    up, down = (layer.plan for layer in layers)

    def report(runtime, uses, graph, cost, cached):
        fields = ['']*6 if cost is None else [
            cached, cost.capture_us, cost.first_launch_extra_us, cost.min_graph_uses or '',
            cost.estimated_us['direct'], round(cost.estimated_us['graph'], 6)]
        if native:
            fields.extend((runtime, cost.warm_graph_us if cost else ''))
        fields.extend((cost.graph_wins, cost.median_min_graph_uses or '') if cost else ('', ''))
        print(up.rows, up.cols, up.batch, up.weights, up.layout, up.activation,
              up.schedule, down.schedule, count, uses, 'graph' if graph else 'direct',
              *fields, sep=',', flush=True)

    for policy in policies:
        with resident_chain(*layers, graph=policy) as run:
            for args, expected in inputs:
                run.upload(*args)
                run.launch(count)
                if bytes(run.read(out)) != expected:
                    raise RuntimeError(f'wrong output for {policy.uses} expected calls')
            cost = run.comparison
            if run.graph_fallback:
                print(run.graph_fallback, file=sys.stderr)
            report('python', policy.uses, run.graph, cost, cost and cost.cached)
    if native:
        if cost is None:
            raise RuntimeError('native comparison requires a Python graph profile')
        cost = calibrate_native(layers, inputs, cost, max(p.uses for p in policies))
        for i, policy in enumerate(policies):
            estimate = cost.native_cost(policy.uses)
            threshold = estimate.min_graph_uses
            report('c', policy.uses, threshold is not None and policy.uses >= threshold, estimate, i > 0)
    return cost


def compare_chain(up, down, repeats, *, graph=False, policies=None, native=False):
    rows, cols, batch = up.rows, up.cols, up.batch
    vector, w1, _ = reference_inputs(rows, cols, up.weights)
    _, w2, _ = reference_inputs(cols, rows, down.weights)
    b1 = (C.c_float*rows)(*((i%5-2)/8 for i in range(rows)))
    b2 = (C.c_float*cols)(*((i%7-3)/4 for i in range(cols)))
    out = (C.c_float*(batch*cols))()
    inputs = []
    with up.resident(w1, b1) as first, down.resident(w2, b2) as second:
        for sign in (-1, 1):
            scales = [sign*(2*(t%8)-7)/64 for t in range(batch)]
            x = (C.c_float*(batch*cols))(*(s*v for s in scales for v in vector))
            inputs.append(((x,), bytes(second(first(x), x))))
    if inputs[0][1] == inputs[1][1]:
        raise RuntimeError('expected distinct outputs for the two inputs')

    layers = (Layer(up, w1, b1), Layer(down, w2, b2, skip_from='input'))
    if policies is not None:
        return report_graph_choices(layers, inputs, out, repeats, policies, native)
    if graph:
        samples = measure_graph(layers, inputs, out, repeats)
    else:
        # Separate calls also read and re-upload the hidden state and upload x again.
        hidden = (C.c_float*(batch*rows))()
        samples = {'separate': [], 'chain': []}
        for trial in range(TRIALS):
            for mode in reversed(samples) if trial % 2 else samples:
                if mode == 'separate':
                    with up.resident(w1, b1) as first, down.resident(w2, b2) as second:
                        us = measure(lambda x: second(first(x, out=hidden), x, out=out), inputs, repeats)
                else:
                    with resident_chain(*layers) as run:
                        us = measure(lambda x: run(x, out=out), inputs, repeats)
                samples[mode].append(us)
    for mode, times in samples.items():
        print(rows, cols, batch, up.weights, up.layout, up.activation, up.schedule, down.schedule,
              mode, repeats, statistics.median(times), *times, sep=',', flush=True)


@contextmanager
def profile_options(args, rows):
    """Publish a width's profiles only after both inputs pass verification."""
    if args.profiles_in:
        path = args.profiles_in/str(rows)
        policies = [AutoGraph(n, profile_in=path/'chain.json') for n in args.graph_uses]
        yield dict(profile_in=path/'up.json'), dict(profile_in=path/'down.json'), policies
    elif args.profiles_out:
        path = args.profiles_out/str(rows)
        path.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=path) as d:
            stage = Path(d)
            first, *others = args.graph_uses
            policies = [AutoGraph(first, profile_out=stage/'chain.json')]
            policies.extend(AutoGraph(n, profile_in=stage/'chain.json') for n in others)
            yield dict(profile_out=stage/'up.json'), dict(profile_out=stage/'down.json'), policies
            for name in ('up.json', 'down.json', 'chain.json'):
                (stage/name).replace(path/name)
    else:
        policies = [AutoGraph(n) for n in args.graph_uses] if args.graph_uses else None
        yield {}, {}, policies


def load_pair(args, rows):
    package = load_package(args.packages_in/f'{rows}.json')
    up, down = package.plans
    for plan, height, width, residual in ((up, rows, args.cols, False), (down, args.cols, rows, True)):
        if (not isinstance(plan, ResidualProjection) or not plan.use_bias or plan.use_residual != residual
                or (plan.rows, plan.cols, plan.batch) != (height, width, args.batch)
                or (plan.weights, plan.packed, plan.activation) != (args.weights, args.packed, args.activation)):
            raise ValueError('package does not match the requested two-layer benchmark')
    if package.graph_count != args.repeats:
        raise ValueError(f'expected package for {args.repeats} passes per call')
    return up, down, [package.graph(n) for n in args.graph_uses]


@contextmanager
def chain_plans(args, rows, opts):
    if args.packages_in:
        yield load_pair(args, rows)
    else:
        with profile_options(args, rows) as (up_opts, down_opts, policies):
            up = compile_residual(rows, args.cols, args.batch, use_residual=False, **opts, **up_opts)
            down = compile_residual(args.cols, rows, args.batch, **opts, **down_opts)
            yield up, down, policies


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', type=int, nargs='+', default=[2048, 12288])
    parser.add_argument('--cols', type=int, default=2048)
    parser.add_argument('--batch', type=int, default=8)
    parser.add_argument('--weights', choices=('BF16', 'FP16'), default='BF16')
    parser.add_argument('--activation', choices=('RELU', 'SILU'), default='SILU')
    parser.add_argument('--packed', action='store_true')
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument('--chain', action='store_true',
                       help='compare two resident calls with a cols → rows → cols chain and input residual')
    modes.add_argument('--graph', action='store_true',
                       help='compare direct and CUDA Graph launches of the same two-layer chain')
    modes.add_argument('--graph-uses', type=int, nargs='+', metavar='N',
                       help='estimate replay costs for N calls of --repeats passes each')
    parser.add_argument('--native', action='store_true',
                        help='also calibrate the native C runtime and export both timings with --packages-out')
    profiles = parser.add_mutually_exclusive_group()
    profiles.add_argument('--profiles-out', type=Path, metavar='DIR',
                          help='export both plan profiles and chain timings per hidden width')
    profiles.add_argument('--profiles-in', type=Path, metavar='DIR',
                          help='load matching plan and chain timings without tuning')
    profiles.add_argument('--packages-in', type=Path, metavar='DIR',
                          help='load compiled plans and graph timings without compiling or tuning')
    parser.add_argument('--packages-out', type=Path, metavar='DIR',
                        help='save one deployable JSON file per hidden width')
    parser.add_argument('--repeats', type=int, default=16)
    args = parser.parse_args()
    if args.packages_in and args.packages_out:
        if not args.native or args.packages_in.resolve() == args.packages_out.resolve():
            parser.error('use --native and distinct directories to recalibrate existing packages')
    if args.native:
        if not args.graph_uses or max(args.graph_uses) >= 2**64:
            parser.error('--native requires --graph-uses with 64-bit counts')
        if not (ROOT/'build/chapel_cuda_native').is_file():
            parser.error('run make build/chapel_cuda_native before using --native')
    if args.graph_uses is None and (args.profiles_in or args.profiles_out or args.packages_in or args.packages_out):
        parser.error('profile and package directories require --graph-uses')
    if args.graph_uses is not None:
        if args.repeats < 1 or min(args.graph_uses) < 1:
            parser.error('expected positive graph use and repeat counts')
    elif args.repeats < 2:
        parser.error('expected at least two calls to exercise changing inputs')
    chain = args.chain or args.graph or args.graph_uses is not None
    schedules = 'up_schedule,down_schedule' if chain else 'schedule'
    if args.graph_uses is not None:
        fields = ('count,uses,mode,cached,capture_us,first_launch_extra_us,min_graph_uses,'
                  'estimated_direct_us,estimated_graph_us')
        if args.native:
            fields += ',runtime,warm_graph_us'
        fields += ',graph_wins,median_min_graph_uses'
    else:
        fields = 'mode,repeats,median_us,' + ','.join(f'us{i}' for i in range(TRIALS))
    print(f'rows,cols,batch,weights,layout,activation,{schedules},{fields}')
    cache = nullcontext() if args.packages_in else tempfile.TemporaryDirectory()
    with cache as d:
        opts = dict(weights=args.weights, packed=args.packed, activation=args.activation, cache_dir=d)
        try:
            for rows in args.rows:
                if not chain:
                    compare(compile_residual(rows, args.cols, args.batch, **opts), args.repeats)
                    continue
                with chain_plans(args, rows, opts) as (up, down, policies):
                    cost = compare_chain(up, down, args.repeats, graph=args.graph, policies=policies,
                                         native=args.native)
                    if args.packages_out:
                        if cost is None:
                            raise RuntimeError('cannot package the chain without graph timings')
                        args.packages_out.mkdir(parents=True, exist_ok=True)
                        save_package(args.packages_out/f'{rows}.json', up, down, graph=cost)
        except (OSError, RuntimeError, ValueError) as error:
            parser.error(str(error))


if __name__ == '__main__':
    main()
