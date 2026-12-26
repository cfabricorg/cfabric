"""Check CFabric JIT and standalone images. LuaJIT is an optional oracle."""
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
ORACLE = shutil.which("luajit")
CASES = {
    "recursive_calls": ("""
        local function walk(n,k)
            if n <= 0 then return k*k end
            return walk(n-1,k+1) + walk(n-1,k-1)
        end
        print(walk(0,3),walk(1,2),walk(8,1))
    """, "9\t10\t2304\n"),
    "memo_ranges": ("""
        local function tree(n)
            if n < 60 then return n end
            return tree(n-1) + tree(n-2)
        end
        print(tree(64), tree(61.5), tree(-1))
    """, "762\t177.5\t-1\n"),
    "memo_effects": ("""
        local count = 0
        local function visit(n)
            count = count + 1
            if n <= 1 then return 1 end
            return visit(n-1) + visit(n-2)
        end
        print(visit(7), count)
    """, "21\t41\n"),
    "memo_isolation": ("""
        local function a(n)
            if n < 2 then return 1 end
            return a(n-1) + a(n-2)
        end
        local function b(n)
            if n < 2 then return 2 end
            return b(n-1) + b(n-2)
        end
        print(a(10), b(10), a(10))
    """, "89\t178\t89\n"),
    "loop_edges": ("""
        local n = 0
        for i = 1,0 do n = 999 end
        for i = 1,1 do n = n+i end
        for i = 1,3 do n = n+i end
        for i = 1,9 do n = n+i end
        for i = 1,20 do
            if i > 2 and i < 5 and n > 0 then break end
            n = n+i
        end
        print(n)
    """, "55\n"),
    "short_circuit": ("""
        local count = 0
        local function tick()
            count = count + 1
            return true
        end
        if false and tick() or nil and tick() or 0 and tick() then print(count) end
        while count < 3 and tick() or false do end
        repeat count = count - 1 until count == 0 or false and tick()
        print(count)
    """, "1\n0\n"),
    "table_pairs": ("""
        local function update(a,b)
            for pass = 1,3 do
                for i = 1,#a do a[i] = b[i] * 2 + pass * i end
            end
        end
        local a = {1,2,3,4,5,6}
        update(a,a)
        print(a[1],a[2],a[5],a[6])
        local b = {1,2,3,4,5,6}
        update(a,b)
        print(a[1],a[2],a[5],a[6])
        for pass = 1,2 do
            for i = 1,#a do a[i] = a[1] + i end
        end
        print(a[1],a[2],a[6])
    """, "19\t38\t95\t114\n5\t10\t25\t30\n7\t9\t13\n"),
    "nested_table": ("""
        local a = {1,2,3,4}
        for j = 1,3 do
            for i = 1,#a do a[i] = a[i] * 2 + i end
            for i = 1,#a do i = 2 a[i] = a[i] + 1 end
        end
        print(a[1],a[2],a[3],a[4])
    """, "15\t58\t45\t60\n"),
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
    # Batch emission must reset globals, strings, specializations and fixups.
    batch = Path(tmp) / "batch"
    batch.mkdir()
    scripts = [Path(tmp) / (name + ".lua") for name in CASES]
    for path, (source, _) in zip(scripts, CASES.values()):
        path.write_text(source)
    run(CF, "--lua-batch", batch, *scripts)
    for path, (_, expected) in zip(scripts, CASES.values()):
        assert run(batch / path.stem) == expected
    for args in [(scripts[0], scripts[0]), (scripts[0], batch / "missing.lua")]:
        p = subprocess.run([CF, "--lua-batch", batch, *args], capture_output=True, timeout=5)
        assert p.returncode > 0 and p.stderr
    alias = batch / "alias"
    alias.symlink_to(scripts[-1])
    other = Path(tmp) / "alias.lua"
    other.write_text("print(1)")
    p = subprocess.run([CF, "--lua-batch", batch, other, *scripts], capture_output=True, timeout=5)
    assert p.returncode > 0 and b"is an input file" in p.stderr and alias.is_symlink()
    for bad in ["local t = {1} local function replace() t = {2} end replace()",
                "print([=[unfinished)", r'print("\256")',
                "for i,v in ipairs(3) do print(i) end",
                "local function bad() return {1} end bad()"]:
        p = subprocess.run([CF, "--lang=lua", "-e", bad], capture_output=True, timeout=5)
        assert p.returncode > 0 and p.stderr, bad
print(f"Lua native tests passed ({len(CASES)} programs, LuaJIT comparison {bool(ORACLE)})")
