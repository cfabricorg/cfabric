#!/usr/bin/env python3
"""--parallel correctness gate.

Automatic thread parallelization is a pure optimization, so every test here is
differential: a parallelized build must produce byte-identical output to the
serial build, deterministically, and loops that cannot be parallelized safely
must be rejected with a diagnostic rather than silently raced.
"""
import os
import platform
import runpy
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CF = os.path.join(ROOT, "cfabric")

fails = 0


def run(args, timeout=120):
    return subprocess.run([CF] + args, capture_output=True, text=True, timeout=timeout)


def check(name, cond, detail=""):
    global fails
    if cond:
        print(f"  [PASS] {name}")
    else:
        print(f"  [FAIL] {name}{(': ' + detail) if detail else ''}")
        fails += 1


def check_loop(src, expected, reason):
    with tempfile.NamedTemporaryFile("w", suffix=".c") as f:
        f.write("#include <stdio.h>\n" + src)
        f.flush()
        ref = run([f.name])
        par = run(["--explain-parallel", f.name])
        check(src[:64], ref.returncode == par.returncode == 0 and
              ref.stdout == par.stdout == expected and reason in par.stderr, par.stderr[:300])


def test_alias_dispatch():
    path = os.path.join(ROOT, 'tests', 'core', 'parallel_alias.c')
    # Reference from an independent host cc -O2 build.
    expected = '137439215616 137439215616 137439215616 137439739904 0 268431536'
    for jobs in (1, 2, 4, 8):
        result = run([f'--parallel={jobs}', '--explain-parallel', path])
        check(f'array alias checks at {jobs} threads',
              result.returncode == 0 and result.stdout == expected and
              result.stderr.count('runtime alias check') == 4 and
              'stride=-4' in result.stderr and
              result.stderr.count('[dispatch] chunks=1 ') == 7 and
              result.stderr.count('[dispatch] chunks=32 ') == 4, result.stderr[:400])

    # Inspect the actual dispatch argument independently of timing. A
    # fallback that always picked one chunk would also pass the output test.
    if platform.machine().lower() not in ('arm64', 'aarch64'):
        return
    with tempfile.TemporaryDirectory() as td:
        obj = os.path.join(td, 'alias.o')
        stub = os.path.join(td, 'dispatch.c')
        exe = os.path.join(td, 'dispatch')
        with open(stub, 'w') as f:
            f.write("""
#include <stdio.h>
#include <stdint.h>
void cf_run_parallel(void (*fn)(int64_t, int64_t, void *), int n, void *ctx, int64_t trips) {
    fprintf(stderr, "%d ", n);
    for (int i = 0; i < n; i++) fn(i, n, ctx);
}
""")
        run(['--parallel', '-c', path, '-o', obj]).check_returncode()
        subprocess.run(['cc', obj, stub, '-o', exe], check=True)
        result = subprocess.run([exe], capture_output=True, text=True, timeout=120)
        check('overlap, adjacency, empty ranges and shared inputs select correct chunks',
              result.returncode == 0 and result.stdout == expected and
              result.stderr.split() == '1 32 1 1 1 32 1 32 1 32 1'.split(), result.stderr[:300])


def main():
    print("\n=== Automatic parallelization (--parallel) ===")
    if not os.path.exists(CF):
        print(f"  [FAIL] missing {CF}")
        return 1

    # 1. Byte-identical output on every shipped example.
    examples = ["raytracer.c", "sort_merge.c", "sort_quick.c", "sudoku.c", "sudoku_dlx.c"]
    for ex in examples:
        path = os.path.join(ROOT, "examples", "c", ex)
        serial = run([path])
        par = run(["--parallel", path])
        ok = (serial.returncode == par.returncode == 0 and
              serial.stdout == par.stdout)
        check(f"{ex}: serial == --parallel", ok,
              f"serial_rc={serial.returncode} par_rc={par.returncode}")

    # 2. Determinism: the reduction fold order is fixed by chunk index.
    ray = os.path.join(ROOT, "examples", "c", "raytracer.c")
    outs = {run(["--parallel", ray]).stdout for _ in range(5)}
    check("raytracer: 5 runs produce 1 distinct output", len(outs) == 1,
          f"{len(outs)} distinct")

    # 3. --parallel=1 must behave exactly like the serial build (outlining only).
    ray_serial = run([ray]).stdout
    one = run(["--parallel=1", ray]).stdout
    check("raytracer: --parallel=1 == serial (outlining is transparent)", ray_serial == one)

    # 4. Any core is eligible, not just the entry point: a loop inside a plain
    #    function must parallelize, and a self-recursive pure callee must not be
    #    misclassified as impure (the raytracer's shade() is recursive).
    nested = (
        "#include <stdio.h>\n"
        "static void work(int *out, int n, int base) {\n"
        "    for (int y = 0; y < n; y++) {\n"
        "        int acc = 0;\n"
        "        for (int x = 0; x < 4000; x++) acc += (y * x + base) & 31;\n"
        "        out[y] = acc;\n"
        "    }\n"
        "}\n"
        "int main(void){ static int buf[4096]; work(buf, 2000, 7);\n"
        "  long h = 0; for (int i = 0; i < 2000; i++) h = h * 31 + buf[i];\n"
        "  printf(\"h=%ld\\n\", h); return 0; }\n")
    recursive = (
        "#include <stdio.h>\n"
        "static double bounce(double v, int d) {\n"
        "    if (d <= 0) return v * 0.5;\n"
        "    return bounce(v * 0.75 + 0.25, d - 1);\n"
        "}\n"
        "int main(void){ int N = 4000; long acc = 0;\n"
        "  for (int y = 0; y < N; y++) {\n"
        "    for (int x = 0; x < 200; x++) acc += (long)(bounce((double)(y + x), 4) * 1024.0);\n"
        "  }\n"
        "  printf(\"acc=%ld\\n\", acc); return 0; }\n")
    for name, src, want_region in (("loop in a function", nested, True),
                                   ("recursive pure callee", recursive, True)):
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
            f.write(src)
            path = f.name
        try:
            serial = run([path])
            par = run(["--parallel", path])
            nl = run(["--parallel", "--netlist", path])
            regions = nl.stderr.count("IP Core: __cf_par_")
            check(f"{name}: output identical", serial.stdout == par.stdout and
                  serial.returncode == par.returncode == 0,
                  f"serial_rc={serial.returncode} par_rc={par.returncode}")
            if want_region:
                check(f"{name}: region created", regions >= 1, f"{regions} regions")
        finally:
            os.unlink(path)

    # 5. An FP reduction is NOT parallelized: folding partials would change the
    #    rounding, and the feature must never alter a program's results.
    fpsrc = ("#include <stdio.h>\n"
             "int main(void){ int N = 3000; double acc = 0;\n"
             "  for (int y = 0; y < N; y++) { for (int x = 0; x < 500; x++) acc += 1.0/(double)(x+1)+0.1*(double)y; }\n"
             "  printf(\"acc=%.17g\\n\", acc); return 0; }\n")
    with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
        f.write(fpsrc)
        path = f.name
    try:
        a, b = run([path]), run(["--parallel", path])
        nl = run(["--parallel", "--netlist", path])
        check("fp reduction: output bit-identical", a.stdout == b.stdout)
        check("fp reduction: not parallelized", nl.stderr.count("IP Core: __cf_par_") == 0)
    finally:
        os.unlink(path)

    # 5b. A call that receives a global may write through that pointer.  A
    #     helper that only stores via its parameter looks pure, but every
    #     iteration would race on the global (`assign_in(CAND, i, bit)` in the
    #     sudoku example).  Such a loop must not be outlined, and the output
    #     must never change.
    alias_src = (
        "#include <stdio.h>\n"
        "static long TOTAL;\n"
        "static void bump(long *p, long v) { *p += v; }\n"
        "int main(void) {\n"
        "    for (long i = 0; i < 200000; i++) bump(&TOTAL, 1);\n"
        "    printf(\"%ld\\n\", TOTAL);\n"
        "    return 0; }\n")
    with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
        f.write(alias_src)
        apath = f.name
    try:
        ref = run([apath])
        nl = run(["--parallel", "--netlist", apath])
        check("global passed to a callee: not parallelized",
              nl.stderr.count("IP Core: __cf_par_") == 0)
        bad = 0
        for _ in range(20):
            if run(["--parallel", apath]).stdout != ref.stdout:
                bad += 1
        check("global passed to a callee: output identical over 20 runs",
              bad == 0 and ref.stdout.strip() == "200000",
              f"{bad} of 20 differed")
    finally:
        os.unlink(apath)

    # Each k step consumes the previous matrix. Compare every element,
    # including runs where there are enough iterations to create threads.
    matrix = """
#include <stdio.h>
#include <stdlib.h>
static void solve(int *d, int n) {
    for (int k = 0; k < n; k++) {
        int *dk = d + k*n;
        for (int i = 0; i < n; i++) {
            int *di = d + i*n;
            int dik = di[k];
            for (int j = 0; j < n; j++) {
                int alt = dik + dk[j];
                if (alt < di[j]) di[j] = alt;
            }
        }
    }
}
int main(void) {
    int n = 64;
    int *d = malloc(n*n*sizeof(int));
    for (int i=0; i<n*n; i++)
        d[i] = i/n == i%n ? 0 : 1 + ((i*17 + (i/n)*13 + SEED) % 97);
    solve(d, n);
    for (int i=0; i<n*n; i++) printf("%d ",d[i]);
    free(d);
    return 0;
}
"""
    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, 'dependence.c')
        for seed in (1, 23, 71):
            with open(path, 'w') as f:
                f.write(matrix.replace('SEED', str(seed)))
            n = 64
            d = [0 if i//n == i%n else 1 + (i*17 + (i//n)*13 + seed) % 97 for i in range(n*n)]
            for k in range(n):
                for i in range(n):
                    for j in range(n):
                        d[i*n+j] = min(d[i*n+j], d[i*n+k] + d[k*n+j])
            for jobs in (1, 2, 4, 8):
                r = run([f'--parallel={jobs}', path])
                check(f'Floyd-Warshall seed {seed}, {jobs} threads',
                      r.returncode == 0 and list(map(int, r.stdout.split())) == d, r.stderr[:200])
        for expr in ('int v=a[i-1]; a[i]=v+1', 'a[i] = a[i-1]+1', 'a[i] = b[i]+1', 'a[0] += i',
                     'a[i*i] = i', 'a[3*i] = i; a[3*i+3] = i',
                     'a[i*2] = a[i]'):
            with open(path, 'w') as f:
                f.write('void update(int *a,int *b,int n){for(int i=1;i<n;i++){'
                        + expr + ';}} int main(void){return 0;}')
            r = run(['--parallel', '--netlist', path])
            if expr.startswith('int v='):
                why = run(['--explain-parallel', path])
                check('report final rejection only', why.returncode == 0 and
                      why.stderr.count('overlapping iteration ranges') == 1 and
                      'outlined' not in why.stderr and '[parallel]' not in r.stderr)
            check(expr + ': no unsafe region', r.returncode == 0 and
                  'IP Core: __cf_par_' not in r.stderr, r.stderr[:200])

        # Distinct allocations allow two outputs without a runtime guard.
        with open(path, 'w') as f:
            f.write('#include <stdlib.h>\n#include <stdio.h>\n'
                    'int main(void){int n=524288;int *a=malloc(n*4);int *b=calloc(n,4);'
                    'for(int i=0;i<n;i++){int v=b[i]+i;a[i]=v;b[i]=v*2;}'
                    'printf("%d %d",a[n-1],b[n-1]);free(a);free(b);return 0;}')
        result = run(['--explain-parallel', path])
        check('distinct malloc and calloc outputs', result.returncode == 0 and
              'arrays=2 static separation' in result.stderr and result.stdout == '524287 1048574',
              result.stderr[:300])

        for body in ('a[3*i]=i; a[3*i+1]=i+1; a[3*i+2]=i+2;',
                     'for(int x=0;x<W;x++){a[i*W+x]=i+x;}'):
            with open(path, 'w') as f:
                f.write('#include <stdio.h>\nvoid update(unsigned char *a,int n){'
                        'int W=32; for(int i=0;i<n;i++){' + body +
                        '}} unsigned char arr[65536]; int main(void){update(arr,2048);'
                        'for(int j=0;j<65536;j++) printf("%d ",arr[j]);return 0;}')
            nl = run(['--parallel', '--netlist', path])
            check(body + ': outlined', nl.returncode == 0 and
                  'IP Core: __cf_par_' in nl.stderr, nl.stderr[:200])
            serial = run([path])
            parallel = run(['--parallel=4', path])
            check(body + ': identical bytes', serial.returncode == parallel.returncode == 0
                  and len(serial.stdout.split()) == 65536 and serial.stdout == parallel.stdout)

        with open(path, 'w') as f:
            f.write('#include <stdio.h>\nint update(unsigned char *a,int n){'
                    'int i;for(i=0;i<n;i++){a[3*i]=i;a[3*i+1]=i;a[3*i+2]=i;}return i;}'
                    'unsigned char arr[6000]; int main(void){printf("%d",update(arr,2000));'
                    'return 0;}')
        result = run(['--explain-parallel', path])
        check('counter visible after join', result.returncode == 0 and
              result.stdout == '2000' and 'counter visible after join' in result.stderr)

        # A failed proof triggers a second lowering pass. Keep the independent
        # site and run the rejected recurrence in its original source order.
        with open(path, 'w') as f:
            f.write('#include <stdio.h>\nvoid update(int *a,int n){'
                    'for(int i=1;i<n;i++){int v=a[i-1];a[i]=v+1;}'
                    'for(int j=0;j<n;j++){int t=a[j];a[j]=t*2;}}'
                    'int arr[4096];int main(void){update(arr,4096);'
                    'printf("%d",arr[4095]);return 0;}')
        result = run(['--explain-parallel', path])
        check('mixed proven and rejected sites', result.returncode == 0 and
              result.stdout == '8190' and result.stderr.count('outlined') == 1 and
              result.stderr.count('overlapping iteration ranges') == 1, result.stderr[:300])

        for n, expected in ((256, False), (1048576, True)):
            with open(path, 'w') as f:
                f.write('#include <stdio.h>\nint main(void){long s=0;int n=' + str(n) +
                        ';for(int i=0;i<n;i++){long v=i*31;s+=v&255;}'
                        'printf("%ld",s);return 0;}')
            nl = run(['--parallel', '--netlist', path])
            if n == 256:
                why = run(['--explain-parallel', path])
                check('small loop cost explanation', 'too little work' in why.stderr)
            check(f'flat reduction at {n} trips', nl.returncode == 0 and
                  ('IP Core: __cf_par_' in nl.stderr) == expected)
            result = run(['--parallel', path])
            check(f'flat sum at {n} trips', result.returncode == 0 and
                  result.stdout == str(n * 255 // 2))

        for body in ('set(&a[i]);', 'a[i]=read_shared(i);', 'a[i]=hidden(i);'):
            with open(path, 'w') as f:
                f.write('int shared[4096]; void set(int *p){p[1]=7;}'
                        'int read_shared(int i){return shared[i-1];}'
                        'int hidden(int i){shared[0]+=i;return i;}'
                        'void work(int *a,int n){for(int i=1;i<n;i++){' + body +
                        '}} int main(void){return 0;}')
            nl = run(['--parallel', '--netlist', path])
            check(body + ': unproven helper stays serial', nl.returncode == 0 and
                  'IP Core: __cf_par_' not in nl.stderr, nl.stderr[:200])

        bench = runpy.run_path(os.path.join(ROOT, 'bench', 'benchmark_parallel.py'))
        check_loop('#include <stdint.h>\n' + dict(bench['kernels']())['Collatz 1..100k'] +
                   'int main(void){printf("%lld",(long long)bench_kernel(1));return 0;}',
                   '10753929', 'integer reduction')
        render = dict(bench['kernels']())['Raytracer 320x200 (f64)']
        with open(path, 'w') as f:
            f.write('#include <stdio.h>\n#include <stdlib.h>\n#include <stdint.h>\n'
                    '#include <math.h>\n' + render +
                    'int main(void){printf("%llu",(unsigned long long)bench_kernel(1));return 0;}')
        nl = run(['--parallel', '--netlist', path])
        check('raytracer benchmark: outlined', nl.returncode == 0 and
              'IP Core: __cf_par_' in nl.stderr, nl.stderr[:200])
        serial = run([path])
        why = run(['--parallel=2', '--explain-parallel', path])
        check('raytracer report and stdout', why.returncode == 0 and
              why.stderr.count('stride=960 span=960 bytes') == 1 and why.stdout == serial.stdout)
        for jobs in (1, 2, 4, 8):
            result = run([f'--parallel={jobs}', path])
            check(f'raytracer checksum at {jobs} threads',
                  result.returncode == serial.returncode == 0 and
                  result.stdout == serial.stdout and bool(serial.stdout))

    for expr in ('scale * u[i]', 'scale * (u[i])', 'u[i] * scale'):
        check_loop('typedef double D; void f(D *d,D *u,D scale,int n){for(int i=0;i<n;i++){'
                   'D v='+expr+';d[i]=v;}} D a[2]={2,3},b[2];int main(void){f(b,a,4,2);'
                   'printf("%d",(int)b[1]);return 0;}', '12', 'runtime alias check')
    check_loop('typedef int I;long f(int n){int v=5;long s=0;'
               'for(int i=0;i<n;i++){s+=v;{I v=1;s+=v;}}return s;}int main(void){printf("%ld",f(80));return 0;}',
               '480', 'shadowed capture')

    check_loop('long f(int n){long s=0;for(int i=1;i<=n;i+=3){s+=i;}return s;}'
               'int main(void){printf("%ld %ld %ld",f(0),f(1),f(8));return 0;}',
               '0 1 12', 'outlined')

    check_loop('void f(int n){long sum=7;int bits=8,x=11,count=3;for(int i=0;i<n;i++){'
               'sum+=i;bits|=i;x^=i;count++;}printf("%ld %d %d %d ",sum,bits,x,count);}'
               'int main(void){f(0);f(1000001);return 0;}',
               '7 8 11 3 500000500007 1048575 1000011 1000004 ', '4 integer reductions')
    check_loop('long f(int n){long a=1,b=2;for(int i=0;i<=n;i++){a+=i;b+=a;}return b;}'
               'int main(void){printf("%ld",f(3));return 0;}', '16', 'modified capture')
    check_loop('int buf[10];void f(int *a,int *b,int n){int s=5,x=9;for(int i=0;i<n;i++){'
               'int v=b[i]+1;a[i]=v;s+=v;x^=v;}printf("%d %d",s,x);}'
               'int main(void){f(buf+1,buf,9);return 0;}', '50 8', 'chunks=1 ')

    for body, result, reason in [('++s;s++;if(i&1)--s;else s--;s+=2;', '310', 'integer reduction'),
                                 ('int v=s++;', '110', 'modified capture'),
                                 ('int v=++s;', '110', 'modified capture')]:
        check_loop('long f(int n){long s=10;for(int i=0;i<n;i++){' + body +
                   ' }return s;}int main(void){printf("%ld",f(100));return 0;}', result, reason)

    check_loop('int main(void){long s=0;for(long i=4294967296L;i<=4295967296L;i++){s+=i;}'
               'printf("%ld",s);return 0;}', str(4295467296 * 1000001), 'chunks=32 ')

    for cond, step, sign in [('<=', '+=3', ''), ('>=', '-=3', '-')]:
        check_loop(f'long f(long a,long b){{long s=7;for(long i=a;i{cond}b;i{step}){{s+=1;}}return s;}}'
                   f'int main(void){{printf("%ld %ld %ld",f({sign}4294967296L,{sign}4294967396L),'
                   f'f({sign}9223372036854775799L,{sign}9223372036854775804L),f({sign}5,0));return 0;}}',
                   '41 9 7', 'chunks=1 ')

    for cond, inc in [('i>=n','i-=3'), ('n<=i','i=i-3'), ('i>n','--i')]:
        check_loop(f'long f(int k,int n){{long s=0;for(int i=k;{cond};{inc}){{s+=i;}}return s;}}'
                   'int main(void){printf("%ld %ld",f(8,2),f(1,2));return 0;}',
                   '33 0' if inc == '--i' else '15 0', 'outlined')

    for index, reason in [('int row=y*64;', 'outlined'), ('int row=y*64;if(y>1)row=0;', 'serial')]:
        check_loop('void f(int *a,int n){for(int y=0;y<n;y++){'+index+
                   'for(int x=0;x<64;x++){a[row+x]=y+x;}}}int buf[262144];'
                   'int main(void){f(buf,4096);printf("%d",buf[262143]);return 0;}',
                   '4158' if reason == 'outlined' else '0', reason)

    for off in (64, 63):
        check_loop(f'void f(int *a,int n){{for(int y=0;y<n;y++){{int *row=a+(long)y*{off};'
                   'for(int x=0;x<64;x++){row[x]=y+x;}}}int buf[262144];'
                   'int main(void){f(buf,4096);printf("%d",buf[262143]);return 0;}',
                   '4158' if off == 64 else '0', 'stride=256' if off == 64 else 'overlapping')

    for index, verdict in [('y>3?3:y', 'runtime alias check'), ('x>3?3:y', 'serial')]:
        check_loop('void f(int *a,int *b,int *idx,int n){for(int i=0;i<n;i++){int x=idx[i];'
                   'int y=x<0?0:x;int z='+index+';a[i]=b[z];}}'
                   'int out[5],src[4]={1,2,3,4},q[5]={-1,0,2,3,4};'
                   'int main(void){f(out,src,q,5);printf("%d%d%d%d%d",out[0],out[1],out[2],'
                   'out[3],out[4]);return 0;}', '11344', verdict)

    check_loop('int main(void){long s=0;for(int y=1;y<=64;y++){for(int x=1;x<=64;x++)'
               's+=x+y;}printf("%ld",s);return 0;}', '266240', 'too little work')

    with tempfile.TemporaryDirectory() as td:
        path = os.path.join(td, 'cross.c')
        with open(path, 'w') as f:
            f.write('void f(int *a,int *b,int n){for(int i=0;i<n;i++){int v=b[i];a[i]=v;}}')
        for arch in ('rv32', 'arm32', 'x86'):
            obj = os.path.join(td, arch + '.o')
            r = run(['--arch='+arch, '--explain-parallel', '-c', path, '-o', obj])
            with open(obj, 'rb') as f:
                check(arch+' serial fallback', r.returncode == 0 and 'requires 64-bit' in r.stderr
                      and b'cf_run_parallel' not in f.read(), r.stderr[:200])

    test_alias_dispatch()

    # 6. Spatial unroll (--par-unroll=N): N independent lanes in one pass, plus a
    #    serial tail for trip counts that are not a multiple of N.
    unroll_src = (
        "#include <stdio.h>\n"
        "int main(void){ long acc = 0;\n"
        "  for (int i = 0; i < 37; i++) { long a = (long)i * 3 + 7; acc += (a * a) ^ (a >> 2); }\n"
        "  printf(\"%ld\\n\", acc); return 0; }\n")
    with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
        f.write(unroll_src)
        upath = f.name
    try:
        ref = run([upath]).stdout
        for n in (2, 3, 4, 8):
            got = run([f"--par-unroll={n}", upath]).stdout
            check(f"spatial unroll x{n}: identical", got == ref)
        # FP bodies too (no reduction reordering: lanes are still serialised
        # through the accumulator flip-flop, exactly as in the source).
        fpsrc = ("#include <stdio.h>\n"
                 "int main(void){ double acc = 0;\n"
                 "  for (int i = 0; i < 129; i++) { double a = (double)i * 0.5; acc += a*a - sqrt(a+1.0); }\n"
                 "  printf(\"%.9f\\n\", acc); return 0; }\n")
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
            f.write(fpsrc)
            fpath = f.name
        try:
            ref = run([fpath]).stdout
            check("spatial unroll x4 fp: identical", run(["--par-unroll=4", fpath]).stdout == ref)
        finally:
            os.unlink(fpath)
    finally:
        os.unlink(upath)

    # 7. Loops that cannot be parallelized are skipped silently (still correct),
    #    rather than turning --parallel into a compile error.
    cases = {
        "global store": (
            "#include <stdio.h>\n"
            "static long g;\n"
            "int main(void){ int N=2000; for(int y=0;y<N;y++){ for(int x=0;x<100;x++) g += (y+x)&7; }"
            " printf(\"%ld\\n\", g); return 0; }\n",
            "stores to global memory"),
        "printf in loop": (
            "#include <stdio.h>\n"
            "int main(void){ int N=500; for(int y=0;y<N;y++){ for(int x=0;x<100;x++){ if(x==7) printf(\".\"); } }"
            " return 0; }\n",
            "impure extern 'printf'"),
        "impure callee": (
            "#include <stdio.h>\n"
            "static int g_hits;\n"
            "static int bump(int v){ g_hits++; return v+1; }\n"
            "int main(void){ int N=500; long acc=0; for(int y=0;y<N;y++){ for(int x=0;x<100;x++) acc += bump(x); }"
            " printf(\"%ld %d\\n\", acc, g_hits); return 0; }\n",
            "writes shared state"),
    }
    for name, (src, _needle) in cases.items():
        with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
            f.write(src)
            path = f.name
        try:
            serial = run([path])
            par = run(["--parallel", path])
            nl = run(["--parallel", "--netlist", path])
            skipped = nl.stderr.count("IP Core: __cf_par_") == 0
            check(f"{name}: skipped, not raced",
                  par.returncode == 0 and serial.stdout == par.stdout and skipped,
                  f"rc={par.returncode} regions={nl.stderr.count('IP Core: __cf_par_')}")
        finally:
            os.unlink(path)

    # 5. The same unsafe programs still compile and run correctly without the flag.
    with tempfile.NamedTemporaryFile("w", suffix=".c", delete=False) as f:
        f.write("#include <stdio.h>\nstatic long g;\n"
                "int main(void){ int N=2000; for(int y=0;y<N;y++){ for(int x=0;x<100;x++) g += (y+x)&7; }"
                " printf(\"%ld\\n\", g); return 0; }\n")
        path = f.name
    try:
        r = run([path])
        check("unsafe loop still compiles serially", r.returncode == 0 and r.stdout.strip() != "")
    finally:
        os.unlink(path)

    # 6. Standalone native executable with --parallel produces identical output.
    if platform.machine().lower() in ("arm64", "aarch64"):
        with tempfile.TemporaryDirectory() as td:
            exe = os.path.join(td, "ray_par")
            bld = run(["--parallel", "-o", exe, ray, "-lm"])
            if bld.returncode == 0 and os.access(exe, os.X_OK):
                er = subprocess.run([exe], capture_output=True, text=True, timeout=120)
                check("raytracer: standalone native --parallel == serial",
                      er.returncode == 0 and er.stdout == ray_serial,
                      f"rc={er.returncode}")
            else:
                check("raytracer: standalone native --parallel build", False,
                      f"rc={bld.returncode} err={bld.stderr.strip()}")

    print(f"\n{'all parallel tests passed' if fails == 0 else f'{fails} failure(s)'}")
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
