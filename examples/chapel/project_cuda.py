#!/usr/bin/env python3
"""Tune the Chapel vector projection for a CUDA device and an exact shape."""
import argparse
import ctypes as C
from dataclasses import dataclass, field
from hashlib import sha256
import json
import math
import os
from pathlib import Path
import statistics
import struct
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT/'runtime/python'))
from cfabric_cuda import Device

TYPES = {'FP32': C.c_float, 'FP16': C.c_uint16, 'BF16': C.c_uint16}
LANES = {'thread': 1, 'warp': 32}
THREADS = (64, 128, 256)
TRIALS = 7
MATRIX_THREADS = 128


def _encode(values, fmt):
    if fmt == 'BF16':
        return b''.join(struct.pack('<f', v)[2:] for v in values)
    return struct.pack('<' + str(len(values)) + ('f' if fmt == 'FP32' else 'e'), *values)


def reference_inputs(rows, cols, weights, features='FP32'):
    """Small integral products give exact FP32 sums with either reduction tree."""
    vector = [i % 7 - 3 for i in range(cols)]
    tile = [(i*13 + i//cols*3) % 17 - 8 for i in range(16*cols)]
    ref = [sum(vector[i]*tile[r*cols+i] for i in range(cols)) for r in range(16)]
    x = (TYPES[features]*cols).from_buffer_copy(_encode(vector, features))
    w = (TYPES[weights]*(rows*cols))()
    bits = _encode(tile, weights)
    for offset in range(0, C.sizeof(w), len(bits)):
        C.memmove(C.byref(w, offset), bits, min(len(bits), C.sizeof(w)-offset))
    return x, w, (struct.pack('<16f', *ref)*((rows+15)//16))[:rows*4]


def _blocks(rows, lanes, threads):
    return (rows*lanes + threads-1)//threads


def _slots(rows, cols):
    return [(0, 0), (1, 0), (2, 0), rows, cols]


@dataclass(frozen=True)
class Projection:
    gpu: Device
    rows: int
    cols: int
    features: str
    weights: str
    schedule: str
    threads: int
    ptx: str = field(repr=False)
    median_us: dict
    cached: bool
    profile_path: Path

    @property
    def blocks(self):
        return _blocks(self.rows, LANES[self.schedule], self.threads)

    def __call__(self, x, w):
        """Accept flat ctypes arrays with packed uint16 bits for 16-bit formats."""
        for value, fmt, count in ((x, self.features, self.cols),
                                  (w, self.weights, self.rows*self.cols)):
            if not isinstance(value, TYPES[fmt]*count):
                raise TypeError(f'expected a ctypes array of {count} {fmt} elements')
        y = (C.c_float*self.rows)()
        self.gpu.run(self.ptx, [x, w, y], _slots(self.rows, self.cols),
                     self.blocks, self.threads, readback=[2])
        return y


def _measure(gpu, cases, buffers, repeats, verify):
    """Time whole launch sequences with a shared final output buffer."""
    names = list(cases)
    samples = {name: [] for name in names}
    y = buffers[-1]

    def measure(launch):
        launch(repeats)
        start = time.perf_counter_ns()
        launch(repeats)
        times.append(time.perf_counter_ns() - start)

    # Rotate first place. Driver JIT, allocation, transfers and result
    # checks stay outside the timed batch, which synchronizes only once.
    for trial in range(TRIALS):
        shift = trial % len(names)
        for name in names[shift:] + names[:shift]:
            times = samples[name]
            C.memset(y, 255, C.sizeof(y))
            gpu.run_sequence(cases[name], buffers, measure, readback=[len(buffers)-1])
            if not verify(y):
                raise RuntimeError(f'incorrect {name} projection')
    return samples


def measure_projections(gpu, cases, rows, cols, features, weights, repeats):
    """Return seven verified batch times in nanoseconds per kernel and block size."""
    x, w, expected = reference_inputs(rows, cols, weights, features)
    steps = {f'{s}-{t}': [(ptx, _slots(rows, cols), _blocks(rows, lanes, t), t)]
             for s, ptx, t, lanes in cases}
    return _measure(gpu, steps, [x, w, (C.c_float*rows)()], repeats, lambda y: bytes(y) == expected)


def _weight_count(rows, cols, packed):
    return ((rows+15)//16)*((cols+15)//16)*256 if packed else rows*cols


def _prepare_weights(gpu, pack, w, rows, cols):
    if not isinstance(w, C.c_uint16*(rows*cols)):
        raise TypeError(f'expected {rows*cols} row-major uint16 weights')
    if not pack:
        return w
    packed = (C.c_uint16*_weight_count(rows, cols, True))()
    gpu.run(pack, [w, packed], [(0, 0), (1, 0), rows, cols], (len(packed)+1023)//1024, 128,
            readback=[1])
    return packed


def _residual_steps(rows, cols, batch, projection, apply=None):
    slots = [(0, 0), (1, 0), (2, 0), (3, 0), (4, 0), rows, cols, batch]
    # Each projection warp owns 16 rows. The activation uses one thread per output.
    steps = [(projection, slots, _blocks(rows, 2, MATRIX_THREADS), MATRIX_THREADS)]
    if apply:
        n = rows*batch
        steps.append((apply, [(4, 0), n], _blocks(n, 1, MATRIX_THREADS), MATRIX_THREADS))
    return steps


def measure_fusion(gpu, kernels, rows, cols, batch, weights, activation, repeats,
                   use_bias=True, use_residual=True):
    """Check both activation paths against the CPU and each other before caching."""
    vector, w, dots = reference_inputs(rows, cols, weights)
    dots = (C.c_float*rows).from_buffer_copy(dots)
    w = _prepare_weights(gpu, kernels.get('pack'), w, rows, cols)
    # Keep inputs exactly representable in both BF16 and FP16 for any batch.
    scales = [(2*(t % 8)-7)/64 for t in range(batch)]
    x = (C.c_float*(batch*cols))(*(s*v for s in scales for v in vector))
    n = rows*batch
    bias = (C.c_float*rows)(*((i%9-4)/8 for i in range(rows)))
    skip = (C.c_float*n)(*((i%13-6)/4 for i in range(n)))
    expected = None

    def verify(y):
        nonlocal expected
        if expected is None:
            for i, value in enumerate(y):
                t, r = divmod(i, rows)
                z = scales[t]*dots[r]
                if use_bias:
                    z += bias[r]
                if use_residual:
                    z += skip[i]
                ref = max(z, 0.) if activation == 'RELU' else z/(1+math.exp(-z))
                if not math.isclose(value, ref, rel_tol=2e-6, abs_tol=1e-7):
                    return False
            expected = bytes(y)
        return bytes(y) == expected

    cases = {'fused': _residual_steps(rows, cols, batch, kernels['fused']),
             'separate': _residual_steps(rows, cols, batch, kernels['projection'], kernels['apply'])}
    return _measure(gpu, cases, [x, w, bias, skip, (C.c_float*n)()], repeats, verify)


def _digest(obj):
    return sha256(json.dumps(obj, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def _load(path, key):
    try:
        record = json.loads(path.read_text())
        samples = record['samples_ns']
        if record['key'] != key or record['checksum'] != _digest([key, samples]):
            return None
        if not isinstance(samples, dict) or set(samples) != {f'{s}-{t}' for s in LANES for t in THREADS}:
            return None
        for times in samples.values():
            if not isinstance(times, list) or len(times) != TRIALS:
                return None
            if not all(type(v) is int and 0 < v < 2**63 for v in times):
                return None
        return samples
    except (OSError, ValueError, TypeError, KeyError):
        return None


def _save(path, key, samples):
    record = dict(key=key, samples_ns=samples, checksum=_digest([key, samples]))
    out = tempfile.NamedTemporaryFile('w', dir=path.parent, delete=False)
    temp = Path(out.name)
    try:
        with out:
            json.dump(record, out, sort_keys=True, indent=2)
            out.write('\n')
        temp.replace(path)
    finally:
        temp.unlink(missing_ok=True)


def compile_projection(rows, cols, *, features='FP32', weights='FP32', device=0,
                       cache_dir=None, retune=False, repeats=64, compiler=ROOT/'cfabric',
                       profile_out=None):
    """Time six configurations on first use and return the fastest verified projection."""
    if any(type(n) is not int or not 0 < n < 2**31 for n in (rows, cols, repeats)):
        raise ValueError('rows, cols and repeats must be positive int32 values')
    if features not in TYPES or weights not in TYPES:
        raise ValueError('expected FP32, FP16 or BF16 storage')
    gpu = Device(ordinal=device)
    if cache_dir is None:
        cache_dir = Path(os.environ.get('XDG_CACHE_HOME') or Path.home()/'.cache')/'cfabric/chapel'
    root = Path(cache_dir)
    profiles = root/'profiles'
    profiles.mkdir(mode=0o700, parents=True, exist_ok=True)
    flags = [compiler, '--gpu=cuda', '--gpu-auto-loop', '--gpu-cache=' + str(root/'ptx'),
             '-sinputFormat=' + features, '-sweightFormat=' + weights]
    kernels = {s: subprocess.check_output([*flags, '--gpu-schedule=' + s, HERE/'project.chpl'],
                                          text=True) for s in LANES}
    key = dict(version=1, gpu=gpu.identity(), rows=rows, cols=cols, features=features,
               weights=weights, threads=list(THREADS), trials=TRIALS, repeats=repeats,
               ptx={s: sha256(ptx.encode()).hexdigest() for s, ptx in kernels.items()})
    path = profiles/(_digest(key) + '.json')
    samples = None if retune else _load(path, key)
    cached = samples is not None
    if not cached:
        cases = [(s, kernels[s], t, LANES[s]) for t in THREADS for s in LANES]
        samples = measure_projections(gpu, cases, rows, cols, features, weights, repeats)
        _save(path, key, samples)
    if profile_out is not None:
        # Export the exact measurements used below, even if another
        # process has just refreshed the shared profile.
        path = Path(profile_out)
        _save(path, key, samples)
    times = {k: statistics.median(v)/repeats/1000 for k, v in samples.items()}
    # Resolve ties identically after reading a sorted profile.
    best = min(times, key=lambda k: (times[k], k))
    schedule, threads = best.split('-')
    return Projection(gpu, rows, cols, features, weights, schedule, int(threads),
                      kernels[schedule], times, cached, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', type=int, required=True)
    parser.add_argument('--cols', type=int, required=True)
    parser.add_argument('--weights', choices=TYPES, default='FP32')
    parser.add_argument('--features', choices=TYPES, default='FP32')
    parser.add_argument('--device', type=int, default=0, help='visible CUDA device ordinal')
    parser.add_argument('--cache-dir', type=Path)
    parser.add_argument('--profile-out', type=Path, help='export measurements for cfabric --gpu-profile')
    parser.add_argument('--retune', action='store_true', help='replace the timings after verification')
    parser.add_argument('--repeats', type=int, default=64, help='launches per timed batch')
    parser.add_argument('-o', type=Path, help='write the selected PTX')
    args = parser.parse_args()
    output = vars(args).pop('o')
    if output and args.profile_out and output.resolve() == args.profile_out.resolve():
        parser.error('PTX and profile outputs must be different files')
    try:
        plan = compile_projection(**vars(args))
        if output:
            output.write_text(plan.ptx)
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
    print(json.dumps(dict(gpu=plan.gpu.identity()['name'], rows=plan.rows, cols=plan.cols,
                          features=plan.features, weights=plan.weights, cached=plan.cached,
                          schedule=plan.schedule, threads=plan.threads, blocks=plan.blocks,
                          profile=str(plan.profile_path), median_us=plan.median_us), sort_keys=True))


if __name__ == '__main__':
    main()
