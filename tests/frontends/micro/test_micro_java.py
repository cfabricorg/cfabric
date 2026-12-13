#!/usr/bin/env python3
"""Exercise the Java source frontend."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"


def run(*cmd, success=True):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    if success != (p.returncode == 0) or p.returncode < 0:
        raise AssertionError(f"{cmd} exited {p.returncode}\n{p.stdout}{p.stderr}")
    return p


def check(expected, *cmd):
    actual = run(*cmd).stdout
    if actual != expected:
        raise AssertionError(f"{cmd}: expected {expected!r}, got {actual!r}")


def main():
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        check("42\n", CF, "--lang=java", "-e", """
            class A { static int f(int n) { return n + 1; } }
            class Main { public static void main(String[] args) {
                System.out.println(A.f(B.f(40)));
            } }
            class B { static int f(int n) { return n + 1; } }
        """)
        check("42\n", CF, "--lang=java", "-e", """
            class Main {
                static final int N = Later.K * 2;
                public static void main(String[] args) {
                    final int result = N;
                    System.out.println(result);
                }
            }
            class Later { static final int K = 21; }
        """)
        check("3\n8\n", CF, "--lang=java", "-e", """
            class Box {
                int n;
                Box(int n) { this.n = n; }
                int next() { return ++n; }
                public static void main(String[] args) {
                    Box a = new Box(2);
                    Box b = new Box(7);
                    System.out.println(a.next());
                    System.out.println(b.next());
                }
            }
        """)
        check("11\n", CF, "--lang=java", "-e", """
            class Base { int f() { return 1; } }
            class Derived extends Base { @Override int f() { return super.f() + 10; } }
            class Leaf extends Derived { public static void main(String[] args) {
                Base ref = new Leaf();
                System.out.println(ref.f());
            } }
        """)
        check("value=42, ok=true\n", CF, "--lang=java", "-e", """
            class Main { public static void main(String[] args) {
                String s = "value=" + (6 * 7);
                System.out.println(s + ", ok=" + true);
            } }
        """)
        def program(body):
            return "class Main { public static void main(String[] args) {" + body + "} }"

        numeric = program("int n = 1; for (int i=0; i<3; i++) n = n+i; System.out.println(n);")
        check("4\n", CF, "--lang=java", "-e", numeric)
        run(CF, "--lang=java", "--verilog", "--tb", "-o", tmp / "sum.v", "-e", numeric)
        errors = [
            (program("final int n = 3; n++;"), "final"),
            (program("const int n = 3;"), "final"),
            ("class A {final int n;}" + program("A a = new A();"), "final field"),
            ("class A { static final int N=1; }" + program("A.N=4;"), "final"),
            ("class A extends B {} class B extends A {}", "cyclic"),
            ("class A { final int f(){return 1;} } class B extends A { int f(){return 2;} }", "final"),
            ("class A { static void f() {} static void f(int n) {} }", "overloaded"),
            (program("int[] a = {1, 2};"), "arrays"),
        ]
        for source, expected in errors:
            result = run(CF, "--lang=java", "-e", source, success=False)
            if expected not in result.stderr:
                raise AssertionError(f"expected {expected!r}, got {result.stderr!r}")
        print(f"PASS numeric JIT and Verilog, {len(errors)} error cases")


if __name__ == "__main__":
    main()
