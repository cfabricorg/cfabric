"""Regression cases for specialization, checked indexing and LuaJIT numbers."""
import ctypes
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
LUAJIT = shutil.which("luajit")

CASES = [
    ('local a={1,2} local t=0 for i=1,2 do local k=i while k>0 do t=t+a[i] k=k-1 end end print(t)', "5"),
    ('local b=require("bit") local function r(x) return b.ror(x,1) end print(r(3),b.rol(1,32),b.bswap(1))',
     "-2147483647\t1\t16777216"),
    ('local function id(x) return x end print(id(3),id("ok"),id(true))', "3\tok\ttrue"),
    ('local a,b=1,2 a,b=b,a print(a,b)', "2\t1"),
    ('print(5/2, -3%2, math.sqrt(25),math.floor(-2.2),2^3)', "2.5\t1\t5\t-3\t8"),
    ('local function bits(x) return bit.tobit(x) end print(bits(3.5),bit.band(7,3),bit.lshift(1,31),bit.rshift(-1,1))',
     "4\t3\t-2147483648\t2147483647"),
    ('local x=0 for i=10,1,-1 do x=x+i end print(x)', "55"),
    ('local x=0 while x<10 do x=x+1 if x==3 then break end end repeat x=x-1 until x==0 print(x)', "0"),
    ('local function f(n) local x=0 for i=1,n,0.5 do x=x+i end return x end print(f(5))', "27"),
    ('local function f() print("bad") return true end print(false and f(),true or f(),0 and 5,nil or 3)',
     "false\ttrue\t5\t3"),
    ('local t={1,2,3} local s=0 for i=1,#t do i=2 s=s+t[i] end print(s)', "6"),
    ('local function first(t) return t[1] end local t={7,first({9,2})} print(t[1],t[2])', "7\t9"),
    ('local a={1,2,3} local s=0 for i=1,#a do s=s+a[i]^2 end print(s)', "14"),
]


def run(*args):
    return subprocess.check_output(args, timeout=10, text=True)


def main():
    for source, expected in CASES:
        if LUAJIT:
            assert run(LUAJIT, "-e", source) == expected + "\n", source
        for options in ([], ["--density"]):
            assert run(CF, *options, "--lang=lua", "-e", source) == expected + "\n", source
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "sum.lua"
        path.write_text('local function unused() print("unused") end\n' + CASES[-1][0])
        obj = path.with_suffix(".o")
        run(CF, "-c", "-o", obj, path)
        assert obj.stat().st_size
        if shutil.which("nm"):
            symbols = run("nm", "-u", obj)
            for sym in ("abort", "pow", "lua_", "malloc"):
                assert sym not in symbols, symbols
        exe = path.with_suffix("")
        run(CF, "--exe", "-o", exe, path)
        assert run(exe) == "14\n"
    for source in ('local a={1} print(a[2])', 'local x=1 x="bad"', 'break', 'print(z)', 'function f(n) return n'):
        r = subprocess.run([CF, "--lang=lua", "-e", source], capture_output=True, timeout=5)
        assert r.returncode > 0 and b"Lua" in r.stderr, r
    libpath = ROOT / ("libcfabric.dylib" if sys.platform == "darwin" else "libcfabric.so")
    if libpath.exists():
        lib = ctypes.CDLL(str(libpath))
        lib.cf_compile_lua.argtypes = [ctypes.c_char_p]
        lib.cf_get_fn.restype = ctypes.c_void_p
        assert lib.cf_compile_lua(b'local x = ') == -1
        assert lib.cf_compile_lua(b'local x = 1 + 2') == 0
        assert ctypes.CFUNCTYPE(ctypes.c_int)(lib.cf_get_fn(b"main"))() == 0
    print("Lua specialization and native output tests passed")


if __name__ == "__main__":
    main()
