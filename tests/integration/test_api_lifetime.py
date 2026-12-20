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


if __name__ == '__main__':
    test_lifetime()
