"""Run directly on an Apple GPU with MLX installed."""
from pathlib import Path
import sys


def main():
    import mlx.core as mx
    examples = Path(__file__).resolve().parents[3] / "examples/chapel"
    sys.path.insert(0, str(examples))
    from project_mlx import compile_kernel, make_project
    mx.random.seed(42)
    project = make_project(mx, cooperative="tune")
    batch = compile_kernel(examples/"project_batch.chpl", "project_batch",
                           cooperative="tune", simdgroup_matrix=True)
    for kernel, shapes in ((project, [(64, 64), (257, 513), (1024, 1024)]),
                           (batch, [(4, 64, 32), (16, 512, 512), (9, 128, 128), (32, 2048, 1024)])):
        for shape in shapes:
            m, n = shape[-2:]
            x = mx.random.uniform(-1, 1, shape[:-2]+(n,))
            w = mx.random.uniform(-1, 1, (m, n))
            if kernel is batch:
                w = w.astype(mx.bfloat16)
            for _ in range(2):
                result = kernel(x, w)
                assert mx.allclose(result, x @ w.astype(mx.float32).T, atol=1e-3, rtol=1e-4).item()
        assert len(kernel.schedules) == len(shapes)
        for key, choice in kernel.schedules.items():
            print(key, choice, kernel.timings_us[key])


if __name__ == "__main__":
    main()
