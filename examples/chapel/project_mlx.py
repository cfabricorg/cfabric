"""Use the generated Chapel projection as an MLX custom Metal kernel."""
from pathlib import Path
import subprocess


def make_project(mx):
    root = Path(__file__).resolve().parents[2]
    metal = subprocess.check_output([
        root / "cfabric", "--gpu=metal", "--gpu-auto-loop", "--gpu-kernel=project",
        root / "examples/chapel/project.chpl",
    ], text=True)
    if "void cf_mlx_0(" not in metal:
        raise RuntimeError("The installed compiler did not emit an MLX helper")
    kernel = mx.fast.metal_kernel(
        name="chapel_project",
        input_names=["features", "weights"],
        output_names=["result"],
        header="#define CFABRIC_MLX 1\n" + metal + "\n#undef CFABRIC_MLX\n",
        source="""
            uint rows = weights_shape[0];
            uint64_t args[5] = {
                (uint64_t)features, (uint64_t)weights, (uint64_t)result,
                (uint64_t)rows, (uint64_t)weights_shape[1]
            };
            cf_mlx_0(args, thread_position_in_grid.x, rows);
        """,
        ensure_row_contiguous=True,
    )

    def project(x, w):
        if x.ndim != 1 or w.ndim != 2 or x.shape[0] != w.shape[1]:
            raise ValueError("expected features[K] and weights[M,K]")
        if x.dtype != mx.float32 or w.dtype != mx.float32:
            raise TypeError("project requires float32 inputs")
        m, k = w.shape
        if max(m, k) > 2**31 - 1:
            raise ValueError("dimensions must fit the Chapel int(32) ABI")
        if not m or not k:
            return mx.zeros((m,), dtype=mx.float32)
        return kernel(
            inputs=[x, w], grid=(m, 1, 1), threadgroup=(min(m, 128), 1, 1),
            output_shapes=[(m,)], output_dtypes=[mx.float32],
        )[0]

    return project


if __name__ == "__main__":
    import mlx.core as mx

    project = make_project(mx)
    for m, k in [(0, 7), (7, 0), (64, 64), (257, 513), (1024, 1024)]:
        x = (mx.arange(k) % 7 - 3).astype(mx.float32)
        w = (mx.arange(m * k) % 13 - 6).astype(mx.float32).reshape(m, k)
        expected = w @ x if m and k else mx.zeros((m,), dtype=mx.float32)
        if not mx.array_equal(project(x, w), expected).item():
            raise AssertionError((m, k))
    print("Chapel projection passed on MLX")
