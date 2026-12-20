#!/usr/bin/env python3
"""Compare compiler workers with serial builds on identical generated C."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import ctypes as c
import platform
import os
from pathlib import Path
import random
import resource
import statistics
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
CF = ROOT / 'cfabric'


def source(unit, count):
    return ''.join(f'unsigned f{unit}_{i}(unsigned x){{for(unsigned i=0;i<16;i++)'
                   f'x=(x*33u+i)^(x>>3);return x+{i};}}\n' for i in range(count))


def check_object(tmp, output, count):
    # Link every export against an independently compiled scalar reference.
    checker = tmp / 'check.c'
    exe = tmp / 'check'
    if not checker.exists():
        names = [f'f0_{i}' for i in range(count)]
        checker.write_text(''.join(f'extern unsigned {n}(unsigned);' for n in names)
                           + 'unsigned (*f[])(unsigned)={' + ','.join(names) + '};'
                           + 'int main(void){for(unsigned x=0;x<5;x++){unsigned v=x;'
                             'for(unsigned i=0;i<16;i++)v=(v*33u+i)^(v>>3);'
                             'for(unsigned i=0;i<sizeof(f)/sizeof(*f);i++)'
                             'if(f[i](x)!=v+i)return 1;}return 0;}')
    subprocess.run(['cc', checker, output, '-o', exe], check=True)
    subprocess.run([exe], check=True)


def measure(tmp, label, sizes, jobs, reps, obj=False, overflow=False):
    paths = []
    for i, size in enumerate(sizes):
        p = tmp / f'u{i}.c'
        p.write_text(('char big[300000];\n' if overflow and i == 0 else '') + source(i, size))
        paths.append(str(p))
    output = tmp / 'unit.o'

    def run(j, trace=False):
        env = os.environ.copy()
        for key in ('CF_LINK_TRACE', 'CF_OPT_TRACE', 'CF_OBJECT_JOBS'):
            env.pop(key, None)
        if trace:
            env['CF_LINK_TRACE'] = '1'
        if obj:
            env['CF_OBJECT_JOBS'] = str(j)
            args = ['-c', '-o', str(output)]
        else:
            args = ['--link', '--emit-only', f'--jobs={j}']
        start = time.perf_counter_ns()
        p = subprocess.run([CF, *args, *paths], capture_output=True, env=env)
        elapsed = (time.perf_counter_ns() - start) / 1e6
        if p.returncode:
            raise RuntimeError(p.stderr.decode()[-1500:])
        if trace:
            lines = p.stderr.decode().splitlines()
            detail = [x for x in lines if x.startswith(('[par] linked', '[par] fallback', '[object]'))]
            print(label, j, detail or 'serial')
        return elapsed

    samples = {j: [] for j in jobs}
    for j in jobs:
        run(j, True)
        if obj:
            check_object(tmp, output, sizes[0])
            if j == 1:
                reference = output.read_bytes()
            elif output.read_bytes() != reference:
                print(label, j, 'object differs from serial')
    rng = random.Random(42)
    for _ in range(reps):
        for j in rng.sample(jobs, len(jobs)):
            samples[j].append(run(j))
    print(label, 'median ms', [round(statistics.median(samples[j]), 2) for j in jobs], flush=True)


def sessions(jobs, reps, workers):
    """Fixed work submitted through the public session API, without process startup."""
    lib = c.CDLL(str(ROOT / ('libcfabric.dylib' if platform.system() == 'Darwin' else 'libcfabric.so')))
    for i in range(1, workers):
        path = ROOT / 'build' / 'workers' / str(i) / Path(lib._name).name
        if lib.cf_session_add_worker(bytes(path)) != 0:
            raise RuntimeError(f'Cannot add {path}. Run make session-workers first.')
    lib.cf_session_create.restype = c.c_void_p
    lib.cf_session_compile.argtypes = [c.c_void_p, c.c_char_p]
    lib.cf_session_destroy.argtypes = [c.c_void_p]
    lib.cf_session_destroy.restype = None
    lib.cf_session_last_error.argtypes = [c.c_void_p]
    lib.cf_session_last_error.restype = c.c_char_p
    inputs = [source(i, 60).encode() for i in range(32)]

    def worker(batch):
        latencies = []
        s = lib.cf_session_create()
        if not s:
            raise MemoryError()
        try:
            for src in batch:
                started = time.perf_counter_ns()
                if lib.cf_session_compile(s, src):
                    raise RuntimeError(lib.cf_session_last_error(s))
                latencies.append((time.perf_counter_ns() - started) / 1e6)
        finally:
            lib.cf_session_destroy(s)
        return latencies

    samples = {j: [] for j in jobs}
    rng = random.Random(42)
    latency = {j: [] for j in jobs}
    with ThreadPoolExecutor(max_workers=max(jobs)) as pool:
        for i in range(reps + 1):
            for j in rng.sample(jobs, len(jobs)):
                batches = [inputs[k::j] for k in range(j)]
                start = time.perf_counter_ns()
                timings = list(pool.map(worker, batches))
                if i:
                    samples[j].append((time.perf_counter_ns() - start) / 1e6)
                    for values in timings:
                        latency[j].extend(values)
    print('session workers', workers)
    print('sessions median ms', [round(statistics.median(samples[j]), 2) for j in jobs])

    print('session compile p95 ms', [round(statistics.quantiles(latency[j], n=100,
          method='inclusive')[94], 2) for j in jobs])
    scale = 1024**2 if platform.system() == 'Darwin' else 1024
    print('peak process RSS MiB', round(resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / scale, 1))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--reps', type=int, default=9)
    parser.add_argument('--session-workers', type=int, default=1, choices=range(1, 5))
    parser.add_argument('--sessions-only', action='store_true')
    args = parser.parse_args()
    jobs = [1, 2, 4, 8]
    print('workers', jobs)
    sessions(jobs, args.reps, args.session_workers)
    if args.sessions_only:
        raise SystemExit(0)
    with tempfile.TemporaryDirectory() as d:
        for label, sizes in [('tiny', [1]*16), ('balanced', [60]*32),
                             ('skewed', [210 if i % 8 == 0 else 10 for i in range(32)]),
                             ('spread', [210 if i < 4 else 10 for i in range(32)]),
                             ('fallback', [30]*16), ('object', [3600])]:
            measure(Path(d), label, sizes, jobs, args.reps,
                    obj=label == 'object', overflow=label == 'fallback')
