"""Public library contracts across successive builds in one process."""
import ctypes as c
from pathlib import Path
import platform
import tempfile

from test_libcfabric import ROOT, load_lib

lib = load_lib(str(Path(ROOT) / ('libcfabric.dylib' if platform.system() == 'Darwin' else 'libcfabric.so')))
lib.cf_link_entry.restype = lib.cf_link_get_fn.restype = c.c_void_p
lib.cf_session_create.restype = c.c_void_p
lib.cf_session_compile.argtypes = [c.c_void_p, c.c_char_p]
lib.cf_session_last_error.argtypes = [c.c_void_p]
lib.cf_session_last_error.restype = c.c_char_p
lib.cf_session_get_fn.argtypes = [c.c_void_p, c.c_char_p]
lib.cf_session_get_fn.restype = c.c_void_p
lib.cf_session_add_symbol.argtypes = [c.c_void_p, c.c_char_p, c.c_void_p]
lib.cf_session_destroy.argtypes = [c.c_void_p]
lib.cf_session_destroy.restype = None
fn = c.CFUNCTYPE(c.c_int)


def strings(values):
    return (c.c_char_p * len(values))(*values)


def link(*sources, defs=(), includes=(), emit_only=False):
    with tempfile.TemporaryDirectory() as directory:
        paths = []
        for i, source in enumerate(sources):
            path = Path(directory) / f'unit{i}.c'
            path.write_text(source)
            paths.append(bytes(path))
        return lib.cf_link_files(strings(paths), len(paths), strings(includes),
                                 len(includes), strings(defs), len(defs), int(emit_only))


def test_visible_result():
    # The source caller discards the result. A JIT client still consumes it.
    assert lib.cf_compile(b"""
        static int seen;
        static __attribute__((noinline)) int record(int n, int scale) {
            seen = n;
            return n * scale;
        }
        int use(int n) { record(n, 2); return seen; }
    """) == 0, lib.cf_last_error()
    ptr = lib.cf_get_fn(b'record')
    assert ptr
    record = c.CFUNCTYPE(c.c_int, c.c_int, c.c_int)(ptr)
    assert record(6, 7) == 42


def test_lifetime():
    assert lib.cf_compile(b'int old(void){return 19;}') == 0
    old = fn(lib.cf_get_fn(b'old'))
    assert link('int main(void){return 73;}') == 0, lib.cf_last_error()
    entry = lib.cf_link_entry()
    assert old() == 19 and fn(entry)() == 73
    assert lib.cf_compile(b'int next(void){return 5;}') == 0
    new = fn(lib.cf_get_fn(b'next'))
    assert entry == lib.cf_link_entry() == lib.cf_link_get_fn(b'main')
    assert fn(entry)() == 73 and old() == 19 and new() == 5
    assert link('int main(void){return 42;}') == 0
    assert old() == 19 and new() == 5 and fn(lib.cf_link_entry())() == 42

    assert link('const char *msg="hello"; int main(void){return msg != 0;}', emit_only=True) == 0
    entry = fn(lib.cf_link_entry())
    assert lib.cf_compile(b'int next(void){return 9;}') == 0
    assert entry() == 0
    lib.cf_link_run_initializers()
    assert entry() == 1


def test_failure():
    assert lib.cf_compile(b'int partial(void){return 1;} int bad( {') == -1
    assert not lib.cf_get_fn(b'partial') and not lib.cf_code_bytes()
    assert link('int main(void){return 1;}', 'int bad( {') == -1
    assert not lib.cf_link_entry() and not lib.cf_link_get_fn(b'main')
    assert not lib.cf_link_code_size() and not lib.cf_data_size()
    assert lib.cf_compile(b'int valid(void){return 8;}') == 0
    assert fn(lib.cf_get_fn(b'valid'))() == 8


def test_definitions():
    a, b = 'int main(void){return 1;}', 'int main(void){return 2;}'
    for pair in [(a, b), (b, a), ('int x=1;', 'int x=2;')]:
        assert link(*pair) == -1
        assert all(w in lib.cf_last_error() for w in (b'duplicate', b'unit0.c', b'unit1.c'))
    assert link('static int x=1; int f(void){return x;}',
                'static int x=2; int g(void){return x;}') == 0
    assert link('int y;', 'int y;') == 0
    assert link('int a=1; int *pa=&a;', 'int b=2; int *pb=&b;') == 0


def test_linked_data():
    lib.cf_data_arena_ptr.restype = c.c_void_p
    assert link('int a=1; static int hidden=5; int first(void){return a+hidden;}',
                'int b=2; int second(void){return b+"abc"[0];}') == 0
    base = lib.cf_data_arena_ptr()
    for name in (b'a', b'b'):
        offset = lib.cf_global_offset(name)
        assert 0 <= offset < lib.cf_data_size()
        assert base + offset == lib.cf_link_get_fn(name)
    assert lib.cf_global_offset(b'first') == -1
    first, second = [fn(lib.cf_link_get_fn(n)) for n in (b'first', b'second')]
    assert (first(), second()) == (6, 99)
    lib.cf_reset_globals()
    assert (first(), second()) == (0, 97)
    assert link('int x=17; int main(void){return x;}') == 0
    assert fn(lib.cf_link_entry())() == 17
    assert link('int x; int main(void){return x;}') == 0
    assert fn(lib.cf_link_entry())() == 0
    assert link('__thread int t=3; int main(void){return ++t;}') == 0
    assert fn(lib.cf_link_entry())() == 4
    slot = lib.cf_link_get_fn(b't')
    lib.cf_reset_globals()
    assert lib.cf_link_get_fn(b't') == slot
    assert fn(lib.cf_link_entry())() == 1


def test_options():
    with tempfile.TemporaryDirectory() as directory:
        (Path(directory) / 'local_only.h').write_text('#define LOCAL 1\n')
        for bad in (False, True):
            unit = '#include "local_only.h"\nint x=LOCAL+LINK_ONLY;'
            assert link(unit + (' int bad( {' if bad else ''), defs=[b'LINK_ONLY=42'],
                        includes=[directory.encode()]) == (-1 if bad else 0)
            assert lib.cf_compile(b'#ifdef LINK_ONLY\n#error leaked\n#endif\nint ok;') == 0
            assert lib.cf_compile(b'#include "local_only.h"\nint x=LOCAL;') == -1


def test_limits():
    defs = [f'FLAG{i}'.encode() for i in range(65)]
    assert link('int x=FLAG63;', defs=defs[:64]) == 0
    assert link('int x;', defs=defs) == -1 and b'65' in lib.cf_last_error()
    assert link('int x;', defs=[b'N'*63+b'='+b'1'*127]) == 0
    for bad in [None, b'', b'=1', b'N'*64, b'X='+b'1'*128]:
        assert link('int x;', defs=[bad]) == -1 and b'definition 1' in lib.cf_last_error()


def test_parallel_setting():
    source = b"""
    void work(int *out, int n, int base) {
        for (int y = 0; y < n; y++) {
            int acc = 0;
            for (int x = 0; x < 4000; x++) acc += (y * x + base) & 31;
            out[y] = acc;
        }
    }
    """
    sizes = []
    for jobs in (0, 4, 0):
        lib.cf_set_parallel_threads(jobs)
        assert lib.cf_compile(source) == 0, lib.cf_last_error()
        sizes.append(lib.cf_code_bytes())
        work = c.CFUNCTYPE(None, c.POINTER(c.c_int), c.c_int, c.c_int)(lib.cf_get_fn(b'work'))
        out = (c.c_int * 64)()
        work(out, len(out), 7)
        assert out[0] == 28000 and out[1] == 62000
    assert sizes[0] == sizes[2] and sizes[1] != sizes[0], sizes


def test_sessions():
    from concurrent.futures import ThreadPoolExecutor
    assert lib.cf_compile(b'int legacy(void){return 3;}') == 0
    a, b = lib.cf_session_create(), lib.cf_session_create()
    assert a and b
    callbacks = [fn(lambda: 37), fn(lambda: 53)]
    for s, cb in zip((a, b), callbacks):
        assert lib.cf_session_add_symbol(s, b'host_fn', cb) == 0

    def build(s):
        for i in range(10):
            assert lib.cf_session_compile(s, b'extern int host_fn(void); int get(void){return host_fn();}') == 0
        return fn(lib.cf_session_get_fn(s, b'get'))

    with ThreadPoolExecutor(max_workers=2) as pool:
        first, second = pool.map(build, (a, b))
    assert (first(), second()) == (37, 53)
    assert lib.cf_session_compile(a, b'int bad( {') == -1
    assert lib.cf_session_last_error(a) and not lib.cf_session_last_error(b)
    assert not lib.cf_session_get_fn(a, b'get')
    assert fn(lib.cf_session_get_fn(b, b'get'))() == 53
    assert fn(lib.cf_get_fn(b'legacy'))() == 3
    with tempfile.TemporaryDirectory() as d:
        path = Path(d) / 'source.c'
        for s, n in [(a, 11), (b, 22)]:
            path.write_text(f'__thread int value={n}; int main(void){{return value;}}')
            assert lib.cf_session_link_files(c.c_void_p(s), strings([bytes(path)]), 1,
                                             None, 0, None, 0, 0) == 0
        assert [fn(lib.cf_session_get_fn(s, b'main'))() for s in (a, b)] == [11, 22]
        assert first() == 37 and second() == 53
        c.c_int.from_address(lib.cf_session_get_fn(a, b'value')).value = 41
        assert lib.cf_session_link_files(c.c_void_p(b), strings([bytes(path)]), 1,
                                         None, 0, None, 0, 0) == 0
        assert fn(lib.cf_session_get_fn(a, b'main'))() == 41
    lib.cf_session_destroy(a)
    for _ in range(64):
        temp = lib.cf_session_create()
        assert temp
        for n in (1, 2):
            assert lib.cf_session_compile(temp, b'__thread int t=7; int inc(void){return ++t;}') == 0
            assert fn(lib.cf_session_get_fn(temp, b'inc'))() == 8
        lib.cf_session_destroy(temp)
    assert second() == 53 and fn(lib.cf_session_get_fn(b, b'main'))() == 22
    lib.cf_session_destroy(b)
    lib.cf_session_destroy(None)
    assert fn(lib.cf_get_fn(b'legacy'))() == 3


def test_diagnostics():
    class Diagnostic(c.Structure):
        _fields_ = [('stage', c.c_int), ('path', c.c_char_p),
                    ('line', c.c_int), ('message', c.c_char_p)]

    events = []
    @c.CFUNCTYPE(None, c.POINTER(Diagnostic), c.c_void_p)
    def collect(d, user):
        e = d.contents
        events.append((user, e.stage, e.path, e.line, e.message))

    lib.cf_set_diagnostic_handler(collect, c.c_void_p(42))
    assert link('int bad( {') == -1
    user, stage, path, line, message = events.pop()
    assert user == 42 and stage == 0 and path.endswith(b'unit0.c') and line == 1
    assert message == lib.cf_last_error()
    assert link('extern int nowhere(void); int main(void){return nowhere();}') == -1
    assert events[-1][1] == 1 and b'nowhere' in events[-1][-1]
    assert b'nowhere' in lib.cf_last_error()
    s = c.c_void_p(lib.cf_session_create())
    lib.cf_session_set_diagnostic_handler(s, collect, c.c_void_p(17))
    assert lib.cf_session_compile(s, None) == -1 and events[-1][0] == 17
    lib.cf_session_destroy(s)
    assert lib.cf_compile(None) == -1 and events[-1][0] == 42
    lib.cf_set_diagnostic_handler(None, None)
    events.clear()
    assert lib.cf_compile(None) == -1 and not events


if __name__ == '__main__':
    test_visible_result()
    test_lifetime()
    test_failure()
    test_definitions()
    test_linked_data()
    test_options()
    test_limits()
    test_parallel_setting()
    test_sessions()
    test_diagnostics()
