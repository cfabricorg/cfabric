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


if __name__ == "__main__":
    test_slots()
    test_calls()
    print("Demand tests passed")
