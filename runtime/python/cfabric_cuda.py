"""Launch CFabric PTX with the CUDA driver and packed device argument slots."""
import ctypes as C
from contextlib import ExitStack, contextmanager
from threading import get_ident
import weakref


_GRAPH_API = ('cuStreamCreate', 'cuStreamDestroy_v2', 'cuStreamBeginCapture_v2',
              'cuStreamEndCapture', 'cuGraphInstantiateWithFlags', 'cuGraphDestroy',
              'cuGraphLaunch', 'cuGraphExecDestroy')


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

    @property
    def supports_graphs(self):
        """Whether the driver exports all the entry points needed for replay."""
        return all(hasattr(self.cu, name) for name in _GRAPH_API)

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
        with self.session() as session:
            data = [session.upload(buf) for buf in buffers]
            launch = session.prepare(kernels, data)
            launch()
            if repeat:
                repeat(launch)
            for i in range(len(buffers)) if readback is None else readback:
                data[i].read(buffers[i])

    @contextmanager
    def session(self):
        """Keep allocations and modules alive with this device current on the calling thread."""
        with self._active(), ExitStack() as cleanup:
            session = _Session(self, cleanup)
            try:
                yield session
            finally:
                session.thread = None


class _Buffer:
    def __init__(self, owner, ptr, dtype):
        self.owner = owner
        self.ptr = ptr
        self.dtype = dtype
        self.size = C.c_size_t(C.sizeof(dtype))

    def _check(self, buf):
        self.owner.check_active()
        if not isinstance(buf, self.dtype):
            raise TypeError(f'expected {self.dtype.__name__}')

    def write(self, buf):
        self._check(buf)
        check(self.owner.device.cu.cuMemcpyHtoD_v2(self.ptr, buf, self.size))

    def read(self, buf):
        self._check(buf)
        check(self.owner.device.cu.cuMemcpyDtoH_v2(buf, self.ptr, self.size))
        return buf


def _release(fn, handle):
    check(fn(handle))


class _Session:
    def __init__(self, device, cleanup):
        self.device = device
        self.cleanup = cleanup
        self.thread = get_ident()
        self.zero = C.c_uint64()

    def check_active(self):
        if self.thread is None:
            raise RuntimeError('CUDA session is closed')
        if self.thread != get_ident():
            raise RuntimeError('use the CUDA session on its original thread')

    def empty(self, dtype):
        """Allocate a ctypes array on the device without a host copy."""
        self.check_active()
        if not isinstance(dtype, type) or not issubclass(dtype, C.Array) or not C.sizeof(dtype):
            raise TypeError('expected a nonempty ctypes array type')
        ptr = C.c_uint64()
        cu = self.device.cu
        check(cu.cuMemAlloc_v2(C.byref(ptr), C.c_size_t(C.sizeof(dtype))))
        self.cleanup.callback(_release, cu.cuMemFree_v2, ptr)
        return _Buffer(self, ptr, dtype)

    def upload(self, buf):
        data = self.empty(type(buf))
        data.write(buf)
        return data

    def prepare(self, kernels, buffers, *, graph=False):
        """Bind device buffers once and return a reusable synchronous launch function."""
        return self.prepare_chain([(kernels, buffers)], graph=graph)

    def prepare_chain(self, stages, *, graph=False):
        """Bind (kernels, buffers) stages, optionally capturing one full pass for replay."""
        self.check_active()
        if type(graph) is not bool:
            raise TypeError('graph must be a boolean')
        if graph and not self.device.supports_graphs:
            raise GraphCaptureError('CUDA driver lacks graph capture or replay support')
        cu = self.device.cu
        owners = {self}
        launches = []
        steps = ((step, buffers) for kernels, buffers in stages for step in kernels)
        for (ptx, slots, blocks, threads), buffers in steps:
            mod, fn = C.c_void_p(), C.c_void_p()
            check(cu.cuModuleLoadData(C.byref(mod), ptx.encode()))
            self.cleanup.callback(_release, cu.cuModuleUnload, mod)
            check(cu.cuModuleGetFunction(C.byref(fn), mod, b'cf_k_0'))
            args = (C.c_uint64 * 256)()
            for i, v in enumerate(slots):
                if isinstance(v, tuple):
                    index, offset = v
                    buf = buffers[index]
                    buf.owner.check_active()
                    if buf.owner.device is not self.device:
                        raise ValueError('CUDA buffer belongs to a different device')
                    if not 0 <= offset < buf.size.value:
                        raise ValueError('CUDA buffer offset out of range')
                    owners.add(buf.owner)
                    v = buf.ptr.value + offset
                args[i] = v
            # Cleanup holds each argument pointer alive until the session closes.
            ptr = self.upload(args).ptr
            params = (C.c_void_p * 2)(C.addressof(ptr), C.addressof(self.zero))
            launches.append((fn, blocks, threads, params))

        if not launches:
            raise ValueError('expected at least one CUDA kernel')

        launch = _Launch(self.device, owners, launches)
        self.cleanup.callback(launch._release_graph)
        if graph:
            launch.set_graph(True)
        return launch


class GraphCaptureError(RuntimeError):
    """Graph setup failed before replay. Direct launches are still available."""


class _Launch:
    """A sequence bound once, with optional capture on the same buffers and modules."""

    def __init__(self, device, owners, launches):
        self.device = device
        self._owners = owners
        self._launches = launches
        self._executable = None

    @property
    def graph(self):
        return self._executable is not None

    def _check_active(self):
        for owner in self._owners:
            owner.check_active()

    def _enqueue(self, stream):
        cu = self.device.cu
        for fn, blocks, threads, params in self._launches:
            check(cu.cuLaunchKernel(fn, blocks, 1, 1, threads, 1, 1, 0, stream, params, None))

    def _capture(self):
        """Capture on a temporary stream and retain only the executable graph."""
        cu = self.device.cu
        stream, graph, executable = C.c_void_p(), C.c_void_p(), C.c_void_p()
        with ExitStack() as setup:
            check(cu.cuStreamCreate(C.byref(stream), 1))  # CU_STREAM_NON_BLOCKING
            setup.callback(_release, cu.cuStreamDestroy_v2, stream)
            check(cu.cuStreamBeginCapture_v2(stream, 1))  # CU_STREAM_CAPTURE_MODE_THREAD_LOCAL
            try:
                self._enqueue(stream)
            finally:
                # End even a failed capture, preserving the original launch error.
                status = cu.cuStreamEndCapture(stream, C.byref(graph))
                if graph.value:
                    setup.callback(_release, cu.cuGraphDestroy, graph)
            check(status)
            if not graph.value:
                raise RuntimeError('CUDA capture returned no graph')
            check(cu.cuGraphInstantiateWithFlags(C.byref(executable), graph, C.c_uint64(0)))
            self._executable = executable

    def _release_graph(self):
        if self.graph:
            check(self.device.cu.cuGraphExecDestroy(self._executable))
            self._executable = None

    def set_graph(self, enabled):
        """Switch launch mode, releasing a captured graph when returning to direct calls."""
        self._check_active()
        if type(enabled) is not bool:
            raise TypeError('graph must be a boolean')
        if enabled == self.graph:
            return
        if not enabled:
            self._release_graph()
            return
        if not self.device.supports_graphs:
            raise GraphCaptureError('CUDA driver lacks graph capture or replay support')
        try:
            self._capture()
        except RuntimeError as error:
            self._release_graph()
            raise GraphCaptureError(str(error)) from error

    def __call__(self, count=1):
        self._check_active()
        if type(count) is not int or count < 1:
            raise ValueError('expected a positive CUDA launch count')
        cu = self.device.cu
        # Use the same default stream as the input copies for both paths.
        for _ in range(count):
            if self._executable is None:
                self._enqueue(None)
            else:
                check(cu.cuGraphLaunch(self._executable, None))
        check(cu.cuCtxSynchronize())
