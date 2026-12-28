"""Exercise generated Chapel bindings on MLX and Apple Metal."""
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[1] / "runtime/python"))
from cfabric_mlx import compile_kernel


def make_project(mx, dtype=None, *, cooperative=True):
    """Use a dense projection with FP32 features and optionally packed weights."""
    suffix = {mx.float32: "", mx.float16: "_fp16", mx.bfloat16: "_bf16"}[dtype or mx.float32]
    return compile_kernel(HERE / f"project{suffix}.chpl", "project",
                          shapes={"x": ("cols",), "w": ("rows", "cols")},
                          cooperative=cooperative)


def check_matrix_types(mx, path):
    """Check all native fragment combinations and a partial batch."""
    types = {mx.float32: ("real(32)", ""), mx.float16: ("uint(16)", "__builtin_cfabric_fp16"),
             mx.bfloat16: ("uint(16)", "__builtin_cfabric_bf16")}
    for xt, (xs, xload) in types.items():
        for wt, (ws, wload) in types.items():
            path.write_text(f"""
                use CTypes;
                extern proc __builtin_cfabric_fp16(bits: uint(16)): real(32);
                extern proc __builtin_cfabric_bf16(bits: uint(16)): real(32);
                export proc project_batch(x: c_ptrConst({xs}), w: c_ptrConst({ws}),
                            y: c_ptr(real(32)), rows: int(32), cols: int(32), batch: int(32)) {{
                    forall row in 0..<rows {{
                        foreach t in 0..<batch {{
                            y[t*rows + row] = + reduce [i in 0..<cols]
                                ({xload}(x[t*cols + i]) * {wload}(w[row*cols + i]));
                        }}
                    }}
                }}
            """)
            project = compile_kernel(path, "project_batch", simdgroup_matrix=True)
            for b, m in ((8, 24), (9, 32), (16, 32)):
                x = ((mx.arange(b*128) % 17 - 8) / 9).reshape(b, 128).astype(xt)
                w = ((mx.arange(m*128) % 23 - 11) / 13).reshape(m, 128).astype(wt)
                expected = x.astype(mx.float32) @ w.astype(mx.float32).T
                assert mx.allclose(project(x, w), expected, atol=1e-4).item(), (xt, wt, b, m)


if __name__ == "__main__":
    import mlx.core as mx

    for dtype in (mx.float32, mx.float16, mx.bfloat16):
        project = make_project(mx, dtype)
        for m, k in [(0, 7), (7, 0), (1, 1), (3, 31), (64, 64), (257, 513), (1024, 1024)]:
            x = (mx.arange(k) % 7 - 3).astype(mx.float32)
            w = (mx.arange(m * k) % 13 - 6).astype(dtype).reshape(m, k)
            expected = w.astype(mx.float32) @ x if m and k else mx.zeros((m,), dtype=mx.float32)
            if not mx.array_equal(project(x, w), expected).item():
                raise AssertionError((dtype, m, k))
        print("Chapel projection passed on MLX", dtype)

    for cooperative, mma in ((False, False), (True, False), (True, True)):
        batch = compile_kernel(HERE / "project_batch.chpl", "project_batch",
                               cooperative=cooperative, simdgroup_matrix=mma)
        for b, m, k in [(0, 7, 9), (4, 0, 4), (4, 8, 0), (3, 8, 32),
                        (1, 8, 128), (2, 8, 128), (3, 8, 128), (5, 8, 128),
                        (1, 7, 15), (4, 7, 128), (4, 8, 129), (4, 8, 128), (4, 16, 2880),
                        (7, 12, 72), (8, 8, 8), (9, 24, 128), (12, 40, 64),
                        (15, 16, 16), (16, 32, 24), (17, 16, 16), (24, 24, 32),
                        (32, 48, 128), (16, 15, 32), (16, 32, 33),
                        # Several 16-row strips, a partial input block and
                        # a grid too small to cover every input in one pass.
                        (11, 64, 128), (13, 68, 128), (21, 2048, 32)]:
            x = (mx.arange(b*k) % 7 - 3).astype(mx.float32).reshape(b, k)
            w = (mx.arange(m*k) % 13 - 6).astype(mx.bfloat16).reshape(m, k)
            expected = x @ w.astype(mx.float32).T if b*m*k else mx.zeros((b, m))
            assert mx.array_equal(batch(x, w), expected).item(), (b, m, k)
    try:
        compile_kernel(HERE / "project_batch.chpl", "project_batch",
                       cooperative=False, simdgroup_matrix=True)
    except ValueError:
        pass
    else:
        raise AssertionError("matrix operations require a cooperative grid")
    print("Chapel batched projection passed on MLX")

    for cooperative in (False, True):
        affine = compile_kernel(HERE / "project_residual.chpl", "project_residual",
                                shapes={"bias": ("rows",), "skip": ("batch", "rows")},
                                cooperative=cooperative)
        for b, m, k in ((1, 4, 8), (2, 8, 128), (3, 5, 17), (4, 12, 0),
                        (5, 16, 64), (8, 24, 32), (16, 32, 128)):
            x = (mx.arange(b*k) % 7 - 3).astype(mx.float32).reshape(b, k)
            w = (mx.arange(m*k) % 13 - 6).astype(mx.bfloat16).reshape(m, k)
            bias = mx.arange(m, dtype=mx.float32) / 4
            skip = mx.arange(b*m, dtype=mx.float32).reshape(b, m) / 8
            dot = x @ w.astype(mx.float32).T if k else mx.zeros((b, m))
            assert mx.array_equal(affine(x, w, bias, skip), (dot + bias) + skip).item(), (b, m, k)
    print("Chapel batched bias and residual passed on MLX")

    project = compile_kernel(HERE / "project_views.chpl", "project")
    x = mx.arange(204, dtype=mx.float32)[3::3]
    w = mx.arange(67 * 16, dtype=mx.float32).reshape(67, 16).T[1::2]
    assert mx.array_equal(project(x, w), w @ x).item()
    print("Chapel strided projection passed on MLX")
    for bad_x, error in ((x[:-1], ValueError), (x[:, None], ValueError),
                         (x.astype(mx.float16), TypeError)):
        try:
            project(bad_x, w)
        except error:
            continue
        raise AssertionError("invalid input accepted")

    # Exercise automatic binding and fused sums independently of projection.
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        check_matrix_types(mx, Path(d) / "matrix.chpl")
        path = Path(d) / "moments.chpl"
        path.write_text("""
            use CTypes;
            export proc moments(m: int(32), n: int(32),
                                const ref a: [0..<m, 0..<n] real(32),
                                out: c_ptr(real(32))) {
                forall r in 0..<m {
                    const sum = + reduce [i in 0..<n] a[r,i];
                    const squares = + reduce [j in 0..<n] a[r,j] * a[r,j];
                    out[r] = sum + squares;
                }
            }
        """)
        moments = compile_kernel(path, "moments")
        a = (w % 11).astype(mx.float32)
        assert mx.array_equal(moments(a), (a + a * a).sum(axis=1)).item()
        print("Chapel fused sums passed on MLX")
