#!/usr/bin/env python3
"""DYNAMO frontend checks: simulation math, World2 smoke, run selection."""
import math
import os
import subprocess
import sys
import tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
CFABRIC = os.path.join(ROOT, "cfabric")
EXAMPLES = os.path.join(ROOT, "examples", "dynamo")


def run(args, env=None, cwd=None):
    e = dict(os.environ)
    if env:
        e.update(env)
    return subprocess.run([CFABRIC] + args, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, env=e, cwd=cwd)


def csv_rows(path):
    r = run([path], env={"CF_DYNAMO_CSV": "1"})
    if r.returncode != 0:
        sys.exit(f"FAIL {path}: {r.stderr}")
    lines = [l for l in r.stdout.splitlines() if l.strip()]
    header = lines[0].split(";")
    rows = []
    for line in lines[1:]:
        if line.startswith("TIME;"):
            break          # first print job only
        rows.append(dict(zip(header, [float(x) for x in line.split(";")])))
    return header, rows


def test_epidemic():
    """Compare against an independent Euler simulation of the same model."""
    _, rows = csv_rows(os.path.join(EXAMPLES, "epidemic.dyn"))
    dt, cont, dur, pop = 0.25, 0.0005, 5.0, 1000.0
    ill, t, expect = 1.0, 0.0, {}
    while t <= 60.0 + 1e-9:
        susc = pop - ill
        expect[round(t, 9)] = (ill, susc, susc * ill * cont, ill / dur)
        ill += dt * (susc * ill * cont - ill / dur)
        t += dt
    for row in rows:
        key = round(row["TIME"], 9)
        assert key in expect, row["TIME"]
        ill_e, susc_e, inf_e, rec_e = expect[key]
        assert abs(row["ILL"] - ill_e) < 1e-6 * max(1.0, ill_e), (key, row["ILL"], ill_e)
        assert abs(row["SUSC"] - susc_e) < 1e-6 * max(1.0, susc_e), (key, row["SUSC"], susc_e)
        assert abs(row["INF"] - inf_e) < 1e-6 * max(1.0, inf_e), (key, row["INF"], inf_e)
        assert abs(row["REC"] - rec_e) < 1e-6 * max(1.0, rec_e), (key, row["REC"], rec_e)


def test_world2():
    """Golden values from the classic World2 run (bfix interpreter)."""
    header, rows = csv_rows(os.path.join(EXAMPLES, "world2.dyn"))
    assert header == ["TIME", "P", "POLR", "CI", "QL", "NR"], header
    assert len(rows) == 51, len(rows)
    golden = [
        (0, {"TIME": 1900, "P": 1.65e9, "POLR": 0.055556, "CI": 4e8, "QL": 0.611596, "NR": 9e11}),
        (24, {"TIME": 1996, "P": 4806447454.857359, "POLR": 2.056290,
              "CI": 6261970509.200855, "QL": 0.850554, "NR": 663068170486.858521}),
        (50, {"TIME": 2100, "P": 3699743304.619386, "POLR": 2.587414,
              "CI": 6010240443.620042, "QL": 0.549405, "NR": 278240024069.047913}),
    ]
    for i, want in golden:
        for key, val in want.items():
            got = rows[i][key]
            tol = 1e-4 * max(1.0, abs(val))
            assert abs(got - val) <= tol, (i, key, got, val)


def test_printed_table():
    r = run([os.path.join(EXAMPLES, "epidemic.dyn")])
    assert r.returncode == 0, r.stderr
    text = r.stdout
    assert "PRINT ILL,SUSC,INF,REC" in text
    assert "Print results for run 'EPIDEMIC'" in text
    assert "TIME" in text and "ILL" in text
    # classic scale row, e.g. "E+00"
    assert any("E+0" in line for line in text.splitlines()), text[:400]


def test_run_selector():
    r = run([os.path.join(EXAMPLES, "runs", "standard.dyn")])
    assert r.returncode == 0, r.stderr
    assert r.stdout.count("Print results for run") == 1, r.stdout[:400]
    assert "STANDARD" in r.stdout


def test_bad_card():
    with tempfile.NamedTemporaryFile("w", suffix=".dyn", delete=False) as f:
        f.write("*     BROKEN\nQ     SOMETHING=1\nRUN   X\n")
        path = f.name
    try:
        r = run([path])
        assert r.returncode != 0, r.stdout
        assert "unknown card" in r.stderr, r.stderr
    finally:
        os.unlink(path)


def test_chart():
    """PLOT cards produce a rendered SVG chart next to the run."""
    tmp = tempfile.mkdtemp()
    r = run([os.path.join(EXAMPLES, "epidemic.dyn")], cwd=tmp)
    assert r.returncode == 0, r.stderr
    svgs = sorted(f for f in os.listdir(tmp) if f.startswith("dynamo_") and f.endswith(".svg"))
    assert svgs, os.listdir(tmp)
    text = open(os.path.join(tmp, svgs[0])).read()
    assert "<svg" in text and "polyline" in text and "</svg>" in text, text[:300]
    for f in svgs:
        os.unlink(os.path.join(tmp, f))
    os.rmdir(tmp)


def test_graph():
    """--dynamo-graph writes an SVG dependency graph per run."""
    tmp = tempfile.mkdtemp()
    r = run(["--dynamo-graph=g", os.path.join(EXAMPLES, "epidemic.dyn")], cwd=tmp)
    assert r.returncode == 0, r.stderr
    svgs = sorted(f for f in os.listdir(tmp) if f.startswith("g_") and f.endswith(".svg"))
    assert svgs, os.listdir(tmp)
    text = open(os.path.join(tmp, svgs[0])).read()
    assert "<svg" in text and "</svg>" in text, text[:300]
    assert "ILL" in text and "SUSC" in text, text[:300]
    assert "<polyline" in text, "expected edges in the graph"
    for f in os.listdir(tmp):
        os.unlink(os.path.join(tmp, f))
    os.rmdir(tmp)


def main():
    if not os.path.exists(CFABRIC):
        sys.exit(f"missing {CFABRIC}; run make first")
    test_epidemic()
    test_world2()
    test_printed_table()
    test_chart()
    test_graph()
    test_run_selector()
    test_bad_card()
    print("dynamo tests: ok")


if __name__ == "__main__":
    main()
