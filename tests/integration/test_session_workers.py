"""Run after make session-workers. Verify concurrent use of isolated compilers."""
from concurrent.futures import ThreadPoolExecutor
import ctypes as c
from pathlib import Path
import platform
from threading import Barrier, BrokenBarrierError

from test_api_lifetime import ROOT, lib, fn, test_sessions, test_diagnostics


def main():
    name = 'libcfabric.dylib' if platform.system() == 'Darwin' else 'libcfabric.so'
    lib.cf_session_add_worker.argtypes = [c.c_char_p]
    assert lib.cf_session_add_worker(bytes(Path(ROOT) / name)) == -1
    assert lib.cf_session_add_worker(b'relative/path') == -1
    for i in range(1, 4):
        path = bytes(Path(ROOT) / 'build' / 'workers' / str(i) / name)
        assert lib.cf_session_add_worker(path) == 0
        assert lib.cf_session_add_worker(path) == -1

    # A callback is delivered with its workspace still held. A shared
    # compiler lock cannot pass this barrier, even on a single-core host.
    barrier = Barrier(4, timeout=5)
    arrived = set()

    @c.CFUNCTYPE(None, c.c_void_p, c.c_void_p)
    def rendezvous(diagnostic, user):
        try:
            barrier.wait()
            arrived.add(user)
        except BrokenBarrierError:
            pass

    def exercise(i):
        s = c.c_void_p(lib.cf_session_create())
        assert s
        try:
            lib.cf_session_set_diagnostic_handler(s, rendezvous, c.c_void_p(i))
            assert lib.cf_session_compile(s, b'int bad( {') == -1
            lib.cf_session_set_diagnostic_handler(s, None, None)
            assert lib.cf_session_last_error(s)
            for k in range(20):
                source = f'int x={100*i+k}; int get(void){{return x;}}'.encode()
                assert lib.cf_session_compile(s, source) == 0, lib.cf_session_last_error(s)
                assert fn(lib.cf_session_get_fn(s, b'get'))() == 100*i+k
        finally:
            lib.cf_session_destroy(s)

    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(exercise, range(1, 5)))
    assert arrived == {1, 2, 3, 4}, arrived
    test_sessions()
    test_diagnostics()
    print('Four overlapping compiler sessions, JIT results, links, TLS and diagnostics passed')


if __name__ == '__main__':
    main()
