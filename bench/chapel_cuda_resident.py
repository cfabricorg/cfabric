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
from project_cuda import AutoGraph, Layer, TRIALS, compile_residual, reference_inputs, resident_chain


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


def report_graph_choices(layers, inputs, out, count, uses):
    """Use one set of timings for several expected call counts and check the results."""
    up, down = (layer.plan for layer in layers)
    for n in uses:
        with resident_chain(*layers, graph=AutoGraph(n)) as run:
            for args, expected in inputs:
                run.upload(*args)
                run.launch(count)
                if bytes(run.read(out)) != expected:
                    raise RuntimeError(f'wrong output for {n} expected calls')
            cost = run.comparison
            if cost is None:
                print(run.graph_fallback, file=sys.stderr)
                fields = ['']*6
            else:
                fields = [cost.cached, cost.capture_us, cost.first_launch_extra_us,
                          cost.min_graph_uses or '', cost.estimated_us['direct'],
                          round(cost.estimated_us['graph'], 6)]
            print(up.rows, up.cols, up.batch, up.weights, up.layout, up.activation,
                  up.schedule, down.schedule, count, n, 'graph' if run.graph else 'direct',
                  *fields, sep=',', flush=True)


def compare_chain(up, down, repeats, *, graph=False, graph_uses=None):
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
    if graph_uses is not None:
        return report_graph_choices(layers, inputs, out, repeats, graph_uses)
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
    parser.add_argument('--repeats', type=int, default=16)
    args = parser.parse_args()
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
    else:
        fields = 'mode,repeats,median_us,' + ','.join(f'us{i}' for i in range(TRIALS))
    print(f'rows,cols,batch,weights,layout,activation,{schedules},{fields}')
    with tempfile.TemporaryDirectory() as d:
        opts = dict(weights=args.weights, packed=args.packed, activation=args.activation, cache_dir=d)
        for rows in args.rows:
            plan = compile_residual(rows, args.cols, args.batch, use_residual=not chain, **opts)
            if chain:
                down = compile_residual(args.cols, rows, args.batch, **opts)
                compare_chain(plan, down, args.repeats, graph=args.graph, graph_uses=args.graph_uses)
            else:
                compare(plan, args.repeats)


if __name__ == '__main__':
    main()
