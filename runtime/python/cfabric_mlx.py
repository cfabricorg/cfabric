"""Bind a CFabric Chapel grid to MLX without staging device buffers."""
from hashlib import sha256
from pathlib import Path
import re
import subprocess

import mlx.core as mx

_TYPES = {"f32": mx.float32, "f16": mx.float16, "bf16": mx.bfloat16,
          "u16": mx.uint16, "i32": mx.int32, "i64": mx.int64}


def compile_kernel(source, name, *, shapes=None, compiler=None, cooperative=True,
                   simdgroup_matrix=False, config=None, module_dirs=(), cache_dir=None):
    """Compile with Chapel settings and an optional shared Metal source cache."""
    flags = []
    if cache_dir is not None:
        flags.append("--gpu-cache=" + str(cache_dir))
    for directory in module_dirs:
        flags.extend(["-M", directory])
    for key, value in (config or {}).items():
        if isinstance(value, bool):
            value = "true" if value else "false"
        flags.append(f"-s{key}={value}")
    compiler = compiler or Path(__file__).resolve().parents[2] / "cfabric"
    metal = subprocess.check_output(
        [compiler, "--gpu=metal", "--gpu-auto-loop", "--gpu-kernel=" + name, *flags, source],
        text=True)
    grid = re.search(r"^// cf_grid (\w+) (\d+)( matrix)?$", metal, re.M)
    helper = re.search(r"void (cf_mlx_\d+)\(", metal)
    if not grid or not helper:
        raise ValueError("expected a structured Chapel Metal grid")
    extent, lanes, matrix_grid = grid.groups()
    lanes = int(lanes) if cooperative else 1
    tile = re.search(r"^// cf_row_tile (\d+) (\w+)$", metal, re.M) if cooperative else None
    args = [line.split()[2:] for line in metal.splitlines() if line.startswith("// cf_arg ")]
    inputs = []
    dims = {}
    outputs = []
    dense = False
    shapes = dict(shapes or {})
    matrix = re.search(r"^// cf_matrix (\w+) (\w+) (\w+) (\w+)$", metal, re.M)
    if bool(matrix_grid) != bool(matrix):
        raise ValueError("incomplete matrix grid metadata")
    if simdgroup_matrix:
        if not (cooperative and matrix and "// cf_simdgroup_matrix 8 8 8\n" in metal):
            raise ValueError("simdgroup_matrix requires a cooperative dense matrix grid")
        metal = "#define CFABRIC_SIMDGROUP_MATRIX 1\n" + metal + "\n#undef CFABRIC_SIMDGROUP_MATRIX\n"
    if matrix:
        x, w, batch, cols = matrix.groups()
        for arg, axes in ((x, (batch, cols)), (w, (extent, cols))):
            if tuple(shapes.setdefault(arg, axes)) != axes:
                raise ValueError(f"inconsistent matrix shape for {arg}")
    for kind, arg, dtype, *axes in args:
        if kind == "out":
            outputs.append(_TYPES[dtype])
        if kind != "in":
            continue
        if not axes:
            dense = True
            axes = shapes.pop(arg, ())
            if not axes:
                raise ValueError(f"missing shape for pointer {arg}")
        key = f"tensor{len(inputs)}"
        inputs.append((key, _TYPES[dtype], axes))
        for axis, dim in enumerate(axes):
            dims.setdefault(dim, f"{key}_shape[{axis}]")
    if shapes or len(outputs) != 1 or not inputs:
        raise ValueError("expected known input axes and one output")
    if dense and any(len(arg) > 3 for arg in args):
        raise ValueError("use either all strided views or all dense input pointers")
    if extent not in dims:
        raise ValueError("grid extent must be an input dimension")

    slots = []
    keys = iter(inputs)
    for kind, arg, dtype, *axes in args:
        if kind == "dim":
            if arg not in dims:
                raise ValueError(f"unbound dimension {arg}")
            slots.append(dims[arg])
        elif kind == "out":
            slots.append("result")
        else:
            key, _, _ = next(keys)
            slots.append(key)
            if axes:
                # MLX already advances the pointer to the start of a slice.
                slots.append("0")
                slots.extend(f"{key}_strides[{i}]" for i in range(len(axes)))
    packed = ", ".join(f"(uint64_t){slot}" for slot in slots)
    width = "threads_per_simdgroup" if lanes > 1 else "1"
    body = f"""
        uint64_t args[] = {{ {packed} }};
        {helper[1]}(args, thread_position_in_grid.x, threads_per_grid.x,
                   threads_per_threadgroup.x, {width});
    """
    digest = sha256((metal + body).encode()).hexdigest()[:16]
    kernel = mx.fast.metal_kernel(
        name="chapel_" + digest, input_names=[key for key, _, _ in inputs],
        output_names=["result"], ensure_row_contiguous=dense,
        header="#define CFABRIC_MLX 1\n" + metal + "\n#undef CFABRIC_MLX\n",
        source=body)

    def launch(*tensors):
        if len(tensors) != len(inputs):
            raise TypeError(f"expected {len(inputs)} inputs")
        sizes = {}
        for (key, dtype, axes), x in zip(inputs, tensors):
            if x.dtype != dtype:
                raise TypeError(f"{key} requires {dtype}")
            if x.ndim != len(axes):
                raise ValueError(f"{key} requires rank {len(axes)}")
            for dim, size in zip(axes, x.shape):
                if sizes.setdefault(dim, size) != size:
                    raise ValueError(f"inconsistent extent for {dim}")
                if size > 2**31 - 1:
                    raise OverflowError("dimension exceeds int(32)")
        rows = sizes[extent]
        shape = (sizes[batch], rows) if matrix else (rows,)
        # A zero-length dot can still have a bias or residual to add.
        if 0 in shape or (matrix and not sizes[cols] and len(inputs) == 2):
            return mx.zeros(shape, dtype=outputs[0])
        groups = rows
        if simdgroup_matrix and sizes[batch] >= 8 and rows % 8 == 0 and sizes[cols] % 8 == 0:
            tiles16 = (rows // 16) * (sizes[batch] // 16)
            if rows % 16 == 0 and sizes[batch] % 16 == 0 and tiles16 >= 64:
                groups = tiles16
            elif (rows % 16 == 0 and sizes[batch] % 16 == 0 and
                  (rows // 16) * (sizes[batch] // 8) >= 64):
                groups = (rows // 16) * (sizes[batch] // 8)
            else:
                groups = (rows // 8) * (sizes[batch] // 8)
        elif tile and rows % int(tile[1]) == 0 and sizes[tile[2]] % 4 == 0:
            groups //= int(tile[1])
            if matrix:
                # Supply more independent blocks for narrow projections.
                groups *= min((sizes[batch] + 3) // 4, max(1, 1024 // groups))
        threads = min(groups, (2**32 - 1) // lanes) * lanes
        return kernel(inputs=list(tensors), grid=(threads, 1, 1),
                      threadgroup=(min(threads, 128), 1, 1),
                      output_shapes=[shape], output_dtypes=outputs)[0]

    return launch
