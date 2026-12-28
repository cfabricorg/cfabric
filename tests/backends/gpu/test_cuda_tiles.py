"""Compile offline everywhere, then exercise the available CUDA device via dlopen."""
import ctypes as C
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / 'cfabric'


def compile_ptx(path, source, *flags):
    inputs = [source] if isinstance(source, Path) else ['-e', source]
    subprocess.run([CF, '--gpu=cuda', '-I'+str(ROOT/'include'), *flags, *inputs, '-o', path],
                   check=True)
    ptx = path.read_text()
    if shutil.which('ptxas'):
        arch = ptx.split('.target ')[1].split()[0]
        if arch in subprocess.check_output(['ptxas', '--help'], text=True):
            subprocess.run(['ptxas', '-arch='+arch, path, '-o', path.with_suffix('.cubin')],
                           check=True)
    return ptx


def check(status):
    if status:
        raise RuntimeError(f'CUDA driver error {status}')


class Device:
    def __init__(self, driver):
        self.cu = driver
        self.ctx = C.c_void_p()
        check(driver.cuDevicePrimaryCtxRetain(C.byref(self.ctx), 0))
        check(driver.cuCtxSetCurrent(self.ctx))
        major, minor, version = C.c_int(), C.c_int(), C.c_int()
        check(driver.cuDeviceComputeCapability(C.byref(major), C.byref(minor), 0))
        check(driver.cuDriverGetVersion(C.byref(version)))
        self.sm = 10*major.value + minor.value
        self.version = version.value

    def run(self, ptx, buffers, slots, blocks, threads):
        """Pass packed array indices as tuples (buffer number, byte offset)."""
        cu = self.cu
        mod, fn = C.c_void_p(), C.c_void_p()
        check(cu.cuModuleLoadData(C.byref(mod), ptx.encode()))
        allocations = []
        try:
            check(cu.cuModuleGetFunction(C.byref(fn), mod, b'cf_k_0'))
            args = (C.c_uint64 * 256)()
            for buf in [*buffers, args]:
                ptr = C.c_uint64()
                check(cu.cuMemAlloc_v2(C.byref(ptr), C.c_size_t(C.sizeof(buf))))
                allocations.append(ptr)
                if buf is args:
                    for i, v in enumerate(slots):
                        args[i] = allocations[v[0]].value+v[1] if isinstance(v, tuple) else v
                check(cu.cuMemcpyHtoD_v2(ptr, buf, C.c_size_t(C.sizeof(buf))))
            zero = C.c_uint64()
            params = (C.c_void_p * 2)(C.addressof(allocations[-1]), C.addressof(zero))
            check(cu.cuLaunchKernel(fn, blocks, 1, 1, threads, 1, 1, 0, None, params, None))
            check(cu.cuCtxSynchronize())
            for buf, ptr in zip(buffers, allocations):
                check(cu.cuMemcpyDtoH_v2(buf, ptr, C.c_size_t(C.sizeof(buf))))
        finally:
            for ptr in allocations:
                check(cu.cuMemFree_v2(ptr))
            check(cu.cuModuleUnload(mod))


def blackwell(tmp, gpu):
    source = """#include "cf_cuda.h"
    void fp4(unsigned long long *out) {
        unsigned i=__cf_tid();
        out[2*i]=cf_cuda_unpack_e2m1x4(i);
        out[2*i+1]=cf_cuda_scaled_e2m1x4(i,i%127);
    }"""
    bad = subprocess.run([CF, '--gpu=cuda', '-I'+str(ROOT/'include'), '-e', source,
                          '-o', tmp/'bad.ptx'], capture_output=True, text=True)
    assert bad.returncode and '--gpu-sm' in bad.stderr
    for sm in (100, 110, 120):
        ptx = compile_ptx(tmp/f'fp4-{sm}.ptx', source, f'--gpu-sm={sm}a')
        assert f'.target sm_{sm}a' in ptx and 'cvt.rn.f16x2.e2m1x2' in ptx
        assert 'cvt.rn.f16x2.e4m3x2' in ptx and 'prmt.' not in ptx
        if not gpu or gpu.sm != sm or gpu.version < 13000:
            continue
        out = (C.c_uint16 * (65536*8))()
        gpu.run(ptx, [out], [(0, 0)], 512, 128)
        mag = (0., .5, 1., 1.5, 2., 3., 4., 6.)
        for i in range(65536):
            exp, mant = divmod(i % 127, 8)
            scale = (8+mant)*2.**(exp-10) if exp else mant/512.
            for j in range(4):
                v = i >> (4*j)
                value = mag[v & 7] * (-1 if v & 8 else 1)
                for k, x in enumerate((value, value*scale)):
                    bits, = struct.unpack('<H', struct.pack('<e', x))
                    assert out[8*i+4*k+j] == bits, (i, j, k)
        print(f'sm_{sm}a native and scaled E2M1 passed')


def test_cuda_tiles():
    try:
        cu = C.CDLL('libcuda.so.1')
    except OSError:
        cu = None
    gpu = Device(cu) if cu and cu.cuInit(0) == 0 else None
    with tempfile.TemporaryDirectory() as d:
        blackwell(Path(d), gpu)
    if not gpu:
        print('CUDA tile compilation passed, no CUDA device')


if __name__ == '__main__':
    test_cuda_tiles()
