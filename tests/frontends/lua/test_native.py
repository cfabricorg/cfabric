"""Check CFabric JIT and standalone images. LuaJIT is an optional oracle."""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
ORACLE = shutil.which("luajit")
CASES = {
    "counter": ((ROOT / "examples/lua/counter.lua").read_text(), "2\t5\t5\n"),
    "captures": ("""
        offset = 2
        local numbers = {3, 5}
        local function step(i)
            numbers[i] = numbers[i] + offset
            offset = offset + 1
        end
        step(1)
        step(2)
        print(numbers[1], numbers[2], offset)
    """, "5\t8\t4\n"),
    "weighted": ((ROOT / "examples/lua/weighted.lua").read_text(), "78\t5\n"),
    "mutation": ("""
        local function shift(t, delta)
            for i, v in ipairs(t) do t[i] = v + delta end
        end
        local a = {1,2,3}
        local b = {4,5}
        shift(a, 2)
        shift(b, -1)
        print(a[1], a[3], b[2])
    """, "3\t5\t4\n"),
    "iteration": ("""
        local t = {7,8,9}
        for i, v in ipairs(t) do
            if i == 2 then break end
            print(i, v)
        end
        for i in ipairs({}) do print(i) end
    """, "1\t7\n"),
    "strings": (r'''--[=[ comment ]] ]=]
        print([==[
a]=]b]==] .. "\x21\065")
    ''', "a]=]b!A\n"),
    "output": (r'''io.write("100% ", math.deg(math.pi), " ", math.fmod(-7, 3), "\n")''', "100% 180 -1\n"),
    "chunk": ("function main() print(99) end", ""),
    "return": ("print(42) return 7", "42\n"),
    "recursive": ("""
        local function fib(n)
            if n < 2 then return n end
            return fib(n - 1) + fib(n - 2)
        end
        print(fib(12))
    """, "144\n"),
}


def run(*cmd):
    return subprocess.check_output(cmd, timeout=10, text=True)


with tempfile.TemporaryDirectory() as tmp:
    for name, (source, expected) in CASES.items():
        path = Path(tmp) / (name + ".lua")
        exe = Path(tmp) / name
        path.write_text(source)
        if ORACLE:
            assert run(ORACLE, path) == expected, name
        assert run(CF, path) == expected, name
        run(CF, "-o", exe, path)
        path.unlink()
        assert run(exe) == expected, name
    for bad in ["local t = {1} local function replace() t = {2} end replace()",
                "print([=[unfinished)", r'print("\256")',
                "for i,v in ipairs(3) do print(i) end",
                "local function bad() return {1} end bad()"]:
        p = subprocess.run([CF, "--lang=lua", "-e", bad], capture_output=True, timeout=5)
        assert p.returncode > 0 and p.stderr, bad
print(f"Lua native tests passed ({len(CASES)} programs, LuaJIT comparison {bool(ORACLE)})")
