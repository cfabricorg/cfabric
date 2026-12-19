#!/usr/bin/env python3
"""Check s390x target macros and literal bytes in both ELF sections."""
import tempfile

from test_s390x_object import build


SOURCE = r"""
#if !defined(__s390x__) || !defined(__s390__) || !defined(__zarch__) || defined(__x86_64__)
#error wrong target architecture
#endif
#if __BYTE_ORDER__ != 4321 || __BYTE_ORDER__ != __ORDER_BIG_ENDIAN__ || !__CHAR_UNSIGNED__
#error wrong byte order or char signedness
#endif
#if !__LP64__ || __SIZEOF_POINTER__ != 8 || __SIZEOF_LONG__ != 8 || __SIZEOF_INT__ != 4
#error wrong data model
#endif
#if defined(__MVS__)
#if 'A' != 0xc1 || '\n' != 0x15 || defined(__linux__)
#error wrong z/OS character constants
#endif
#elif defined(__linux__)
#if 'A' != 65 || '\n' != 10
#error wrong Linux character constants
#endif
#else
#error missing target OS
#endif
#if '\x41' != 65 || '\101' != 65
#error numeric escapes must be raw bytes
#endif

char narrow[] = "A\n\x41\101\t[]";
char chars[] = { 'A', '\n', '\x41', '\101', '\t', '[', ']', 0 };
char utf8[] = "A" u8"B\n\u20ac" "C";
unsigned short utf16[] = u"A\x1234\U0001F680";
unsigned int utf32[] = U"A\x1234\U0001F680";
int wide[] = L"A\x1234\U0001F680";
char stamp[] = "A" __TIME__;
const char *name(void) { return __func__; }
"""


def check(td, os_name):
    elf = build(td, ["--target=s390x-" + os_name], SOURCE)
    pool = elf.section_data(".rodata")
    data = elf.section_data(".data")
    syms = {s["name"]: s for s in elf.symbols()}
    zos = os_name == "zos"
    narrow = b"\xc1\x15AA\x05\xad\xbd\0" if zos else b"A\nAA\t[]\0"
    stamp = b"\xc1\xf0\xf0\x7a\xf0\xf0\x7a\xf0\xf0\0" if zos else b"A00:00:00\0"
    name = b"\x95\x81\x94\x85\0" if zos else b"name\0"
    assert "name" in syms and name in pool, pool
    wide = "A\u1234\U0001f680\0"
    for symbol, expected in {
        "narrow": narrow,
        "chars": narrow,
        "utf8": "AB\n\u20acC\0".encode(),
        "utf16": wide.encode("utf-16-be"),
        "utf32": wide.encode("utf-32-be"),
        "wide": wide.encode("utf-32-be"),
        "stamp": stamp,
    }.items():
        s = syms[symbol]
        actual = data[s["value"]:s["value"] + s["size"]]
        assert actual == expected, (os_name, symbol, actual, expected)
        assert expected in pool, (os_name, symbol, pool)
    print(f"ok: s390x-{os_name} target macros, escapes, UTF and predefined strings")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as td:
        check(td, "linux")
        check(td, "zos")
