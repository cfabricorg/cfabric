#!/usr/bin/env python3
"""Exercise the Java source frontend with the JIT, native binaries and an optional JDK."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CF = ROOT / "cfabric"
EXAMPLES = ROOT / "examples" / "micro" / "java"


def run(*cmd, success=True):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    if success != (p.returncode == 0) or p.returncode < 0:
        raise AssertionError(f"{cmd} exited {p.returncode}\n{p.stdout}{p.stderr}")
    return p


def check(expected, *cmd):
    actual = run(*cmd).stdout
    if actual != expected:
        raise AssertionError(f"{cmd}: expected {expected!r}, got {actual!r}")


def find_java():
    candidates = []
    if os.getenv("JAVA_HOME"):
        candidates.append(Path(os.environ["JAVA_HOME"]) / "bin" / "java")
    candidates.extend([Path("/opt/homebrew/opt/openjdk/bin/java"),
                       Path("/usr/local/opt/openjdk/bin/java")])
    if shutil.which("java"):
        candidates.append(Path(shutil.which("java")))
    for java in candidates:
        if not java.is_file():
            continue
        version = subprocess.run([java, "-version"], capture_output=True, text=True)
        match = re.search(r'version "(\d+)', version.stderr)
        if match and int(match[1]) >= 23:
            return java
    return None


def main():
    java = find_java()
    if not java:
        print("SKIP JDK comparison (findOrThrow requires Java 23+)")
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        exe = tmp / "program"

        def verify(path, expected, *args):
            check(expected, CF, path, *args)
            run(CF, "-o", exe, path)
            check(expected, exe, *args)
            if java:
                check(expected, java, "--enable-native-access=ALL-UNNAMED", path, *args)
            print(f"PASS {path.name} (JIT, native" + (", JDK)" if java else ")"))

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
        verify(EXAMPLES / "Arrays.java", "10\n20\none\ntwo\nout of bounds\n", "one", "two")
        check("2\n1\nnegative\n", CF, "--lang=java", "-e", """
            class Main {
                static int[][] data = {{1, 2}, {3}};
                public static void main(String[] args) {
                    int i = 0;
                    data[0][i++]++;
                    System.out.println(data[0][0]);
                    System.out.println(i);
                    try { int[] bad = new int[-1]; }
                    catch (NegativeArraySizeException e) { System.out.println("negative"); }
                }
            }
        """)
        verify(EXAMPLES / "ControlFlow.java", "1\n3\n3\n1\n4\n5\n")
        verify(EXAMPLES / "Switch.java", "one, two\ntwo\nfive\n42\nout of range\nhello\nbye\n", "hey", "bye")
        check("0\n42\n", CF, "--lang=java", "-e", """
            class Main {
                static int n = switch (1) { case 2 -> Later.K; default -> 0; };
                static void main() { System.out.println(n); System.out.println(Later.K); }
            }
            class Later { static final int K = 42; }
        """)
        check("11\nok\n2\n", CF, "--lang=java", "-e", """
            class Main { static void main() {
                int n = 1;
                int x = 1 + switch (++n) {
                    case 2 -> switch (n-1) { case 1 -> 10; default -> 2; };
                    default -> ++n;
                };
                System.out.println(x);
                System.out.println(switch ("key") { default -> "no"; case "key" -> "ok"; });
                if (false && switch (++n) { default -> true; }) n++;
                System.out.println(n);
            } }
        """)
        check("1\n2\n3\n", CF, "--lang=java", "-e", """
            class Main { static void main() {
                int i = 0;
                outer: while (true) {
                    switch (++i) {
                        case 1: try { break; } finally { System.out.println(i); }
                        case 2: try { continue outer; } finally { System.out.println(i); }
                        default: break outer;
                    }
                }
                switch ('x') { case 'x': switch (i) { case 3: System.out.println(i); } }
            } }
        """)
        check("true\nfalse\ntrue\ntrue\ntrue\nfalse\n", CF, "--lang=java", "-e", """
            interface Action { void run(); }
            class Base {}
            class Child extends Base implements Action { public void run() {} }
            class Main { static void main() {
                Base ref = new Child();
                System.out.println(ref instanceof Action);
                System.out.println(new Base() instanceof Child);
                Action a = () -> {};
                Object[] values = {a, "text", new int[1], null};
                System.out.println(values[0] instanceof Action);
                System.out.println(values[1] instanceof String);
                System.out.println(values[2] instanceof int[]);
                System.out.println(values[3] instanceof Object);
            } }
        """)
        verify(EXAMPLES / "Patterns.java", "positive\n7\n7\ntext\ntext\n-1\nlength 2\n2\nnothing\n-1\n")
        check("yes\ntrue\n", CF, "--lang=java", "-e", """
            class Main { static void main() {
                Object v = "yes";
                String s = switch (v) { case String t -> t; default -> null; };
                System.out.println(s);
                switch (s) { case Object o -> System.out.println(o instanceof String); }
            } }
        """)
        check("1\nfallback\nnull\n1\ncaught\n", CF, "--lang=java", "-e", """
            class Main {
                static int calls;
                static boolean guard() { calls++; return false; }
                static void main() {
                    Object[] values = {new Main(), "value", null};
                    for (Object x : values) {
                        switch (x) {
                            case String s when guard() -> System.out.println(s);
                            case String s -> System.out.println("fallback");
                            case null -> System.out.println("null");
                            case Object o -> System.out.println(1);
                        }
                    }
                    System.out.println(calls);
                    String text = null;
                    try { switch (text) { default: break; } }
                    catch (NullPointerException e) { System.out.println("caught"); }
                }
            }
        """)
        check("yes\nno\n", CF, "--lang=java", "-e", """
            class Main { static void main() {
                Object a = "yes", b = "no";
                if (a instanceof String x && b instanceof String y) System.out.println(x);
                if (!(b instanceof String x) || x == null) return;
                System.out.println(x);
            } }
        """)
        assertions = tmp / "Assertions.java"
        assertions.write_text("""
            class Assertions {
                public static void main(String[] args) {
                    int n = 0;
                    assert ++n == 1 : ++n;
                    try { assert false : ++n; }
                    catch (Exception e) { System.out.println("wrong"); }
                    catch (AssertionError e) { System.out.println(e.getMessage()); }
                    finally { System.out.println(n); }
                    try { assert false; }
                    catch (Error e) { System.out.println("error"); }
                }
            }
        """)
        verify(assertions, "0\n")
        check("0\n", CF, "-ea", "-da", assertions)
        enabled = "2\n2\nerror\n"
        check(enabled, CF, "-ea", assertions)
        run(CF, "-ea", "-o", exe, assertions)
        check(enabled, exe)
        if java:
            check(enabled, java, "-ea", assertions)
        failed = run(CF, "-ea", "--lang=java", "-e",
                     'class Main { static void main() { assert false : "broken"; } }', success=False)
        if "AssertionError: broken" not in failed.stderr:
            raise AssertionError(failed.stderr)
        check("1\n2\n3\n4\n5\n6\n", CF, "--lang=java", "-e", """
            class Main { public static void main(String[] args) {
                int n = 0;
                exit: {
                    outer: for (int i = 0; i < 5; i++) {
                        try {
                            while (true) {
                                try {
                                    if (i == 0) continue outer;
                                    if (i == 1) break;
                                    break exit;
                                } finally { System.out.println(++n); }
                            }
                        } finally { System.out.println(++n); }
                    }
                    System.out.println(99);
                }
            } }
        """)
        check("6\n4\n", CF, "--lang=java", "-e", """
            class Main { public static void main(String[] args) {
                int i, j;
                for (i = 1, j = i; i < 4; i++, j += i) {
                    if (i < 3) continue;
                    System.out.println(j);
                }
                for (int[] a = {4}, b = a; i == 4; i++) System.out.println(b[0]);
            } }
        """)
        check("1\n3\n", CF, "--lang=java", "-e", """
            class Main { public static void main(String[] args) {
                int n = 0;
                do n++; while (false);
                System.out.println(n);
                do {
                    try { if (n == 1) continue; break; }
                    finally { n++; }
                } while (n < 10);
                System.out.println(n);
            } }
        """)
        verify(EXAMPLES / "Finally.java", "cleanup\n8\nnegative\ncleanup\n0\ninner\npropagated\nouter\n")
        check("1\n2\n3\n9\n10\n20\n", CF, "--lang=java", "-e", """
            class Main {
                static int nested() {
                    try {
                        try { return 3; } finally { System.out.println(1); }
                    } finally { System.out.println(2); }
                }
                static int replace() {
                    try { throw new RuntimeException("ignored"); } finally { return 9; }
                }
                public static void main(String[] args) {
                    System.out.println(nested());
                    System.out.println(replace());
                    for (int i = 1; i < 5; i++) {
                        try { if (i == 1) continue; break; }
                        finally { System.out.println(10 * i); }
                    }
                }
            }
        """)
        verify(EXAMPLES / "Interfaces.java", "Area = 16\nTriangle = 6\n")
        check("42\n", CF, "--lang=java", "-e", """
            interface Left { int N = 40; }
            @FunctionalInterface interface Right { int sum(int x); }
            class Both implements Left, Right {
                public int sum(int other) { return N + other; }
                public static void main(String[] args) {
                    Right r = new Both();
                    System.out.println(r.sum(2));
                }
            }
        """)
        verify(EXAMPLES / "packages/demo/app/Main.java", "42\n14\n")
        # A wildcard import, a sibling, and two classes with the same simple name.
        for directory in ("app", "helpers", "alpha", "beta"):
            (tmp / directory).mkdir()
        (tmp / "app/Sibling.java").write_text(
            "package app; class Sibling { static int triple(int n){return n*3;} }")
        (tmp / "helpers/Offset.java").write_text(
            "package helpers; public class Offset {public static final int N=1;}")
        (tmp / "alpha/Same.java").write_text(
            "package alpha; public class Same {public int value(){return 10;}}")
        (tmp / "beta/Same.java").write_text(
            "package beta; public class Same {public int value(){return 11;}}")
        packaged = tmp / "app/Main.java"
        packaged.write_text('''
package app;
import helpers.*;
public class Main {
    public static void main(String[] args) {
        System.out.println(Sibling.triple(3) + Offset.N);
        alpha.Same a = new alpha.Same();
        beta.Same b = new beta.Same();
        System.out.println(a.value() + b.value());
    }
}
''')
        verify(packaged, "10\n21\n")
        check("10\n", CF, "-I", tmp, "--lang=java", "-e", """
            package demo;
            import alpha.Same;
            class Main { public static void main(String[] args) {
                System.out.println(new Same().value());
            } }
        """)
        (tmp / "helpers/Bad.java").write_text("package wrong; public class Bad {}")
        bad = run(CF, "-I", tmp, "--lang=java", "-e", "import helpers.Bad; class Main {}", success=False)
        if "package mismatch" not in bad.stderr:
            raise AssertionError(bad.stderr)
        verify(EXAMPLES / "Lambdas.java", "42\nSum = 40\n")
        closures = tmp / "Closures.java"
        closures.write_text('''
import java.util.function.*;

public class Closures {
    int bias = 2;
    IntUnaryOperator offset(int delta) {
        return x -> x + this.bias + delta;
    }
    public static void main(String[] args) {
        Closures obj = new Closures();
        IntUnaryOperator first = obj.offset(3);
        IntUnaryOperator second = obj.offset(5);
        obj.bias = 10;
        System.out.println(first.applyAsInt(1));
        System.out.println(second.applyAsInt(1));
        Factory make = n -> k -> n + k;
        System.out.println(make.build(10).applyAsInt(32));
        int[] a = {1, 2};
        IntUnaryOperator[] functions = {i -> a[i], i -> i + 5};
        a[1] = 9;
        for (IntUnaryOperator fun : functions) System.out.println(fun.applyAsInt(1));
        Runnable bad = () -> { throw new RuntimeException("caught"); };
        try { bad.run(); }
        catch (RuntimeException e) { System.out.println(e.getMessage()); }
        finally { System.out.println("done"); }
    }
}

interface Factory {
    IntUnaryOperator build(int offset);
}
''')
        verify(closures, "14\n16\n42\n9\n6\ncaught\ndone\n")
        verify(EXAMPLES / "Classes.java", "Count = 16\nDoubled = 32\nRejected: negative increment\nStill 16\n")
        verify(EXAMPLES / "Foreign.java", "abs = 42\nstrlen = 11\n")
        scalar = tmp / "Scalar.java"
        scalar.write_text('''
import java.lang.foreign.*;
import java.lang.invoke.MethodHandle;

public class Scalar {
    public static void main(String[] args) throws Throwable {
        Linker linker = Linker.nativeLinker();
        SymbolLookup lookup = linker.defaultLookup();
        MethodHandle sqrt = linker.downcallHandle(lookup.find("sqrt").orElseThrow(),
            FunctionDescriptor.of(ValueLayout.JAVA_DOUBLE, ValueLayout.JAVA_DOUBLE));
        System.out.println((double) sqrt.invokeExact(6.25));
    }
}
''')
        verify(scalar, "2.5\n")
        more = tmp / "More.java"
        more.write_text('''
public class More {
    static final int LIMIT = Later.VALUE + 1;
    public static void main(String[] args) {
        Parent a = new Child();
        Parent b = new Parent();
        a.add(LIMIT);
        System.out.println(a.label() + a.n);
        System.out.println(b.label() + b.n);
        System.out.println(b.n < a.n);
        try {
            System.out.println(Later.checked(3));
            System.out.println(Later.checked(0));
        } catch (IllegalStateException wrong) {
            System.out.println("wrong handler");
        } catch (Exception ex) {
            System.out.println(ex.getMessage());
        }
        try {
            System.out.println("normal");
        } catch (RuntimeException wrong) {
            System.out.println("wrong handler");
        }
    }
}
class Later {
    static final int VALUE = 4;
    static int checked(int n) {
        try {
            return 10 + validate(n);
        } catch (IllegalArgumentException ex) {
            throw ex;
        }
    }
    static int validate(int n) {
        if (n == 0) throw new IllegalArgumentException("zero");
        return n;
    }
}
class Parent {
    int n = 2;
    void add(int amount) { this.n += amount; }
    String label() { return "p"; }
}
class Child extends Parent {
    @Override String label() { return super.label() + "c"; }
}
''')
        verify(more, "pc7\np2\ntrue\n13\nzero\nnormal\n")

        verify(EXAMPLES / "Nulls.java", "null\nvalue=null\ntrue\nnull\narray=null, object=null\nmethod\nfield\nthrow\n")

        verify(EXAMPLES / "ToString.java", "2 x coffee\nOrder: 2 x coffee\n2 x coffee\nReady for pickup (READY)\n")
        conversions = tmp / "Conversions.java"
        conversions.write_text("""
            public class Conversions {
                public static void main(String[] args) {
                    Display d = new Child();
                    System.out.print(d);
                    System.out.println(" " + d + " " + d.toString());
                    System.out.println(d.toString() == null);
                    try { System.out.println("fail=" + d); }
                    catch (IllegalStateException ex) { System.out.println(ex.getMessage()); }
                    d = null;
                    System.out.println(d);
                    try { d.toString(); }
                    catch (NullPointerException ex) { System.out.println("null receiver"); }
                    Display fn = () -> 42;
                    System.out.println(fn.number());
                }
            }
            @FunctionalInterface interface Display {
                String toString();
                int number();
            }
            class DisplayBase implements Display {
                int calls;
                public int number() { return calls; }
                public String toString(int n) { return "call" + n; }
                @Override public String toString() {
                    calls++;
                    if (calls == 5) throw new IllegalStateException("caught");
                    return calls >= 3 ? null : toString(calls);
                }
            }
            class Child extends DisplayBase {}
        """)
        verify(conversions, "call1 call2 null\ntrue\ncaught\nnull\nnull receiver\n42\n")

        verify(EXAMPLES / "Threads.java", "worker\n42\nfalse\nalready started\n")
        verify(EXAMPLES / "Interrupts.java", "false\ntrue\ntrue\nfalse\njoin interrupted\nfalse\n")
        workers = tmp / "Workers.java"
        workers.write_text("""
            public class Workers {
                public static void main(String[] args) throws InterruptedException {
                    Thread[] threads = new Thread[8];
                    int[] counts = new int[8];
                    for (int i = 0; i < threads.length; i++) {
                        int k = i;
                        threads[i] = new Thread(() -> {
                            for (int j = 0; j < 200; j++) {
                                try {
                                    throw new IllegalStateException("task" + k);
                                } catch (IllegalStateException e) {
                                    counts[k]++;
                                }
                            }
                        });
                        threads[i].start();
                    }
                    Thread waiter = new Thread(() -> {
                        try { threads[0].join(); } catch (InterruptedException ex) { System.out.println("interrupted"); }
                    });
                    waiter.start();
                    int total = 0;
                    for (int i = 0; i < threads.length; i++) {
                        threads[i].join();
                        total += counts[i];
                    }
                    waiter.join();
                    System.out.println(total);
                    Thread parent = Thread.currentThread();
                    var last = new Thread(() -> {
                        try { parent.join(); Thread.sleep(2); } catch (InterruptedException e) {}
                        System.out.println("end");
                    });
                    last.start();
                    System.out.println("main");
                }
            }
        """)
        verify(workers, "1600\nmain\nend\n")
        check("negative\n", CF, "--lang=java", "-e", """
            class Main { static void main() {
                try { Thread.sleep(-1); }
                catch (IllegalArgumentException ex) { System.out.println("negative"); }
            } }
        """)

        verify(EXAMPLES / "TcpEcho.java", "42\n255\n-1\n")
        streams = tmp / "SocketStreams.java"
        streams.write_text("""
            import java.net.*;
            import java.io.*;

            public class SocketStreams {
                public static void main(String[] args) throws IOException {
                    var local = InetAddress.getLoopbackAddress();
                    var server = new ServerSocket(0, 1, local);
                    var client = new Socket("127.0.0.1", server.getLocalPort());
                    var peer = server.accept();
                    server.close();
                    System.out.println(client.getPort() == server.getLocalPort());
                    System.out.println(peer.getPort() == client.getLocalPort());
                    try { server.accept(); }
                    catch (IOException e) { System.out.println("closed listener"); }

                    OutputStream out = client.getOutputStream();
                    InputStream in = peer.getInputStream();
                    byte[] bytes = {1, 0, -1, 4};
                    try { out.write(bytes, 2, 3); }
                    catch (IndexOutOfBoundsException e) { System.out.println("bounds"); }
                    out.write(bytes);
                    out.flush();
                    client.shutdownOutput();
                    byte[] copy = new byte[6];
                    int offset = 1;
                    while (offset < 5) {
                        int n = in.read(copy, offset, 5 - offset);
                        if (n < 0) break;
                        offset += n;
                    }
                    for (byte b : copy) System.out.print(b + " ");
                    System.out.println(in.read());
                    in.close();
                    System.out.println(peer.isClosed());
                    client.close();
                    client.close();
                    try { out.write(42); }
                    catch (IOException e) { System.out.println("closed output"); }
                }
            }
        """)
        verify(streams, "true\ntrue\nclosed listener\nbounds\n0 1 0 -1 4 0 -1\ntrue\nclosed output\n")
        check("invalid\n", CF, "--lang=java", "-e", """
            import java.net.ServerSocket;
            class Main { static void main() {
                try { new ServerSocket(65536); }
                catch (IllegalArgumentException ex) { System.out.println("invalid"); }
            } }
        """)

        closing = tmp / "SocketClose.java"
        closing.write_text("""
            import java.net.*;
            import java.io.IOException;

            public class SocketClose {
                static Thread closeLater(ServerSocket server, Socket client) {
                    Thread t = new Thread(() -> {
                        try {
                            Thread.sleep(25);
                            if (client == null) server.close();
                            else client.close();
                        } catch (Exception e) { System.out.println("close failed"); }
                    });
                    t.start();
                    return t;
                }

                public static void main(String[] args) throws Exception {
                    var local = InetAddress.getLoopbackAddress();
                    var server = new ServerSocket(0, 1, local);
                    var client = new Socket(local, server.getLocalPort());
                    var peer = server.accept();
                    var in = client.getInputStream();
                    var reader = closeLater(server, client);
                    try { in.read(); }
                    catch (IOException e) { System.out.println("read closed"); }
                    reader.join();
                    peer.close();
                    var listener = closeLater(server, null);
                    try { server.accept(); }
                    catch (IOException e) { System.out.println("accept closed"); }
                    listener.join();
                }
            }
        """)
        verify(closing, "read closed\naccept closed\n")

        verify(EXAMPLES / "Inference.java", "result=20\n")

        verify(EXAMPLES / "Shapes.java", "square 36\n")

        verify(EXAMPLES / "Overloads.java", "5\n9\nstring\nlong\ndouble\nobject\n")

        verify(EXAMPLES / "Constructors.java", "value 7\nsecond\n2\n")

        verify(EXAMPLES / "Varargs.java", "3\n15\n6\none\nmany\n0\n")

        verify(EXAMPLES / "Enums.java", "PENNY 0 1\nDIME 1 10\nPENNY\ntrue\nstart\nmissing\n")

        verify(EXAMPLES / "Exceptions.java", "404\ncleanup\ntrue\nnot found\n")

        verify(EXAMPLES / "MultiCatch.java", "negative\nfalse\nempty\ntrue\nbounds\nfalse\n")

        def program(body):
            return "class Main { public static void main(String[] args) {" + body + "} }"

        check("1\n2.5\n10\n", CF, "--lang=java", "-e", program(
            "System.out.println(1f); System.out.println(2.5D); System.out.println(0x1.4p3);"))
        check("if /* } //\n25\n", CF, "--lang=java", "-e", program(
            'double className = 2.5e+1; /* { */ System.out.println("if /* } //"); System.out.println(className);'))
        numeric = program("int n = 1; for (int i=0; i<3; i++) n = n+i; System.out.println(n);")
        check("4\n", CF, "--lang=java", "-e", numeric)
        run(CF, "--lang=java", "--verilog", "--tb", "-o", tmp / "sum.v", "-e", numeric)
        foreign = (EXAMPLES / "Foreign.java").read_text()
        errors = [
            ("class C { public int toString() { return 1; } }", "incompatible Java override"),
            ('class C { public static String toString() { return ""; } }', "incompatible Java override"),
            ('interface I { default String toString() { return ""; } }', "default toString"),
            (program("try {} catch (Exception | RuntimeException e) {}"), "related Java multi-catch"),
            (program("try {} catch (IllegalStateException | IllegalArgumentException e) {e = null;}"), "final"),
            (program("try {} catch (RuntimeException e) {} catch (NullPointerException e) {}"), "already caught"),
            (program("throw new Main();"), "expected a Java throwable"),
            (program("try {} catch (Main e) {}"), "expected a Java throwable"),
            ("enum E { A, A }", "duplicate enum"),
            ("enum E { A; static void main(){ new E(); } }", "instantiate Java enum"),
            ("enum E { A; static void main(){ switch(A){case B: break;} } }", "expected enum constant"),
            ("class C { void f(int... a, int b) {} }", "must be last"),
            ("class C { void f(int... a) {} void f(int[] a) {} }", "duplicate Java signature"),
            ("class C { C(){this(1);} C(int x){this();} }", "recursive Java constructor"),
            ("class C { C(int a){} C(int b){} }", "duplicate Java signature"),
            ("class C { C(int n){} } class D extends C {}", "no matching Java overload"),
            ("class A { static void f(int x) {} static void main() { f(2.0); } }", "no matching Java overload"),
            ("class A { static void f(int[] a){} static void f(String s){} static void main(){ f(null); } }", "ambiguous Java overload"),
            ("abstract class A {} class Main { static void main(){ A a = new A(); } }", "instantiate"),
            ("abstract class A { abstract int n(); } class B extends A {}", "missing implementation"),
            ("class C { abstract int n(); }", "invalid abstract"),
            ("abstract final class C {}", "cannot be final"),
            (program("var x;"), "var requires"),
            (program("var x = null;"), "var requires"),
            (program("var x = 1, y = 2;"), "var requires"),
            (program("final var x=1; x++;"), "final"),
            (program("int i = null;"), "incompatible"),
            (program("boolean b = 1 == null;"), "null operation"),
            ("class A { static A a; int f(){return 1;} static void main(){ a.f(); } }", "null receiver"),
            (program("switch (1) { case 1 -> 42; }"), "statement expression"),
            (program("for (int i=0; i<1; i+1) {}"), "statement expression"),
            (program('Object v=""; switch(v) {case String s -> {} }'), "non-exhaustive"),
            (program('Object v=""; switch(v) {case Object a -> {} case String b -> {} }'), "dominated"),
            (program('Object v=""; switch(v) {case String s -> {} default -> System.out.println(s);}'),
             "unknown Java member"),
            (program('Object v="x"; if (v instanceof String s) {} System.out.println(s);'), "unknown Java member"),
            (program('Object v="x"; if (v instanceof String s || s == null) {}'), "unknown Java member"),
            (program("boolean bad = 1 instanceof Main;"), "requires reference types"),
            (program("int x = switch (1) { case 1 -> 1; };"), "needs a default"),
            (program("int x = switch (1) { default -> { yield 1; } };"), "requires a value"),
            (program('int x = switch (1) { case 1 -> 1; default -> "x"; };'), "incompatible"),
            (program("switch (1) { case 1: case 1: }"), "duplicate Java case"),
            (program("switch (1) { default: default: }"), "duplicate Java default"),
            (program("switch (1) { case 1: default -> {} }"), "expected ':'"),
            (program("switch (1) { case 1: continue; }"), "outside Java loop"),
            (program("int n=1; switch (1) { case n: }"), "constant case label"),
            (program('switch (1) { case "a": }'), "incompatible Java case label"),
            (program("int while = 1;"), "expected a name"),
            (program("double d = 2e+;"), "missing Java exponent"),
            (program("if (42) {}"), "incompatible Java types"),
            (program("int a = (2 + 3];"), "unmatched"),
            (program("assert 42;"), "incompatible Java types"),
            (program("foo: { continue foo; }"), "requires a loop label"),
            (program("while (true) break missing;"), "unknown Java label"),
            (program("a: { a: {} }"), "duplicate Java label"),
            (program("do {} while (1);"), "incompatible Java types"),
            (program("for (int i=0, j=i; i<1; i++, j++) {} j++;"), "unknown Java member"),
            ("import unknown.Missing; class Empty {}", "cannot find Java import"),
            ("interface I { int f(); } class A implements I {}", "missing implementation"),
            ("interface I { int f(); } class A implements I { void f() {} }", "incompatible"),
            ("interface I {}" + program("I a = new I();"), "instantiate"),
            ("interface A extends B {} interface B extends A {}", "cyclic"),
            ("@FunctionalInterface interface I { int a(); int b(); }", "functional"),
            (program("int n = 0; n++; Runnable r = () -> System.out.println(n);"), "effectively final"),
            (program("int n = 0; Runnable r = () -> System.out.println(n); n++;"), "final"),
            (program("Runnable r = x -> System.out.println(x);"), "too many Java lambda"),
            (program("int bad = x -> x;"), "functional Java interface"),
            (program("final int n = 3; n++;"), "final"),
            (program("const int n = 3;"), "final"),
            ("class A {final int n;}" + program("A a = new A();"), "final field"),
            ("class A { static final int N=1; }" + program("A.N=4;"), "final"),
            ("class A extends B {} class B extends A {}", "cyclic"),
            ("class A { final int f(){return 1;} } class B extends A { int f(){return 2;} }", "final"),
            ("class A { static void f(int x) {} static int f(int y) { return y; } }", "duplicate Java signature"),
            (program("int[] a = {1, 2}; a.length = 5;"), "non-variable"),
            (program("int[] a = new int[true];"), "integer"),
            (program("int[] a = {1}; System.out.println(a[-1]);"), "array index out of bounds"),
            (program('throw new RuntimeException("uncaught");'), "Uncaught exception: uncaught"),
            (foreign.replace('"abs"', '"unknown"'), "unsupported Java foreign symbol"),
            (foreign.replace("of(JAVA_LONG, ADDRESS)", "of(JAVA_INT, ADDRESS)"), "wrong FunctionDescriptor"),
            (foreign.replace("invokeExact(-42)", "invokeExact(-42L)"), "wrong invokeExact"),
            (foreign.replace("(int) abs", "(long) abs"), "wrong invokeExact return"),
        ]
        for source, expected in errors:
            result = run(CF, "--lang=java", "-e", source, success=False)
            if expected not in result.stderr:
                raise AssertionError(f"expected {expected!r}, got {result.stderr!r}")
        print(f"PASS numeric JIT and Verilog, {len(errors)} error cases")


if __name__ == "__main__":
    main()
