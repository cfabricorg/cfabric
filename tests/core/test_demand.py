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


if __name__ == "__main__":
    test_slots()
    print("Demand tests passed")
