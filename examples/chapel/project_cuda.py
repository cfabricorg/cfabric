#!/usr/bin/env python3
"""Tune a Chapel vector or residual projection for a CUDA device and an exact shape."""
import argparse
from contextlib import contextmanager
import ctypes as C
from dataclasses import asdict, dataclass, field, replace
from functools import partial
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
from typing import Optional, Union

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(ROOT/'runtime/python'))
from cfabric_cuda import Device, GraphCaptureError

TYPES = {'FP32': C.c_float, 'FP16': C.c_uint16, 'BF16': C.c_uint16}
LANES = {'thread': 1, 'warp': 32}
THREADS = (64, 128, 256)
UNROLL_LIMIT = 32
TRIALS = 7
MATRIX_THREADS = 128
LAYOUTS = ('row_major', 'packed')
ACTIVATION_PATHS = ('fused', 'separate')
GRAPH_SAMPLES = {'direct', 'capture', 'first', 'graph'}
REQUIRED_WINS = TRIALS - 1
VECTOR_SAMPLES = {f'{s}-{t}' for s in LANES for t in THREADS}
LAYOUT_SAMPLES = {f'{mode}-{s}' for mode in LAYOUTS for s in ACTIVATION_PATHS} | {'pack'}


@dataclass(frozen=True)
class _TimingProfile:
    """Keep the exact measurements used to select a plan even after a cache refresh."""
    path: Path
    key: dict
    samples: dict
    native_samples: Optional[dict] = None

    @property
    def medians(self):
        return {k: statistics.median(v) for k, v in self.samples.items()}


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


def _check_array(name, value, dtype, count):
    if not isinstance(value, dtype*count):
        raise TypeError(f'expected {name} to be a ctypes array of {count} {dtype.__name__} elements')


@dataclass(frozen=True)
class AutoGraph:
    """Choose replay for this many calls to run or run.launch within a resident block."""
    uses: int
    retune: bool = False
    profile_in: Optional[Union[Path, _TimingProfile]] = None
    profile_out: Optional[Path] = None

    def __post_init__(self):
        if type(self.uses) is not int or self.uses < 1:
            raise ValueError('uses must be a positive integer')
        if type(self.retune) is not bool:
            raise TypeError('retune must be a boolean')
        _profile_options(self.profile_in, self.profile_out, self.retune)


@dataclass(frozen=True)
class GraphComparison:
    uses: int
    count: int
    capture_us: float
    first_launch_extra_us: float
    min_graph_uses: Optional[int]
    estimated_us: dict
    cached: bool
    profile_path: Path
    _profile: Optional[_TimingProfile] = field(default=None, repr=False, compare=False)
    warm_graph_us: Optional[float] = None
    median_min_graph_uses: Optional[int] = None
    graph_wins: int = 0

    def with_native_samples(self, samples):
        """Attach C measurements of this exact chain without changing Python selection."""
        if self._profile is None or not _valid_samples(samples, GRAPH_SAMPLES):
            raise ValueError('invalid native CUDA graph timings')
        snapshot = {name: list(times) for name, times in samples.items()}
        return replace(self, _profile=replace(self._profile, native_samples=snapshot))

    def native_cost(self, uses):
        """Estimate C costs from the attached timings for the given call count."""
        if type(uses) is not int or uses < 1:
            raise ValueError('uses must be a positive integer')
        if self._profile is None or self._profile.native_samples is None:
            raise ValueError('no native CUDA graph timings')
        return _choose_graph(self._profile, uses, True, native=True)


class ResidentProjection:
    """One or more projections bound to device storage for a resident block."""

    def __init__(self, launch, x, y, skips=(), tune=None, comparison=None):
        self._launch = launch
        self._x, self._y, self._skips = x, y, skips
        self._ready = self._result = False
        self._tune = tune
        self.comparison = self.graph_fallback = None
        self._profile_count = comparison.count if comparison is not None else None
        if comparison is not None:
            self._select_graph(comparison)

    def _select_graph(self, comparison):
        self.comparison = comparison
        threshold = comparison.min_graph_uses
        if threshold is not None and comparison.uses >= threshold:
            try:
                self._launch.set_graph(True)
            except GraphCaptureError as error:
                self.graph_fallback = str(error)

    @property
    def graph(self):
        return self._launch.graph

    def upload(self, x, skip=None, *more_skips):
        """Replace the input and any external residuals in layer order."""
        self._ready = self._result = False
        inputs = () if skip is None and not more_skips else (skip, *more_skips)
        if len(inputs) != len(self._skips):
            raise TypeError(f'expected {len(self._skips)} external skip inputs')
        self._x.write(x)
        for dst, src in zip(self._skips, inputs):
            dst.write(src)
        self._ready = True

    def launch(self, count=1):
        """Run with the current inputs, keeping the final output on the device."""
        if not self._ready:
            raise RuntimeError('upload inputs before launching the projection')
        self._result = False
        if self._profile_count is not None and count != self._profile_count:
            raise ValueError(f'CUDA graph profile requires count={self._profile_count}')
        if self._tune is not None:
            if type(count) is not int or count < 1:
                raise ValueError('expected a positive CUDA launch count')
            try:
                self._select_graph(self._tune(count))
            except GraphCaptureError as error:
                self.graph_fallback = str(error)
            self._tune = None
        self._launch(count)
        self._result = True

    def read(self, out=None):
        """Read the most recent result, optionally reusing a host array."""
        if not self._result:
            raise RuntimeError('launch the projection before reading its result')
        return self._y.read(self._y.dtype() if out is None else out)

    def __call__(self, x, skip=None, *more_skips, out=None):
        self.upload(x, skip, *more_skips)
        self.launch()
        return self.read(out)


@dataclass(frozen=True)
class VectorComparison:
    auto_schedule: str
    block_wins: dict
    threads: dict
    schedule_wins: dict
    fixed_schedule_wins: dict
    candidates: dict
    specialization_wins: dict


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
    cache_dir: Optional[Path] = field(default=None, repr=False)
    _profile: Optional[_TimingProfile] = field(default=None, repr=False, compare=False)
    comparison: Optional[VectorComparison] = None
    _paired: bool = field(default=True, repr=False)
    specialization: str = 'dynamic'
    batch = 1

    @property
    def fixed_cols(self):
        return None if self.specialization == 'dynamic' else self.cols

    @property
    def blocks(self):
        return _blocks(self.rows, LANES[self.schedule], self.threads)

    @property
    def steps(self):
        return [(self.ptx, _slots(self.rows, self.cols), self.blocks, self.threads)]

    def resident(self, w, *, graph=False):
        """Upload vector projection weights once and reuse input and output buffers."""
        return resident_chain(Layer(self, w), graph=graph)

    def __call__(self, x, w):
        """Accept flat ctypes arrays with packed uint16 bits for 16-bit formats."""
        _check_array('x', x, TYPES[self.features], self.cols)
        with self.resident(w) as run:
            return run(x)


def _time_batch(launch, repeats):
    start = time.perf_counter_ns()
    launch(repeats)
    return time.perf_counter_ns() - start


def _measure(gpu, cases, repeats, verify, *, before_trial=None):
    """Time each launch sequence with its own inputs and verify the last buffer."""
    names = list(cases)
    samples = {name: [] for name in names}

    def measure(launch):
        launch(repeats)
        times.append(_time_batch(launch, repeats))

    # Rotate first place. Driver JIT, allocation, transfers and result
    # checks stay outside the timed batch, which synchronizes only once.
    for trial in range(TRIALS):
        if before_trial:
            before_trial()
        # Spread the starting point across the whole list when tuning more
        # launches than trials (12 or 15 for specialized vector profiles).
        shift = trial * len(names) // TRIALS if len(names) > TRIALS else trial % len(names)
        for name in names[shift:] + names[:shift]:
            times = samples[name]
            steps, buffers = cases[name]
            y = buffers[-1]
            C.memset(y, 255, C.sizeof(y))
            gpu.run_sequence(steps, buffers, measure, readback=[len(buffers)-1])
            if not verify(y):
                raise RuntimeError(f'incorrect {name} projection')
    return samples


def measure_projections(gpu, cases, rows, cols, features, weights, repeats):
    """Return seven verified batch times in nanoseconds per kernel and block size."""
    x, w, expected = reference_inputs(rows, cols, weights, features)
    buffers = [x, w, (C.c_float*rows)()]
    launches = {}
    for schedule, ptx, threads, lanes in cases:
        step = (ptx, _slots(rows, cols), _blocks(rows, lanes, threads), threads)
        launches[f'{schedule}-{threads}'] = ([step], buffers)
    return _measure(gpu, launches, repeats, lambda y: bytes(y) == expected)


def _weight_count(rows, cols, packed):
    return ((rows+15)//16)*((cols+15)//16)*256 if packed else rows*cols


def _pack_grid(words):
    # Each pack_mma thread copies eight words of the padded matrix.
    return _blocks(words//8, 1, MATRIX_THREADS), MATRIX_THREADS


def _pack_step(pack, rows, cols):
    return pack, [(0, 0), (1, 0), rows, cols], *_pack_grid(_weight_count(rows, cols, True))


def _prepare_weights(gpu, pack, w, rows, cols):
    _check_array('w', w, C.c_uint16, rows*cols)
    if not pack:
        return w
    packed = (C.c_uint16*_weight_count(rows, cols, True))()
    gpu.run_sequence([_pack_step(pack, rows, cols)], [w, packed], readback=[1])
    return packed


def _residual_steps(rows, cols, batch, projection, apply=None, *, use_bias=True, use_residual=True):
    # Disabled additions never dereference their argument slots.
    slots = [(0, 0), (1, 0), (2, 0) if use_bias else 0, (3, 0) if use_residual else 0,
             (4, 0), rows, cols, batch]
    # Each projection warp owns 16 rows. The activation uses one thread per output.
    steps = [(projection, slots, _blocks(rows, 2, MATRIX_THREADS), MATRIX_THREADS)]
    if apply:
        n = rows*batch
        steps.append((apply, [(4, 0), n], _blocks(n, 1, MATRIX_THREADS), MATRIX_THREADS))
    return steps


def fusion_sources(activation, weights, layout, use_bias=True, use_residual=True):
    """Yield the same Chapel specializations for the benchmark and the tuner."""
    kind = '-sactivation=' + activation
    src = HERE/'project_residual.chpl'
    modes = LAYOUTS if layout == 'auto' else (layout,)
    for mode in modes:
        prefix = mode+'-' if layout == 'auto' else ''
        tensor = '--gpu-tensor-cores=packed' if mode == 'packed' else '--gpu-tensor-cores'
        matrix = ['--gpu-auto-loop', tensor, '-sweightFormat=' + weights,
                  '-suseBias=' + str(use_bias).lower(), '-suseResidual=' + str(use_residual).lower()]
        yield prefix+'fused', src, [*matrix, kind]
        yield prefix+'projection', src, [*matrix, '-sactivation=NONE']
    yield 'apply', HERE/'activate.chpl', ['--gpu-auto-loop', kind]
    if layout in ('packed', 'auto'):
        yield 'pack', ROOT/'examples/gpu/pack_mma.c', []


def measure_fusion(gpu, kernels, rows, cols, batch, weights, activation, repeats,
                   use_bias=True, use_residual=True):
    """Verify all activation paths and time packing separately when comparing layouts."""
    vector, w, dots = reference_inputs(rows, cols, weights)
    dots = (C.c_float*rows).from_buffer_copy(dots)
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

    cases = {}
    output = (C.c_float*n)()

    def add_layout(matrix, prefix=''):
        buffers = [x, matrix, bias, skip, output]
        fused = _residual_steps(rows, cols, batch, kernels[prefix+'fused'])
        split = _residual_steps(rows, cols, batch, kernels[prefix+'projection'], kernels['apply'])
        cases[prefix+'fused'] = (fused, buffers)
        cases[prefix+'separate'] = (split, buffers)

    if 'packed-fused' not in kernels:
        add_layout(_prepare_weights(gpu, kernels.get('pack'), w, rows, cols))
        return _measure(gpu, cases, repeats, verify)

    # Pair one packing measurement with the four projection paths in
    # each trial. Both packed paths consume that trial's prepared matrix.
    packed = (C.c_uint16*_weight_count(rows, cols, True))()
    step = _pack_step(kernels['pack'], rows, cols)
    pack_times = []

    def time_pack(launch):
        launch(repeats)
        pack_times.append(_time_batch(launch, repeats))

    def prepare():
        C.memset(packed, 255, C.sizeof(packed))
        gpu.run_sequence([step], [w, packed], time_pack, readback=[1])

    add_layout(w, 'row_major-')
    add_layout(packed, 'packed-')
    samples = _measure(gpu, cases, repeats, verify, before_trial=prepare)
    samples['pack'] = pack_times
    return samples


def _digest(obj):
    return sha256(json.dumps(obj, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def _valid_samples(samples, names):
    return (isinstance(samples, dict) and set(samples) == names and
            all(isinstance(times, list) and len(times) == TRIALS and
                all(type(v) is int and 0 < v < 2**63 for v in times)
                for times in samples.values()))


def _read_profile(path, names, *, legacy_vector=False):
    """Validate a timing snapshot independently of any local tuning cache."""
    try:
        record = json.loads(path.read_text())
        key = record['key']
        samples = record['samples_ns']
        checksum = record['checksum']
    except (OSError, ValueError, TypeError, KeyError) as error:
        raise ValueError(f'cannot read CUDA profile {path}: {error}') from error
    if legacy_vector and isinstance(key, dict) and key.get('version') == 1:
        names = VECTOR_SAMPLES
    if not isinstance(key, dict) or not _valid_samples(samples, names):
        raise ValueError(f'invalid CUDA profile timings in {path}')
    contents = [key, samples]
    if key.get('version') == 5:
        contents.append(record.get('selected'))
    if checksum != _digest(contents):
        raise ValueError(f'CUDA profile checksum mismatch in {path}')
    if key.get('version') == 5 and record.get('selected') != _selected_vector(key, samples):
        raise ValueError(f'CUDA profile selection does not match the timings in {path}')
    return key, samples


def _check_profile_key(path, stored, expected):
    # Compare canonical encodings so JSON true and 1 cannot match each other.
    if _digest(stored) != _digest(expected):
        fields = sorted(k for k in set(stored) | set(expected)
                        if k not in stored or k not in expected or _digest(stored[k]) != _digest(expected[k]))
        raise ValueError(f'CUDA profile {path} does not match {", ".join(fields)}')


def _write_json(path, record):
    out = tempfile.NamedTemporaryFile('w', dir=path.parent, delete=False)
    temp = Path(out.name)
    try:
        with out:
            json.dump(record, out, sort_keys=True, indent=2)
            out.write('\n')
        temp.replace(path)
    finally:
        temp.unlink(missing_ok=True)


def _save(path, key, samples):
    record = dict(key=key, samples_ns=samples)
    contents = [key, samples]
    if key['version'] == 5:
        record['selected'] = _selected_vector(key, samples)
        contents.append(record['selected'])
    _write_json(path, dict(record, checksum=_digest(contents)))


def _cache_root(cache_dir):
    if cache_dir is None:
        cache_dir = Path(os.environ.get('XDG_CACHE_HOME') or Path.home()/'.cache')/'cfabric/chapel'
    root = Path(cache_dir)
    root.mkdir(mode=0o700, parents=True, exist_ok=True)
    return root


def _ptx_hashes(kernels):
    return {name: sha256(ptx.encode()).hexdigest() for name, ptx in kernels.items()}


def _profile_options(profile_in, profile_out, retune):
    if profile_in is not None and (retune or profile_out is not None):
        raise ValueError('profile_in cannot be combined with retune or profile_out')


def _measurements(profiles, key, kernels, names, measure, retune, profile_out, profile_in=None,
                  *, previous_version=None):
    key['ptx'] = _ptx_hashes(kernels)
    path = Path(profile_in) if profile_in is not None else profiles/(_digest(key) + '.json')
    samples = None
    if not retune:
        try:
            stored, samples = _read_profile(path, names)
            if profile_in is not None and previous_version is not None and stored.get('version') == previous_version:
                key = dict(key, version=previous_version)
            _check_profile_key(path, stored, key)
        except ValueError:
            if profile_in is not None:
                raise
            samples = None
    cached = samples is not None
    if not cached:
        profiles.mkdir(mode=0o700, exist_ok=True)
        samples = measure()
        if not _valid_samples(samples, names):
            raise RuntimeError('incomplete CUDA projection timings')
        _save(path, key, samples)
    if profile_out is not None:
        # Export the exact measurements used below, even if another
        # process has just refreshed the shared profile.
        path = Path(profile_out)
        _save(path, key, samples)
    return _TimingProfile(path, key, samples), cached


def auto_schedule(cols, weights, rows=0):
    """Match auto launches. Omit rows for the original profile tie-break."""
    if rows >= 16384 and cols <= 48 and not (cols == 32 and weights == 'FP32'):
        return 'thread'
    return 'thread' if cols <= (16 if weights == 'FP32' else 32) else 'warp'


def vector_sources(cols, specialize=True):
    """Map each distinct vector kernel to settings for the same project.chpl."""
    modes = {s: ('--gpu-schedule='+s,) for s in LANES}
    if specialize:
        width = f'-sfixedCols={cols}'
        for s in LANES:
            modes['fixed-'+s] = (width, *modes[s])
        # A for-param expansion has no reduction for a warp to share.
        if cols <= UNROLL_LIMIT:
            modes['unrolled-thread'] = (width, '-sunroll', *modes['thread'])
    return modes


def _vector_kernels(compiler, root, key, sources):
    flags = [compiler, '--gpu=cuda', '--gpu-auto-loop', '--gpu-cache=' + str(root/'ptx'),
             '-sinputFormat=' + key['features'], '-sweightFormat=' + key['weights']]
    return {name: subprocess.check_output([*flags, *options, HERE/'project.chpl'], text=True)
            for name, options in sources.items()}


def vector_cases(kernels):
    """Reuse each compiled kernel at every supported block size."""
    return [(name, ptx, size, LANES[name.rsplit('-', 1)[-1]])
            for size in THREADS for name, ptx in kernels.items()]


def _wins(candidate, baseline):
    return sum(c < b for c, b in zip(candidate, baseline))


def _vector_samples(sources):
    return {f'{name}-{size}' for name in sources for size in THREADS}


def _selected_vector(key, samples):
    """Derive the cached launch from the validated trial series."""
    cols = key.get('cols')
    if type(cols) is not int or not 0 < cols < 2**31:
        raise ValueError('invalid specialized vector width')
    sources = vector_sources(cols)
    if set(samples) != _vector_samples(sources):
        raise ValueError('invalid specialized vector profile')
    medians = {k: statistics.median(v) for k, v in samples.items()}
    best, _ = _choose_vector(samples, medians, auto_schedule(cols, key.get('weights')), sources)
    return best


def _choose_vector(samples, medians, auto, sources):
    # Compare block sizes within each kernel, then choose a schedule for
    # each reduction. Only verified launches take part in the final choice.
    block_wins, threads, selected = {}, {}, {}
    for mode in sources:
        base = mode+'-128'
        eligible = [base]
        for size in THREADS:
            name = f'{mode}-{size}'
            if name == base:
                continue
            block_wins[name] = _wins(samples[name], samples[base])
            if block_wins[name] >= REQUIRED_WINS and medians[name] < medians[base]:
                eligible.append(name)
        selected[mode] = min(eligible, key=lambda k: (medians[k], k))
        threads[mode] = int(selected[mode].rsplit('-', 1)[1])

    def schedule(prefix):
        thread, warp = selected[prefix+'thread'], selected[prefix+'warp']
        wins = dict(thread=_wins(samples[thread], samples[warp]),
                    warp=_wins(samples[warp], samples[thread]))
        other = 'warp' if auto == 'thread' else 'thread'
        base, candidate = selected[prefix+auto], selected[prefix+other]
        switch = wins[other] >= REQUIRED_WINS and medians[candidate] < medians[base]
        return candidate if switch else base, wins

    dynamic, schedule_wins = schedule('')
    candidates, fixed_wins = {'dynamic': dynamic}, {}
    if 'fixed-thread' in selected:
        candidates['fixed'], fixed_wins = schedule('fixed-')
    if 'unrolled-thread' in selected:
        candidates['unrolled'] = selected['unrolled-thread']

    # Compare both specializations directly with the tuned dynamic launch.
    # Require strict savings and prefer fixed over unrolled on an exact tie.
    best, wins = dynamic, {}
    for kind, name in candidates.items():
        if kind == 'dynamic':
            continue
        wins[kind] = _wins(samples[name], samples[dynamic])
        if wins[kind] >= REQUIRED_WINS and medians[name] < medians[best]:
            best = name
    return best, VectorComparison(auto, block_wins, threads, schedule_wins, fixed_wins, candidates, wins)


def _vector_plan(gpu, profile, kernels, cached, root, *, paired=True):
    key, medians = profile.key, profile.medians
    if paired:
        auto = auto_schedule(key['cols'], key['weights'])
        best, comparison = _choose_vector(profile.samples, medians, auto, key['ptx'])
    else:
        best = min(medians, key=lambda k: (medians[k], k))
        comparison = None
    times = {k: v/key['repeats']/1000 for k, v in medians.items()}
    kernel, threads = best.rsplit('-', 1)
    kind, _, schedule = kernel.rpartition('-')
    return Projection(gpu, key['rows'], key['cols'], key['features'], key['weights'],
                      schedule, int(threads), kernels[kernel], times, cached, profile.path,
                      root, profile, comparison, paired, kind or 'dynamic')


def _vector_spec(rows, cols, features, weights, repeats, specialize):
    if any(type(n) is not int or not 0 < n < 2**31 for n in (rows, cols, repeats)):
        raise ValueError('rows, cols and repeats must be positive int32 values')
    if features not in TYPES or weights not in TYPES:
        raise ValueError('expected FP32, FP16 or BF16 storage')
    if type(specialize) is not bool:
        raise ValueError('specialize must be a boolean')
    return dict(version=5 if specialize else 1, rows=rows, cols=cols, features=features, weights=weights,
                threads=list(THREADS), trials=TRIALS, repeats=repeats)


def compile_projection(rows, cols, *, features='FP32', weights='FP32', device=0,
                       cache_dir=None, retune=False, repeats=64, compiler=ROOT/'cfabric',
                       profile_out=None, profile_in=None, specialize=True):
    """Tune launch geometry and width specialization. Set specialize=False for dynamic bounds only."""
    _profile_options(profile_in, profile_out, retune)
    key = _vector_spec(rows, cols, features, weights, repeats, specialize)
    sources = vector_sources(cols, specialize)
    names = _vector_samples(sources)
    if profile_in is not None:
        # Determine the measured candidate set before compiling. Older named
        # profiles need only the two dynamic kernels and no extra probes.
        path = Path(profile_in)
        stored, samples = _read_profile(path, names, legacy_vector=specialize)
        if stored.get('version') == 1:
            key['version'] = 1
            sources = vector_sources(cols, False)
    gpu = Device(ordinal=device)
    root = _cache_root(cache_dir)
    kernels = _vector_kernels(compiler, root, key, sources)
    key['gpu'] = gpu.identity()
    if profile_in is not None:
        _check_profile_key(path, stored, dict(key, ptx=_ptx_hashes(kernels)))
        return _vector_plan(gpu, _TimingProfile(path, key=stored, samples=samples), kernels, True, root)

    def measure():
        return measure_projections(gpu, vector_cases(kernels), rows, cols, features, weights, repeats)

    profile, cached = _measurements(root/'profiles', key, kernels, names, measure, retune, profile_out)
    return _vector_plan(gpu, profile, kernels, cached, root)


@dataclass(frozen=True)
class LayoutComparison:
    weight_uses: int
    pack_us: float
    min_packed_uses: Optional[int]
    estimated_us: dict
    median_min_packed_uses: Optional[int]
    packed_wins: int
    schedules: dict


def _break_even(baseline, candidate, setup):
    """First use count giving a strict saving after a one-time cost."""
    return setup // (baseline - candidate) + 1 if baseline > candidate else None


def _paired_threshold(median_min, thresholds, uses):
    limits = sorted(n for n in thresholds if n is not None)
    wins = sum(n <= uses for n in limits)
    if median_min is None or len(limits) < REQUIRED_WINS:
        return None, wins
    return max(median_min, limits[REQUIRED_WINS-1]), wins


def _activation_choice(samples, medians, prefix, paired):
    fused, separate = prefix+'fused', prefix+'separate'
    wins = _wins(samples[separate], samples[fused])
    split = medians[separate] < medians[fused] and (not paired or wins >= REQUIRED_WINS)
    return ('separate' if split else 'fused'), wins


def _choose_layout(profile, medians, schedules, weight_uses, paired):
    """Compare the two selected activation paths, charging one pack per matrix."""
    samples, repeats = profile.samples, profile.key['repeats']
    row, packed = (f'{layout}-{schedules[layout]}' for layout in LAYOUTS)
    pack = medians['pack']
    median_min = _break_even(medians[row], medians[packed], pack)
    # Older snapshots measured packing separately. Charge the same median
    # in each trial instead of pairing unrelated packing and projection times.
    fees = samples['pack'] if profile.key['version'] == 4 else [pack]*TRIALS
    trials = zip(samples[row], samples[packed], fees)
    threshold, wins = _paired_threshold(median_min, (_break_even(*t) for t in trials), weight_uses)
    if not paired:
        threshold = median_min
    layout = 'packed' if threshold is not None and weight_uses >= threshold else 'row_major'
    estimated = {'row_major': medians[row]/repeats/1000,
                 'packed': (medians[packed] + pack/weight_uses)/repeats/1000}
    return layout, LayoutComparison(weight_uses, pack/repeats/1000, threshold, estimated,
                                    median_min, wins, schedules)


@dataclass(frozen=True)
class ResidualProjection:
    gpu: Device
    rows: int
    cols: int
    batch: int
    weights: str
    activation: str
    use_bias: bool
    use_residual: bool
    ptx: str = field(repr=False)
    activation_ptx: Optional[str] = field(repr=False)
    pack_ptx: Optional[str] = field(repr=False)
    median_us: dict
    cached: bool
    profile_path: Path
    comparison: Optional[LayoutComparison] = None
    cache_dir: Optional[Path] = field(default=None, repr=False)
    _profile: Optional[_TimingProfile] = field(default=None, repr=False, compare=False)
    separate_wins: int = 0
    _paired: bool = field(default=True, repr=False)
    features = 'FP32'

    @property
    def schedule(self):
        return 'separate' if self.activation_ptx else 'fused'

    @property
    def packed(self):
        return self.pack_ptx is not None

    @property
    def layout(self):
        return 'packed' if self.packed else 'row_major'

    @property
    def steps(self):
        return _residual_steps(self.rows, self.cols, self.batch, self.ptx, self.activation_ptx,
                               use_bias=self.use_bias, use_residual=self.use_residual)

    def prepare_weights(self, w):
        """Convert flat row-major uint16 weights once for reuse with this layout."""
        return _prepare_weights(self.gpu, self.pack_ptx, w, self.rows, self.cols)

    def resident(self, w, bias=None, *, prepared=False, graph=False):
        """Bind row-major weights, or the result of prepare_weights with prepared=True."""
        layer = Layer(self, w, bias if self.use_bias else None, prepared=prepared)
        return resident_chain(layer, graph=graph)

    def __call__(self, x, w, bias=None, skip=None):
        """Run the selected launch sequence with prepared weights and flat FP32 arrays."""
        _check_array('x', x, C.c_float, self.batch*self.cols)
        if self.use_residual:
            _check_array('skip', skip, C.c_float, self.batch*self.rows)
        with self.resident(w, bias, prepared=True) as run:
            return run(x, skip if self.use_residual else None)


@dataclass(frozen=True)
class Layer:
    """Bind a tuned plan to weights, optional bias and a source for its residual."""
    plan: Union[Projection, ResidualProjection]
    weights: C.Array = field(repr=False)
    bias: Optional[C.Array] = field(default=None, repr=False)
    skip_from: Optional[Union[int, str]] = None
    prepared: bool = False

    def _check(self, index, layers):
        plan = self.plan
        if not isinstance(plan, (Projection, ResidualProjection)):
            raise TypeError('expected a tuned CUDA projection')
        first = layers[0].plan
        if plan.gpu.device.value != first.gpu.device.value:
            raise ValueError('all layers must target the same CUDA device')
        if index and (plan.cols != layers[index-1].plan.rows or plan.batch != first.batch):
            raise ValueError(f'layer {index} input shape must match the preceding output')
        if index and plan.features != 'FP32':
            raise ValueError(f'layer {index} must accept FP32 features')
        if type(self.prepared) is not bool:
            raise TypeError('prepared must be a boolean')
        batched = isinstance(plan, ResidualProjection)
        words = _weight_count(plan.rows, plan.cols, batched and plan.packed and self.prepared)
        _check_array('w', self.weights, TYPES[plan.weights], words)
        if batched and plan.use_bias:
            _check_array('bias', self.bias, C.c_float, plan.rows)
        elif self.bias is not None:
            raise ValueError(f'layer {index} does not use a bias')
        source = self.skip_from
        if source is None:
            return
        if not batched or not plan.use_residual:
            raise ValueError(f'layer {index} does not use a residual')
        if source == 'input':
            if first.features != 'FP32':
                raise ValueError('input residual requires FP32 features')
            width = first.cols
        elif type(source) is int and 0 <= source < index:
            width = layers[source].plan.rows
        else:
            raise ValueError("skip_from must be 'input' or an earlier zero-based layer index")
        if width != plan.rows:
            raise ValueError(f'layer {index} residual shape must match its output')

    def _upload_weights(self, session):
        plan = self.plan
        if isinstance(plan, Projection) or not plan.packed or self.prepared:
            return session.upload(self.weights)
        weights = session.empty(C.c_uint16*_weight_count(plan.rows, plan.cols, True))
        # Use the chain's device handle even for independently tuned plans.
        with session.device.session() as setup:
            step = _pack_step(plan.pack_ptx, plan.rows, plan.cols)
            pack = setup.prepare([step], [setup.upload(self.weights), weights])
            pack()
        return weights


def _chain_outputs(session, layers):
    """Reuse an FP32 buffer only after its last input or residual read."""
    last_read = list(range(1, len(layers)+1))
    for i, layer in enumerate(layers):
        if type(layer.skip_from) is int:
            last_read[layer.skip_from] = i

    outputs, free = [], {}
    release = [[] for _ in range(len(layers)+1)]
    for i, layer in enumerate(layers):
        plan = layer.plan
        pool = free.setdefault(plan.rows, [])
        y = pool.pop() if pool else session.empty(C.c_float*(plan.batch*plan.rows))
        outputs.append(y)
        release[last_read[i]].append((plan.rows, y))
        # A kernel cannot overwrite its own input. Later kernels run in order.
        for rows, buf in release[i]:
            free[rows].append(buf)
    return outputs


def _measure_graph(launch, y, count):
    """Time direct launches, capture and cold and warm replays on the same buffers."""
    samples = {name: [] for name in GRAPH_SAMPLES}
    launch()
    out = y.dtype()
    expected = bytes(y.read(out))
    # Detect a replay that leaves the preceding direct result untouched.
    poison = y.dtype.from_buffer_copy(expected)
    C.c_ubyte.from_buffer(poison).value ^= 255
    for trial in range(TRIALS):
        for mode in ('graph', 'direct') if trial % 2 else ('direct', 'graph'):
            y.write(poison)
            if mode == 'graph':
                start = time.perf_counter_ns()
                launch.set_graph(True)
                samples['capture'].append(time.perf_counter_ns()-start)
            try:
                if mode == 'graph':
                    samples['first'].append(_time_batch(launch, count))
                else:
                    launch()
                if bytes(y.read(out)) != expected:
                    raise RuntimeError(f'incorrect first {mode} result during graph tuning')
                samples[mode].append(_time_batch(launch, count))
                if bytes(y.read(out)) != expected:
                    raise RuntimeError(f'incorrect {mode} projection during graph tuning')
            finally:
                launch.set_graph(False)
    return samples


def _graph_break_even(direct, graph, first, capture):
    """First call count giving a strict saving, including one cold replay."""
    return _break_even(direct, graph, capture + max(0, first - graph))


def _choose_graph(profile, uses, cached, *, native=False):
    samples = profile.native_samples if native else profile.samples
    medians = {k: statistics.median(v) for k, v in samples.items()}
    median_min = _graph_break_even(**medians)
    # Each index is one trial, including its own capture and first replay.
    # The sixth finite threshold lets one outlier disagree at any use count.
    trials = zip(samples['direct'], samples['graph'], samples['first'], samples['capture'])
    threshold, wins = _paired_threshold(median_min, (_graph_break_even(*t) for t in trials), uses)
    extra = max(0, medians['first'] - medians['graph'])
    setup = medians['capture'] + extra
    estimates = {'direct': medians['direct']/1000, 'graph': (medians['graph'] + setup/uses)/1000}
    return GraphComparison(uses, profile.key['count'], medians['capture']/1000, extra/1000, threshold,
                           estimates, cached, profile.path, profile, medians['graph']/1000,
                           median_min_graph_uses=median_min, graph_wins=wins)


def _graph_key(plan, stages, count):
    # Encode buffer sharing (including residuals) with stable indices. Never
    # include device addresses or the contents of weights and inputs in a profile.
    kernels, buffers, steps = {}, {}, []
    for sequence, data in stages:
        for ptx, slots, blocks, threads in sequence:
            args = []
            for slot in slots:
                if isinstance(slot, tuple):
                    index, offset = slot
                    slot = [buffers.setdefault(data[index], len(buffers)), offset]
                args.append(slot)
            kernels[str(len(steps))] = ptx
            steps.append([blocks, threads, args])
    key = dict(version=1, gpu=plan.gpu.identity(), steps=steps, count=count, trials=TRIALS)
    return key, kernels


def _restore_graph(plan, stages, options):
    """Resolve the launch mode during setup without touching the tuning cache."""
    profile = options.profile_in
    if not isinstance(profile, _TimingProfile):
        path = Path(profile)
        profile = _TimingProfile(path, *_read_profile(path, GRAPH_SAMPLES))
    count = profile.key.get('count')
    if type(count) is not int or count < 1:
        raise ValueError(f'invalid CUDA graph launch count in {profile.path}')
    key, kernels = _graph_key(plan, stages, count)
    key['ptx'] = _ptx_hashes(kernels)
    _check_profile_key(profile.path, profile.key, key)
    return _choose_graph(profile, options.uses, True)


def _tune_graph(plan, stages, launch, y, options, count):
    try:
        if not plan.gpu.supports_graphs:
            raise GraphCaptureError('CUDA driver lacks graph capture or replay support')
        key, kernels = _graph_key(plan, stages, count)
        profile, cached = _measurements(
            _cache_root(plan.cache_dir)/'graphs', key, kernels, GRAPH_SAMPLES,
            lambda: _measure_graph(launch, y, count), options.retune, options.profile_out)
    except GraphCaptureError as error:
        if options.profile_out is None:
            raise
        raise RuntimeError(f'cannot export CUDA graph profile {options.profile_out}: {error}') from error
    return _choose_graph(profile, options.uses, cached)


@contextmanager
def resident_chain(*layers, graph=False):
    """Keep outputs on the GPU. Pass graph=True for replay or AutoGraph(uses) to tune."""
    if not layers:
        raise ValueError('expected at least one layer')
    if not isinstance(graph, (bool, AutoGraph)):
        raise TypeError('graph must be a boolean or AutoGraph')
    for i, layer in enumerate(layers):
        if not isinstance(layer, Layer):
            raise TypeError('expected Layer objects')
        layer._check(i, layers)

    first = layers[0].plan
    with first.gpu.session() as session:
        x = session.empty(TYPES[first.features]*(first.batch*first.cols))
        outputs = _chain_outputs(session, layers)
        stages, skips = [], []
        for i, layer in enumerate(layers):
            plan = layer.plan
            source = outputs[i-1] if i else x
            weights = layer._upload_weights(session)
            y = outputs[i]
            if isinstance(plan, ResidualProjection):
                bias = session.upload(layer.bias) if plan.use_bias else None
                skip = None
                if plan.use_residual:
                    if layer.skip_from == 'input':
                        skip = x
                    elif layer.skip_from is not None:
                        skip = outputs[layer.skip_from]
                    else:
                        skip = session.empty(y.dtype)
                        skips.append(skip)
                buffers = [source, weights, bias, skip, y]
            else:
                buffers = [source, weights, y]
            stages.append((plan.steps, buffers))
        tune = comparison = None
        auto = isinstance(graph, AutoGraph)
        if auto and graph.profile_in is not None:
            comparison = _restore_graph(first, stages, graph)
        launch = session.prepare_chain(stages, graph=graph is True)
        if auto and graph.profile_in is None:
            tune = partial(_tune_graph, first, stages, launch, outputs[-1], graph)
        yield ResidentProjection(launch, x, outputs[-1], skips, tune, comparison)


def _residual_spec(rows, cols, batch, weights, activation, use_bias, use_residual,
                   packed, weight_uses, repeats):
    if any(type(n) is not int or not 0 < n < 2**31 for n in (rows, cols, batch, repeats)):
        raise ValueError('rows, cols, batch and repeats must be positive int32 values')
    if max(rows*cols, rows*batch, batch*cols) >= 2**31:
        raise ValueError('matrix indices must fit in int32')
    if weights not in ('BF16', 'FP16') or activation not in ('RELU', 'SILU'):
        raise ValueError('expected BF16 or FP16 weights and a RELU or SILU activation')
    if any(type(flag) is not bool for flag in (packed, use_bias, use_residual)):
        raise ValueError('packed, use_bias and use_residual must be booleans')
    if weight_uses is not None:
        if type(weight_uses) is not int or weight_uses < 1:
            raise ValueError('weight_uses must be a positive integer')
        if packed:
            raise ValueError('choose either packed=True or automatic layout with weight_uses')
        layout = 'auto'
    else:
        layout = 'packed' if packed else 'row_major'
    key = dict(rows=rows, cols=cols, batch=batch, weights=weights,
               activation=activation, use_bias=use_bias, use_residual=use_residual,
               threads=MATRIX_THREADS, trials=TRIALS, repeats=repeats)
    if layout == 'auto':
        # Reuse the same verified measurements for different weight lifetimes.
        # Version 3 timed the packer in one block before the projection trials.
        key.update(version=4, layout='auto')
        names = LAYOUT_SAMPLES
    else:
        key.update(version=2, packed=packed)
        names = set(ACTIVATION_PATHS)

    return layout, key, names


def compile_residual(rows, cols, batch, *, activation, weights='BF16', packed=False, weight_uses=None,
                     use_bias=True, use_residual=True, device=0, cache_dir=None,
                     retune=False, repeats=64, compiler=ROOT/'cfabric', profile_out=None, profile_in=None):
    """Tune activation fusion. Set weight_uses to compare layouts for that many calls."""
    _profile_options(profile_in, profile_out, retune)
    layout, key, names = _residual_spec(rows, cols, batch, weights, activation, use_bias,
                                        use_residual, packed, weight_uses, repeats)
    gpu = Device(ordinal=device)
    if gpu.sm < 80:
        raise ValueError('CUDA Tensor Core projections require sm_80 or later')
    root = _cache_root(cache_dir)
    kernels = {}
    for name, src, flags in fusion_sources(activation, weights, layout, use_bias, use_residual):
        option = '--gpu-cache=' + str(root/'ptx') if src.suffix == '.chpl' else '-I'+str(ROOT/'include')
        kernels[name] = subprocess.check_output([compiler, '--gpu=cuda', option, *flags, src], text=True)
    key['gpu'] = gpu.identity()

    def measure():
        return measure_fusion(gpu, kernels, rows, cols, batch, weights, activation, repeats,
                              use_bias, use_residual)

    profile, cached = _measurements(root/'fusion', key, kernels, names, measure, retune,
                                    profile_out, profile_in, previous_version=3 if layout == 'auto' else None)
    return _residual_plan(gpu, profile, kernels, cached, root, weight_uses)


def _residual_plan(gpu, profile, kernels, cached, root, weight_uses, *, paired=True):
    key, medians = profile.key, profile.medians
    layout = 'packed' if key.get('packed') else 'row_major'
    prefix = ''
    comparison = None
    if weight_uses is not None:
        choices = {mode: _activation_choice(profile.samples, medians, mode+'-', paired)
                   for mode in LAYOUTS}
        schedules = {mode: choice[0] for mode, choice in choices.items()}
        layout, comparison = _choose_layout(profile, medians, schedules, weight_uses, paired)
        best, wins = choices[layout]
        prefix = layout+'-'
    else:
        best, wins = _activation_choice(profile.samples, medians, prefix, paired)
    times = {s: medians[prefix+s]/key['repeats']/1000 for s in ACTIVATION_PATHS}
    separate = best == 'separate'
    return ResidualProjection(gpu, key['rows'], key['cols'], key['batch'], key['weights'],
                              key['activation'], key['use_bias'], key['use_residual'],
                              kernels[prefix+('projection' if separate else 'fused')],
                              kernels['apply'] if separate else None,
                              kernels['pack'] if layout == 'packed' else None,
                              times, cached, profile.path, comparison, root, profile, wins, paired)


@dataclass(frozen=True)
class CudaPackage:
    """Selected projection plans and optional graph measurements for this device."""
    plans: tuple
    _graph: Optional[_TimingProfile] = field(repr=False)

    @property
    def graph_count(self):
        return self._graph.key['count'] if self._graph is not None else None

    def graph(self, uses):
        """Apply the packaged graph timings to a new expected call count."""
        if self._graph is None:
            raise ValueError('CUDA package has no graph timings')
        return AutoGraph(uses, profile_in=self._graph)


def _package_plan(path, gpu, identity, record, binaries):
    key, samples, uses = record['key'], record['samples_ns'], record['weight_uses']
    if not isinstance(key, dict):
        raise ValueError('invalid packaged CUDA profile')
    # A deployed plan contains only its winning kernels. Preserve the median
    # choice for original packages even when newer tuning would pick another.
    paired = 'selection' in record
    if paired and record['selection'] != 'paired-v1':
        raise ValueError('invalid packaged CUDA selection policy')
    vector = key['version'] in (1, 5)
    if vector:
        specialize = key['version'] == 5
        if specialize and not paired:
            raise ValueError('missing packaged CUDA selection policy')
        expected = _vector_spec(key['rows'], key['cols'], key['features'], key['weights'], key['repeats'], specialize)
        if uses is not None:
            raise ValueError('unexpected layout selection for vector projection')
        sources = set(vector_sources(key['cols'], specialize))
        names = _vector_samples(sources)
    else:
        if gpu.sm < 80:
            raise ValueError('CUDA Tensor Core projections require sm_80 or later')
        layout, expected, names = _residual_spec(
            key['rows'], key['cols'], key['batch'], key['weights'], key['activation'],
            key['use_bias'], key['use_residual'], key.get('packed', False), uses, key['repeats'])
        if layout == 'auto' and key['version'] == 3:
            expected['version'] = 3
        sources = {name for name, _, _ in fusion_sources(key['activation'], key['weights'], layout,
                                                         key['use_bias'], key['use_residual'])}
    hashes = key['ptx']
    if not _valid_samples(samples, names) or not isinstance(hashes, dict) or set(hashes) != sources:
        raise ValueError('invalid packaged CUDA timings or kernel list')
    _check_profile_key(path, key, dict(expected, gpu=identity, ptx=hashes))
    # Candidate timings cover every schedule. Only the winning PTX and its
    # companions need to be present in the package.
    kernels = {name: binaries[h] for name, h in hashes.items() if h in binaries}
    profile = _TimingProfile(path, key, samples)
    try:
        if vector:
            return _vector_plan(gpu, profile, kernels, True, None, paired=paired)
        return _residual_plan(gpu, profile, kernels, True, None, uses, paired=paired)
    except KeyError as error:
        raise ValueError(f'missing selected PTX kernel {error}') from error


def _selected_ptx(plans):
    kernels = {ptx for plan in plans for ptx, *_ in plan.steps}
    kernels.update(plan.pack_ptx for plan in plans if isinstance(plan, ResidualProjection) and plan.packed)
    return {sha256(ptx.encode()).hexdigest(): ptx for ptx in kernels}


def _decode_package(path, data, gpu):
    if data['format'] != 'cfabric-chapel-cuda-v1':
        raise ValueError('unsupported CUDA package format')
    records, binaries = data['plans'], data['ptx']
    if not isinstance(records, list) or not records or not isinstance(binaries, dict):
        raise ValueError('expected CUDA plans and PTX')
    for digest, ptx in binaries.items():
        if (not isinstance(ptx, str) or not ptx or '\0' in ptx
                or sha256(ptx.encode()).hexdigest() != digest):
            raise ValueError('invalid packaged PTX or digest')
    identity = gpu.identity()
    plans = tuple(_package_plan(path, gpu, identity, entry, binaries) for entry in records)
    if _selected_ptx(plans) != binaries:
        raise ValueError('CUDA package does not match the selected kernels')
    graph = None
    if data['graph'] is not None:
        key, samples = data['graph']['key'], data['graph']['samples_ns']
        if type(key['count']) is not int or key['count'] < 1 or not _valid_samples(samples, GRAPH_SAMPLES):
            raise ValueError('invalid packaged graph timings')
        steps = [step for plan in plans for step in plan.steps]
        kernels = {str(i): step[0] for i, step in enumerate(steps)}
        if not isinstance(key['steps'], list) or len(key['steps']) != len(steps):
            raise ValueError('graph does not match the packaged launch sequence')
        # Buffer connections are checked against the actual layers at resident setup.
        for (_, slots, blocks, threads), (grid, block, args) in zip(steps, key['steps']):
            if ((blocks, threads) != (grid, block) or len(slots) != len(args)
                    or any(slot != arg for slot, arg in zip(slots, args) if not isinstance(slot, tuple))):
                raise ValueError('graph does not match the packaged launch dimensions')
        _check_profile_key(path, key, dict(version=1, gpu=identity, trials=TRIALS, count=key['count'],
                                          steps=key['steps'], ptx=_ptx_hashes(kernels)))
        native = data['graph'].get('native_samples_ns')
        if 'native_samples_ns' in data['graph'] and not _valid_samples(native, GRAPH_SAMPLES):
            raise ValueError('invalid native CUDA graph timings')
        graph = _TimingProfile(path, key, samples, native)
    return CudaPackage(plans, graph)


def save_package(path, *plans, graph=None):
    """Write a self-contained snapshot of selected PTX and timings, excluding model data."""
    path = Path(path)
    if not plans or any(not isinstance(p, (Projection, ResidualProjection)) for p in plans):
        raise TypeError('expected one or more tuned CUDA projections')
    if graph is not None and not isinstance(graph, GraphComparison):
        raise TypeError('expected a graph comparison from a resident block')

    def snapshot(item):
        if item._profile is None:
            raise ValueError('missing CUDA timing snapshot')
        record = dict(key=item._profile.key, samples_ns=item._profile.samples)
        if item._profile.native_samples is not None:
            record['native_samples_ns'] = item._profile.native_samples
        return record

    records = []
    for plan in plans:
        layout = plan.comparison if isinstance(plan, ResidualProjection) else None
        record = dict(snapshot(plan), weight_uses=layout.weight_uses if layout else None)
        if plan._paired:
            record['selection'] = 'paired-v1'
        records.append(record)
    data = dict(format='cfabric-chapel-cuda-v1', plans=records, ptx=_selected_ptx(plans),
                graph=snapshot(graph) if graph is not None else None)
    # Check compatibility before replacing an existing deployment.
    restored = _decode_package(path, data, plans[0].gpu)
    if any(p.steps != q.steps for p, q in zip(plans, restored.plans)):
        raise ValueError('CUDA plans differ from their timing snapshots')
    _write_json(path, dict(package=data, checksum=_digest(data)))


def load_package(path, *, device=0):
    """Load trusted CUDA code without a compiler, source tree, timing cache or probes."""
    path = Path(path)
    try:
        record = json.loads(path.read_text())
        data = record['package']
        if record['checksum'] != _digest(data):
            raise ValueError('CUDA package checksum mismatch')
        return _decode_package(path, data, Device(ordinal=device))
    except (OSError, KeyError, TypeError, ValueError) as error:
        raise ValueError(f'cannot load CUDA package {path}: {error}') from error


def _fusion_summary(plan, paths):
    def kernel(name, ptx, blocks, threads):
        info = dict(kernel=name, blocks=blocks, threads=threads)
        if paths:
            paths[name].write_text(ptx)
            info['ptx'] = str(paths[name])
        return info

    launches = [kernel(name, ptx, blocks, threads)
                for name, (ptx, _, blocks, threads) in zip(('project_residual', 'apply'), plan.steps)]
    result = dict(batch=plan.batch, activation=plan.activation, use_bias=plan.use_bias,
                  use_residual=plan.use_residual, layout=plan.layout, launches=launches,
                  separate_wins=plan.separate_wins)
    if plan.comparison is not None:
        result['comparison'] = asdict(plan.comparison)
    if plan.packed:
        words = _weight_count(plan.rows, plan.cols, True)
        result['prepare'] = kernel('pack_mma', plan.pack_ptx, *_pack_grid(words))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--rows', type=int, required=True)
    parser.add_argument('--cols', type=int, required=True)
    parser.add_argument('--weights', choices=TYPES, help='default FP32 for vectors, BF16 for activations')
    parser.add_argument('--features', choices=TYPES, default='FP32')
    parser.add_argument('--no-specialize', action='store_true',
                        help='tune vector schedules with a runtime column count only')
    parser.add_argument('--device', type=int, default=0, help='visible CUDA device ordinal')
    parser.add_argument('--cache-dir', type=Path)
    profiles = parser.add_mutually_exclusive_group()
    profiles.add_argument('--profile-in', type=Path, help='require matching timings and skip tuning')
    profiles.add_argument('--profile-out', type=Path, help='export timings (only vector profiles support --gpu-profile)')
    parser.add_argument('--package-out', type=Path, metavar='FILE', help='save selected PTX and timings for load_package')
    parser.add_argument('--retune', action='store_true', help='replace the timings after verification')
    parser.add_argument('--repeats', type=int, default=64, help='projections per timed sample')
    parser.add_argument('-o', type=Path, metavar='FILE', help='write projection PTX and any .activate.ptx or .pack.ptx companions')
    fusion = parser.add_argument_group('batched residual projection')
    fusion.add_argument('--activation', choices=('RELU', 'SILU'), help='tune fused and separate launches')
    fusion.add_argument('--batch', type=int, help='inputs per projection (default 8)')
    layouts = fusion.add_mutually_exclusive_group()
    layouts.add_argument('--packed', action='store_true', help='use packed Tensor Core weights')
    layouts.add_argument('--weight-uses', type=int, metavar='N',
                         help='compare layouts for N projections per weight matrix, including the first')
    fusion.add_argument('--no-bias', action='store_true')
    fusion.add_argument('--no-residual', action='store_true')
    args = parser.parse_args()
    if not args.activation and (args.batch is not None or args.packed or args.weight_uses is not None
                                or args.no_bias or args.no_residual):
        parser.error('batched projection options require --activation')
    if args.activation and args.no_specialize:
        parser.error('--no-specialize applies only to vector projections')
    if args.activation and args.features != 'FP32':
        parser.error('batched projections require FP32 features')
    paths = {}
    if args.o:
        paths['project_residual' if args.activation else 'project'] = args.o
        if args.activation:
            paths['apply'] = args.o.with_suffix('.activate.ptx')
            if args.packed or args.weight_uses is not None:
                paths['pack_mma'] = args.o.with_suffix('.pack.ptx')
    outputs = [p.resolve() for p in paths.values()]
    if args.package_out:
        outputs.append(args.package_out.resolve())
    profile = args.profile_in or args.profile_out
    if len(set(outputs)) != len(outputs) or (profile and profile.resolve() in outputs):
        parser.error('PTX, package and profile must be different files')
    options = dict(rows=args.rows, cols=args.cols, device=args.device, cache_dir=args.cache_dir,
                   repeats=args.repeats, retune=args.retune, profile_out=args.profile_out,
                   profile_in=args.profile_in)
    try:
        if args.activation:
            plan = compile_residual(**options, batch=8 if args.batch is None else args.batch,
                                    activation=args.activation, weights=args.weights or 'BF16',
                                    packed=args.packed, weight_uses=args.weight_uses, use_bias=not args.no_bias,
                                    use_residual=not args.no_residual)
            extra = _fusion_summary(plan, paths)
        else:
            plan = compile_projection(**options, features=args.features, weights=args.weights or 'FP32',
                                      specialize=not args.no_specialize)
            if args.o:
                args.o.write_text(plan.ptx)
            extra = dict(threads=plan.threads, blocks=plan.blocks, specialization=plan.specialization,
                         fixed_cols=plan.fixed_cols, comparison=asdict(plan.comparison))
        if args.package_out:
            save_package(args.package_out, plan)
            extra['package'] = str(args.package_out)
    except (OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
    print(json.dumps(dict(gpu=plan.gpu.identity()['name'], rows=plan.rows, cols=plan.cols,
                          features=args.features, weights=plan.weights, cached=plan.cached,
                          schedule=plan.schedule, profile=str(plan.profile_path),
                          median_us=plan.median_us, **extra), sort_keys=True))


if __name__ == '__main__':
    main()
