"""Public library contracts across successive builds in one process."""
import ctypes as c
from pathlib import Path
import platform
import tempfile

from test_libcfabric import ROOT, load_lib

lib = load_lib(str(Path(ROOT) / ('libcfabric.dylib' if platform.system() == 'Darwin' else 'libcfabric.so')))
lib.cf_link_entry.restype = lib.cf_link_get_fn.restype = c.c_void_p
fn = c.CFUNCTYPE(c.c_int)


def strings(values):
    return (c.c_char_p * len(values))(*values)


def link(*sources, defs=(), includes=()):
    with tempfile.TemporaryDirectory() as directory:
        paths = []
        for i, source in enumerate(sources):
            path = Path(directory) / f'unit{i}.c'
            path.write_text(source)
            paths.append(bytes(path))
        return lib.cf_link_files(strings(paths), len(paths), strings(includes),
                                 len(includes), strings(defs), len(defs), 0)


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


if __name__ == '__main__':
    test_lifetime()
    test_failure()
    test_definitions()
    test_linked_data()
    test_options()
    test_limits()
