#!/usr/bin/env python3
"""Compare observable results and the optimized IR with inlining disabled."""
import os
from pathlib import Path
import subprocess
import tempfile

CF = Path(__file__).resolve().parents[2] / "cfabric"


def compare(source, expected, lang="c"):
    dumps = []
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / ("sample." + lang)
        src.write_text(source)
        for skip in ("inline,demand", "inline"):
            env = dict(os.environ, CF_SKIP_PASS=skip)
            run = subprocess.run([CF, "--netlist", src], capture_output=True,
                                 text=True, timeout=15, env=env)
            assert run.returncode == 0 and run.stdout == expected, (run.stdout, run.stderr)
            dumps.append(run.stderr)
    return dumps


def test_slots():
    before, after = compare(r"""
#include <stdio.h>
int probe(int x, int n) {
    printf("%d ", x);
    x = n * 123;
    if (n > 0) { printf("p "); x = n+1; }
    else { printf("n "); x = n-1; }
    return x;
}
int main(void) {
    printf("%d\n", probe(3,-1));
    printf("%d\n", probe(2,1));
    return 0;
}
""", "3 n -2\n2 p 2\n")
    assert "val=123" in before and "val=123" not in after, (before, after)
    compare(r"""
#include <stdio.h>
int loop(int n) {
    int a = 5;
    for (int i = 0; i < n; i++) {
        if (i & 1) a = a * 2;
        else a = a + i;
    }
    return a;
}
int main(void) { printf("%d %d %d\n", loop(0), loop(3), loop(4)); return 0; }
""", "5 12 24\n")


def test_calls():
    before, after = compare(r"""
#include <stdio.h>
static int change(int a, int b) { printf("%d\n", a); return b * 42; }
static int pure(int n) { return n * n + 10; }
static int produce(void) { puts("effect"); return 17; }
int main(int argc, char **argv) {
    change(argc, argc * 13);
    pure(produce());
    return 0;
}
""", "1\neffect\n")
    assert "core=pure" in before and "core=pure" not in after
    assert "val=42" in before and "val=42" not in after
    assert "val=13" in before and "val=13" not in after
    compare(r"""
#include <stdio.h>
static int x;
static int effect(int a) { x += a; return a * 7; }
static int (*volatile fp)(int) = effect;
static void store(int *p) { *p = 13; }
int main(void) {
    int y = 0;
    effect(2);
    int v = fp(3);
    store(&y);
    printf("%d %d %d\n", x, v, y);
    return 0;
}
""", "5 21 13\n")


PAIR = """struct Pair { var x: Int; var y: Int }
func write(_ pair: inout Pair, _ n: Int) -> Int {
    pair.x = n * 13
    pair.y = n * 17
    return n * 19
}
var first = Pair(x: 0, y: 0)
write(&first, 2)
print(first.x)
"""


def test_outputs():
    before, after = compare(PAIR, "26\n", "swift")
    assert before.count("MUL ") == 3 and after.count("MUL ") == 1, (before, after)
    assert after.count("MEM_LD ") == 1
    assert after.count("MEM_ST ") < before.count("MEM_ST ")
    _, dead = compare(PAIR.replace("print(first.x)", "print(7)"), "7\n", "swift")
    assert "core=write" not in dead


def test_specialization():
    # The discarded-result calls share a clone. Its branches still print.
    _, ir = compare(r"""#include <stdio.h>
static int change(int a, int b) {
    if (a) puts("yes");
    else puts("no");
    return b * 73;
}
int main(int argc, char **argv){
    change(0,argc*13);
    change(1,argc*47);
    printf("%d\n",change(1, argc+1));
    return 0;
}
""", "no\nyes\nyes\n146\n")
    assert ir.count("core=change__demand_") == 2, ir
    assert ir.count("IP Core: change__demand_") == 1, ir
    assert "val=73" in ir and "val=13" not in ir and "val=47" not in ir
    _, ir = compare(PAIR + """
var second = Pair(x: 0, y: 0)
print(write(&second, 3))
print(second.y)
""", "26\n57\n51\n", "swift")
    original, clone = ir.split("=== IP Core: write__demand_")
    assert original.count("MUL ") == 2 and clone.count("MUL ") == 1, ir
    assert "val=13" in clone and "val=17" not in clone and "val=19" not in clone


def test_parameter_join():
    compare(r"""
struct State { var value: Int }
func clear(_ flag: Bool, _ state: inout State) {
    if flag { state.value = 0 }
}
var state = State(value: 42)
clear(false, &state)
print(state.value)
clear(true, &state)
print(state.value)
""", "42\n0\n", "swift")


def test_argument_suffix():
    before, after = compare(r"""
#include <stdio.h>
static int side(void) { puts("evaluated"); return 3; }
static int sum(int a,int b,int c,int d,int e,int f,int g,int h,int i,int unused) {
    return a+b+c+d+e+f+g+h+i;
}
int main(int argc, char **argv) {
    /* Keep the last used argument dynamic so folding cannot erase the entire suffix. */
    printf("%d\n", sum(1,2,3,4,5,6,7,8,argc+8,side()));
    return 0;
}
""", "evaluated\n45\n")
    assert before.count(" ARG ") == after.count(" ARG ") + 1, (before, after)


def test_pointer_outputs():
    before, after = compare(r"""
#include <stdio.h>
static int split(int a, int *out) { *out = a * 137; return a+2; }
static int ignored(int n) { int tmp; return split(n, &tmp); }
static int used(int n) { int tmp; int r = split(n, &tmp); return r + tmp; }
int main(void) {
    printf("%d %d\n", ignored(3), used(4));
    return 0;
}
""", "5 554\n")
    assert "__demand_" not in before
    original, clone = after.split("=== IP Core: split__demand_")
    assert "MEM_ST" in original and "MEM_ST" not in clone and "MUL " not in clone, after
    # In/out, escaped addresses, and volatile outputs remain observable.
    _, ir = compare(r"""
#include <stdio.h>
static int *saved;
static int reread(int *p) { *p = 13; return *p + 2; }
static void publish(int *p) { *p = 17; saved = p; }
static void ordered(volatile int *p) { *p = 19; }
static int test(void) { int tmp; publish(&tmp); return *saved; }
static void io(void) { volatile int tmp; ordered(&tmp); }
int main(void) {
    int tmp;
    printf("%d %d\n", reread(&tmp), test());
    io();
    return 0;
}
""", "15 17\n")
    assert "core=ordered" in ir and "val=19" in ir, ir


def test_frontends():
    for lang, source, expected in [
        ("pl", 'sub spare { my ($n) = @_; return $n * 113; } spare(7); print "ok\\n";', "ok\n"),
        ("lua", 'local function spare(n) return n*113 end spare(7) print(123)', "123\n"),
    ]:
        before, after = compare(source, expected, lang)
        assert "spare" in before and "spare" not in after, (before, after)
    before, after = compare(r"""
#include <stdio.h>
static double combine(int a, double b, int c, double d) { return a + d; }
int main(int argc, char **argv) {
    printf("%.1f\n", combine(argc, argc * 1.5, argc * 113, 3.5));
    return 0;
}
""", "4.5\n")
    assert "val=113" in before and "val=113" not in after, (before, after)


if __name__ == "__main__":
    test_slots()
    test_calls()
    test_outputs()
    test_specialization()
    test_parameter_join()
    test_argument_suffix()
    test_pointer_outputs()
    test_frontends()
    print("Demand tests passed")
