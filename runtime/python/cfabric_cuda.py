"""Launch CFabric PTX with the CUDA driver and packed device argument slots."""
import ctypes as C
from contextlib import contextmanager
import weakref


def check(status):
    if status:
        raise RuntimeError(f'CUDA driver error {status}')


class Device:
    """One CUDA device. Retain its primary context only when launching."""

    def __init__(self, driver=None, *, ordinal=0):
        if not 0 <= ordinal < 2**31:
            raise ValueError('expected a nonnegative CUDA device ordinal')
        self.cu = cu = driver or C.CDLL('libcuda.so.1')
        check(cu.cuInit(0))
        self.device = C.c_int()
        check(cu.cuDeviceGet(C.byref(self.device), ordinal))
        self.ctx = None
        major, minor, version = C.c_int(), C.c_int(), C.c_int()
        check(cu.cuDeviceComputeCapability(C.byref(major), C.byref(minor), self.device))
        check(cu.cuDriverGetVersion(C.byref(version)))
        self.sm = 10*major.value + minor.value
        self.version = version.value

    def identity(self):
        """Use a stable identity even if the visible device order changes."""
        name, uuid = C.create_string_buffer(256), (C.c_ubyte * 16)()
        check(self.cu.cuDeviceGetName(name, len(name), self.device))
        get_uuid = getattr(self.cu, 'cuDeviceGetUuid_v2', None) or self.cu.cuDeviceGetUuid
        check(get_uuid(C.byref(uuid), self.device))
        return dict(name=name.value.decode(), uuid=bytes(uuid).hex(), sm=self.sm, driver=self.version)

    @contextmanager
    def _active(self):
        if self.ctx is None:
            ctx = C.c_void_p()
            release = getattr(self.cu, 'cuDevicePrimaryCtxRelease_v2', None) or self.cu.cuDevicePrimaryCtxRelease
            check(self.cu.cuDevicePrimaryCtxRetain(C.byref(ctx), self.device))
            weakref.finalize(self, release, self.device)
            self.ctx = ctx
        check(self.cu.cuCtxPushCurrent_v2(self.ctx))
        try:
            yield
        finally:
            check(self.cu.cuCtxPopCurrent_v2(C.byref(C.c_void_p())))

    def run(self, ptx, buffers, slots, blocks, threads, repeat=None, readback=None):
        """Pass packed array indices as tuples (buffer number, byte offset)."""
        self.run_sequence([(ptx, slots, blocks, threads)], buffers, repeat, readback)

    def run_sequence(self, kernels, buffers, repeat=None, readback=None):
        """Run (ptx, slots, blocks, threads) steps on the same device buffers.

        Run once, then call repeat(launch) if supplied. Each launch(count)
        repeats the whole sequence on the default stream and synchronizes
        once after the last step.
        """
        with self._active():
            self._run(kernels, buffers, repeat, readback)

    def _run(self, kernels, buffers, repeat, readback):
        cu = self.cu
        allocations, modules, launches = [], [], []

        def upload(buf):
            ptr = C.c_uint64()
            size = C.c_size_t(C.sizeof(buf))
            check(cu.cuMemAlloc_v2(C.byref(ptr), size))
            allocations.append(ptr)
            check(cu.cuMemcpyHtoD_v2(ptr, buf, size))
            return ptr

        try:
            data = [upload(buf) for buf in buffers]
            zero = C.c_uint64()
            for ptx, slots, blocks, threads in kernels:
                mod, fn = C.c_void_p(), C.c_void_p()
                check(cu.cuModuleLoadData(C.byref(mod), ptx.encode()))
                modules.append(mod)
                check(cu.cuModuleGetFunction(C.byref(fn), mod, b'cf_k_0'))
                args = (C.c_uint64 * 256)()
                for i, v in enumerate(slots):
                    args[i] = data[v[0]].value+v[1] if isinstance(v, tuple) else v
                # The allocations list keeps every argument pointer alive.
                params = (C.c_void_p * 2)(C.addressof(upload(args)), C.addressof(zero))
                launches.append((fn, blocks, threads, params))

            def launch(count):
                for _ in range(count):
                    for fn, blocks, threads, params in launches:
                        check(cu.cuLaunchKernel(fn, blocks, 1, 1, threads, 1, 1, 0, None, params, None))
                check(cu.cuCtxSynchronize())

            launch(1)
            if repeat:
                repeat(launch)
            for i in range(len(buffers)) if readback is None else readback:
                buf = buffers[i]
                check(cu.cuMemcpyDtoH_v2(buf, data[i], C.c_size_t(C.sizeof(buf))))
        finally:
            for ptr in allocations:
                check(cu.cuMemFree_v2(ptr))
            for mod in modules:
                check(cu.cuModuleUnload(mod))
