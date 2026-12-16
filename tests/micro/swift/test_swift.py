#!/usr/bin/env python3
"""The Swift frontend, S1: the minimal Int subset lowered directly to IR.

No C emission and no VM: a function is a CFabric core and a local is a flop
slot. Each benchmark kernel under bench/swift is compiled by cfabric and its
printed checksum must match the one swiftc produces and the other hosts agree
on (tools/oracle.py checks that comparison); this test keeps the frontend
itself covered without requiring swiftc.
"""
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"
EXPECTED = {"fact": 479001600, "fib": 832040, "gcd": 37476,
            "sumsq": 333833500, "primes": 24133}


def compiler(*args):
    return subprocess.run([str(CFABRIC), *args], capture_output=True, text=True,
                          timeout=180)


def main():
    if not CFABRIC.exists():
        sys.exit("missing cfabric; run make first")
    for name, want in EXPECTED.items():
        path = ROOT / "bench" / "swift" / f"{name}.swift"
        r = compiler(path)
        assert r.returncode == 0 and r.stdout == f"{want}\n", (name, r.returncode, r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e",
                 "var i = 0; var s = 0; while i < 10 { s = s + i; i = i + 1 }; print(s)")
    assert r.returncode == 0 and r.stdout == "45\n", (r.returncode, r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e",
                 "func add(_ a: Int, _ b: Int) -> Int { return a + b }\nprint(add(20, 22))")
    assert r.returncode == 0 and r.stdout == "42\n", (r.returncode, r.stdout, r.stderr)

    # S6e growth is capped by the 64-element physical storage (Swift grows).
    r = compiler("--lang=swift", "-e",
                 "var a = [1]\nvar i = 0\n"
                 "while i < 70 { a.append(i); i = i + 1 }\n"
                 "print(a.count)\nprint(a[63])")
    assert r.returncode == 0 and r.stdout == "64\n62\n", (r.returncode, r.stdout, r.stderr)

    # S6e guarded no-ops on an empty array (Swift traps instead).
    r = compiler("--lang=swift", "-e",
                 "var a = [1]\na.removeAll()\nprint(a.removeLast())\n"
                 "print(a.remove(at: 0))\nprint(a.count)")
    assert r.returncode == 0 and r.stdout == "0\n0\n0\n", (r.returncode, r.stdout, r.stderr)

    # S7a string concatenation clamps to the 64-character storage (Swift grows).
    forty = "a" * 40
    r = compiler("--lang=swift", "-e",
                 f'let a = "{forty}"\nlet b = "{forty}"\nlet c = a + b\n'
                 f'print(c.count)\nprint(c.hasPrefix(a))')
    assert r.returncode == 0 and r.stdout == "64\ntrue\n", (r.returncode, r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", "print(nope)")
    assert r.returncode != 0 and "unknown variable" in r.stderr, r.stderr

    r = compiler("--lang=swift", "-e",
                 "let x: Int? = 1\nswitch x { case .bogus: print(1) }")
    assert r.returncode != 0 and "optional switch only supports" in r.stderr, r.stderr

    for source, needle in (
        ("if 1 { print(1) }", "condition must be a Bool value"),
        ("print(true + 1)", "requires an Int value"),
        ("print(1 && true)", "requires a Bool value"),
        ("switch true { case true: print(1) }",
         "switch on Bool is not in the subset"),
        ("if let x = 1 { print(1) }",
         "optional binding requires an optional value"),
        ("let o: Int? = 1; if let x = o, x { print(1) }",
         "condition must be a Bool value"),
        ("while let x = 1 { break }",
         "optional binding requires an optional value"),
        ("let o: Int? = 1; while let x = o, x { break }",
         "condition must be a Bool value"),
        ("let x: Int = .some(nil)",
         "'.some(...)' requires an optional type"),
        ("let x: Int? = .some(nil)",
         "'nil' requires an optional type"),
        ("let x: Int = .none",
         "'.none' requires an optional or enum type"),
        ("let x = .none", "cannot infer the type"),
        ("class C { var x: Int }\nprint(1)",
         "requires an explicit init"),
        ("class A {}; class B : A {}; print(1)",
         "class inheritance is not in the subset"),
        ("class C { var x: Int; init() { self.x = 1 } }\n"
         "let c = C(); print(c.y)", "has no member 'y'"),
        ("class C { var x: Int = 1; init() {} }; print(1)",
         "class field default values are not in the subset"),
        ("class C { var x: Int; init() { self.x = 1 } }; print(C())",
         "print of a class is not in the subset"),
        ("protocol P { func f() -> Int }\nclass C: P { init() {} }\nprint(1)",
         "does not implement protocol"),
        ("protocol P { func f() -> Int }\nclass C: P { func f(_ x: Int) -> Int { return x } }\nprint(1)",
         "does not match protocol"),
        ("protocol P { let x: Int }\nprint(1)",
         "protocol let properties/initializers are not in the S4c subset"),
        ("protocol P { var x: Int { } }\nprint(1)",
         "requires { get } or { get set }"),
        ("protocol P { var x: Int { get } }\nstruct S: P { var y: Int }\nprint(1)",
         "does not implement protocol 'P' property 'x'"),
        ("protocol P { var x: Int { get } }\nstruct S: P { var x: Bool }\nprint(1)",
         "property 'x' does not match protocol 'P' type"),
        ("protocol P { var x: Int { get set } }\nstruct S: P { let x: Int }\nprint(1)",
         "is read-only but protocol 'P' requires get set"),
        ("protocol P { var x: Int { get } }\nstruct S: P { var x: Int }\n"
         "var p: P = S(x: 1); p.x = 2; print(p.x)",
         "protocol property 'P.x' is get-only"),
        ("protocol P { func f() -> Int }\nstruct S: P { var x: Int }\nprint(1)",
         "does not implement protocol"),
        ("protocol P { func f() -> Int }\nstruct S: P { func f(_ x: Int) -> Int { return x } }\nprint(1)",
         "does not match protocol"),
        ("protocol P { mutating func f() -> Int }\n"
         "struct S: P { func f() -> Int { return 1 } }\nprint(1)",
         "does not match protocol 'P' mutating requirement"),
        ("protocol P { mutating func f() -> Int }\n"
         "struct S: P { var x: Int; mutating func f() -> Int { return self.x } }\n"
         "func make() -> P { return S(x: 1) }\nprint(make().f())",
         "requires a variable or field receiver"),
        ("class C { mutating func f() -> Int { return 1 } }\nprint(1)",
         "'mutating' is not allowed on class methods"),
        ("struct S { var x: Int; mutating func f() -> Int { return 1 } }\n"
         "print(S(x: 1).f())",
         "requires a variable or field receiver"),
        ("struct S { var x: Int; mutating func f() -> Int { return 1 }; "
         "func g() -> Int { return self.f() } }\nvar s = S(x: 0); print(s.g())",
         "cannot be called from a non-mutating method"),
        ("struct S { var x: Int; func f() -> Int { self.x = 1; return 1 } }\nlet s = S(x: 1); print(s.f())",
         "mutating self in struct/enum methods requires 'mutating'"),
        ("actor A { init() {} }; actor A { init() {} }; print(1)",
         "duplicate type 'A'"),
        ("actor A: P { init() {} }; print(1)",
         "actor inheritance/protocol conformance is not in the S5b subset"),
        ("actor A { var x: Int = 1; init() {} }; print(1)",
         "actor field default values are not in the S5b subset"),
        ("actor A { var x: Int }; print(1)",
         "requires an explicit init"),
        ("actor A { func f(_ x: Bool) -> Int { return 1 } }; print(1)",
         "actor 'A' method parameters must be Int"),
        ("actor A { func f() -> Bool { return true } }; print(1)",
         "actor 'A' method return type must be Int"),
        ("actor A { var x: Int; init() { self.x = 1 } }; let a = A(); print(a.x)",
         "field 'x' is isolated"),
        ("actor A { func f() -> Int { return 1 } }; "
         "func g(_ a: A) -> Int { return a.f() }; print(1)",
         "actor calls are only supported at top level"),
        ("actor A { init() {} }; func g() -> Int { let a = A(); return 0 }; print(1)",
         "actor construction is only supported at top level"),
        ("actor A { init() {} }; let a = A(); let b = A(); let c = A(); "
         "let d = A(); let e = A(); print(1)",
         "can have at most 4 instances in the S5c subset"),
        ("actor A { init() {} }; actor B { init() {} }; actor C { init() {} }; "
         "let a1 = A(); let a2 = A(); let a3 = A(); "
         "let b1 = B(); let b2 = B(); let b3 = B(); "
         "let c1 = C(); let c2 = C(); let c3 = C(); print(1)",
         "at most 8 actor instances are supported"),
        ("actor A { var x: Int; init() { self.x = 0 }; "
         "func f() -> Int { return self.g() }; func g() -> Int { return 1 } }; "
         "let a = A(); print(a.f())",
         "calling an actor method on self is not in the S5b subset"),
        ("actor A { init() {} }; let a = A(); print(a)",
         "print of an actor is not in the S5b subset"),
        ("actor A { init() {} }; let a = A(); async let r = 1; print(await r)",
         "async let initializer must be an actor method call"),
        ("actor A { init() {}; func f() -> Int { return 1 } }; let a = A(); "
         "async let r: Bool = a.f(); print(await r)",
         "async let value must be Int in the S5d subset"),
        ("actor A { init() {}; func f() -> Int { return 1 } }; let a = A(); "
         "async let r = a.f(); print(r)",
         "async let value 'r' must be awaited with 'await'"),
        ("actor A { init() {}; func f() -> Int { return 1 } }; let a = A(); "
         "async let r = a.f(); r = 1; print(await r)",
         "cannot assign to async let value 'r'"),
        ("actor A { init() {}; func f() -> Int { return 1 } }; let a = A(); "
         "async let r = a.f() + 1; print(await r)",
         "async let initializer must be a single actor method call"),
        ("actor A { init() {}; func f() -> Int { return 1 } }; let a = A(); "
         "func g() { async let r = a.f(); print(await r) }; g()",
         "async let is only supported at top level in the S5d subset"),
        ("actor A { init() {}; func f() -> Int { return 1 } }; let a = A();\n" +
         "".join(f"async let r{i} = a.f()\n" for i in range(9)) + "print(1)",
         "at most 8 async let calls are supported in the S5d subset"),
        ("var a = [1, 2, 3]; print(a[5])",
         "constant array index 5 is out of bounds"),
        ("var a = [1, 2, 3]; print(a[-1])",
         "constant array index -1 is out of bounds"),
        ("var a = [1, 2, 3]; switch a { default: print(1) }",
         "switch on an array is not in the S6a subset"),
        ("actor A { init() {} }; let a = A(); var x = [1, 2]; print(1)",
         "arrays and actors in one program are not in the S6a subset"),
        ("actor A { init() {}; func f(_ a: [Int]) -> Int { return 1 } }; print(1)",
         "actor 'A' method parameters must be Int"),
        ("actor A { var a: [Int]; init() {} }; print(1)",
         "array fields are not in the S6a subset"),
        ("struct S { var a: [Int] }; func mk() -> S { return S(a: [1]) }; "
         "mk().a.append(3); print(1)",
         "array method 'append' requires an array variable"),
        ("struct S { var a: [Int]; func f() { self.a.append(1) } }; print(1)",
         "mutating self in struct/enum methods requires 'mutating'"),
        ("var a: [Int] = []; print(1)",
         "empty array literals are not in the S6a subset"),
        ("var a: [Bool] = [true]; print(1)",
         "array element type must be Int"),
        ("struct S { var a: [Int] }; var s = S(a: [1]); "
         "func f(_ a: inout [Int]) {}; f(&s.a); print(1)",
         "'&' requires an array variable"),
        ("struct S { var a: [Int] }; var s = S(a: [1]); s.a[0] += 1; print(1)",
         "array element compound assignment is not in the S6a subset"),
        ("var a = [1, 2, 3]; print(a.count())",
         "array count is a property, not a method"),
        ("let p = ([1, 2], 3); print(1)",
         "arrays in tuples are not in the S6a subset"),
        ("var a = [1, 2]; a = [1, 2, 3]; print(a[0])",
         "array capacity mismatch in the S6a subset"),
        ("var a = [1, 2, 3]; print(a[1..<9])",
         "constant array slice is out of bounds"),
        ("var a = [1, 2, 3]; print(a[0...3])",
         "constant array slice is out of bounds"),
        ("var a = [1, 2, 3]; print(a[2...0])",
         "constant array slice is out of bounds"),
        ("for x in 1 { print(x) }",
         "for loop requires a range or array value"),
        ("print(0..<3)",
         "print of a range is not in the S6c subset"),
        ("protocol P { func f() -> Int }\n"
         "extension P { func g() -> Int { return 1 } }\nprint(1)",
         "has no requirement 'g'"),
        ("protocol P { func f() -> Int }\n"
         "extension P { func f(_ x: Int) -> Int { return x } }\nprint(1)",
         "does not match the requirement"),
        ("protocol P { func f() -> Int }\n"
         "extension P { mutating func f() -> Int { return 1 } }\nprint(1)",
         "mutating protocol extension methods are not in the S4d subset"),
        ("extension Q { func f() -> Int { return 1 } }\nprint(1)",
         "unknown protocol 'Q' in extension"),
        ("struct S {}; extension S { func f() -> Int { return 1 } }; print(1)",
         "extensions on concrete types are not in the S4d subset"),
        ("struct S { func f(_ a: inout [Int]) { } }; print(1)",
         "'inout' parameters are only supported on free functions"),
        ("protocol P { func f(_ a: inout [Int]) }; print(1)",
         "'inout' parameters are only supported on free functions"),
        ("actor A { init() {}; func f(_ a: inout [Int]) { } }; print(1)",
         "'inout' parameters are only supported on free functions"),
        ("func f(_ n: inout Int) { }; print(1)",
         "only 'inout [Int]' parameters are supported"),
        ("func f(_ a: inout [Int]) { }; var n = 1; f(&n)",
         "'&' requires an array variable"),
        ("func f(_ a: inout [Int]) { }; var a = [1, 2]; f(a)",
         "is inout; pass '&variable'"),
        ("func f(_ a: [Int]) { }; var a = [1, 2]; f(&a)",
         "is not an inout parameter"),
        ("func f(_ a: inout [Int]) { a = 1 }; var a = [1, 2]; f(&a)",
         "type mismatch: expected an array"),
        ("var a = [1]; print(a.isEmpty())",
         "array 'isEmpty' is a property, not a method"),
        ("var a = [1]; print(a.first())",
         "array 'first' is a property, not a method"),
        ("var a = [1]; a.append", "array method 'append' must be called"),
        ("var a = [1]; a.append(1, 2)", "'append' expects 1 argument, got 2"),
        ("var a = [1]; a.insert(1)", "'insert' expects 2 arguments, got 1"),
        ("var a = [1]; a.remove()", "'remove(at:)' expects 1 argument, got 0"),
        ("var a = [1]; a.removeLast(1)",
         "'removeLast' expects no arguments, got 1"),
        ("var a = [1]; a.removeAll(1)",
         "'removeAll' expects no arguments, got 1"),
        ("var a = [1]; let x = a.append(2)",
         "a Void array method result cannot be assigned"),
        ("var a = [1]; print(a.append(2))",
         "cannot print a Void array method result"),
        ("func mk() -> [Int] { return [1] }; mk().append(2)",
         "requires an array variable"),
        ("[1, 2].append(3)", "requires an array variable"),
        ("var a = [1]; a.sort()", "array method 'sort' is not in the S6e subset"),
        ("actor A { init() {}; func f(_ s: String) -> Int { return s.count } }; print(1)",
         "actor 'A' method parameters must be Int"),
        ("actor A { var s: String??; init() { self.s = nil } }; print(1)",
         "optional String/array fields in actors are not in the S11a subset"),
        ("actor A { var s: String?; init() { self.s = nil } }; print(1)",
         "optional String/array fields in actors are not in the S11a subset"),
        ("actor A { var s: String; init() { self.s = \"a\" } }; print(1)",
         "string fields are not in the S7a subset"),
        ("let t = (\"a\", 1); print(1)",
         "strings in tuples are not in the S7a subset"),
        ("print(\"\\(true)\")",
         "string interpolation supports Int and String only"),
        ("let a = [1]; print(\"\\(a)\")",
         "string interpolation supports Int and String only"),
        ("print(String())", "String(...) expects 1 argument, got 0"),
        ("print(String(1, 2))", "String(...) expects 1 argument, got 2"),
        ("print(String(true))", "type mismatch"),
        ("print(\"\\u{41}\")", "'\\u{...}' escapes are not in the S7a subset"),
        ("print(\"é\")", "non-ASCII string literals are not in the S7a subset"),
        ("let s = \"\\q\"; print(1)", "unknown escape"),
        ("let s = \"abc\nprint(1)", "unterminated string literal"),
        ("let s = \"" + "a" * 65 + "\"; print(1)",
         "string literal exceeds the 64-character limit"),
        ("let s = \"a\" * \"b\"; print(1)",
         "operator '*' is not supported for String"),
        ("let s = \"a\" + 1; print(1)",
         "string operators require two String values"),
        ("let s = \"a\"; print(s.capitalized())",
         "String method 'capitalized' is not in the S7e subset"),
        ("let s = \"a\"; print(s.isEmpty())",
         "String 'isEmpty' is a property, not a method"),
        ("let s = \"a\"; print(s.count())",
         "String count is a property, not a method"),
        ("let s = \"a\"; print(s[0])", "subscript requires an array value"),
        ("let s = \"a\"; switch s { default: print(1) }",
         "switch on a String is not in the S7a subset"),
        ("var s = \"a\"; s -= \"b\"; print(1)",
         "operator '-=' is not supported for String in the S7e subset"),
        ("var s = \"a\"; s += 1; print(1)", "type mismatch"),
        ("let s = \"a\"; print(s.contains())",
         "'contains' expects 1 argument, got 0"),
        ("let s = \"a\"; print(s.contains(\"a\", \"b\"))",
         "'contains' expects 1 argument, got 2"),
        ("let s = \"a\"; print(s.contains(1))", "type mismatch"),
        ("let s = \"a\"; print(s.contains)",
         "String method 'contains' must be called"),
        ("let s = \"a\"; print(s.uppercased(1))",
         "'uppercased' expects no arguments, got 1"),
        ("let s = \"a\"; print(s.uppercased)",
         "String method 'uppercased' must be called"),
        ("let s = \"a\"; print(s.lowercased(1))",
         "'lowercased' expects no arguments, got 1"),
        ("let s = \"a\"; print(s.replacingOccurrences(of: \"a\"))",
         "'replacingOccurrences' expects 2 arguments, got 1"),
        ("let s = \"a\"; print(s.replacingOccurrences(of: 1, with: \"b\"))",
         "type mismatch"),
        ("let s = \"a\"; print(s.replacingOccurrences)",
         "String method 'replacingOccurrences' must be called"),
        ("let c = \"" + "x" * 40 + "\" + \"" + "y" * 40 + "\"; print(1)",
         "constant string concatenation exceeds"),
        ("var a = [1]; a.append(true)", "type mismatch"),
        ("var a = [1]; a.removeLast(1, 2)", "expects no arguments"),
        ("func f(_ a: inout [Int]) { }; var a = [1, 2]; f(&a[0])",
         "only whole 'inout [Int]' variables"),
        ("func f(_ a: inout [Int], _ b: inout [Int]) { }; "
         "var a = [1, 2]; f(&a, &a)",
         "overlapping inout access to 'a'"),
        ("func f(_ a: inout [Int]) { }; f(&[1, 2])",
         "'&' requires an array variable name"),
        ("func f<T>(_ x: T) -> T { return x }\nprint(f<Int>(1))",
         "explicit generic arguments are not in the S8a subset"),
        ("protocol P<T> { func f() -> Int }\nprint(1)",
         "generic types are only supported on structs, enums and classes in the S8c subset"),
        ("actor A<T> { init() {} }\nprint(1)",
         "generic types are only supported on structs, enums and classes in the S8c subset"),
        ("struct Box<T> { var value: T }\nlet x: Box = Box(value: 1)\nprint(1)",
         "generic type 'Box' requires type arguments in the S8c subset"),
        ("struct Box<T> { var value: T }\n"
         "let x: Box<Int, Bool> = Box(value: 1)\nprint(1)",
         "expects 1 type arguments, got 2"),
        ("struct Box<T> { var value: T }\n"
         "func f<T>(_ x: Box<T>) -> T { return x.value }\nprint(1)",
         "generic type argument containing a type parameter is not in the S8c subset"),
        ("class C { init<T>(_ x: Int) {} }\nprint(1)",
         "cannot infer generic type parameter 'T' for 'init'"),
        ("protocol P { func f() -> Int }; struct N {}; "
         "class C { var n: Int; init<T: P>(_ x: T) { self.n = 1 } }; "
         "let c = C(N()); print(1)",
         "type does not conform to protocol 'P' required by generic parameter 'T' of 'init'"),
        ("class Pair<T> { var a: T; var b: T; "
         "init<U>(_ x: T, _ y: U) where U == T { self.a = x; self.b = y } }; "
         "let p = Pair(1, \"x\"); print(1)",
         "where equality constraint is not satisfied for 'init' (String == Int)"),
        ("class C { init<T>(_ x: T) {}; init(_ y: Int) {} }\nprint(1)",
         "duplicate init in class 'C'"),
        ("struct Box<T> { var value: T }\nlet x = Box(value: nil)",
         "cannot infer generic type parameter 'T' for 'Box'"),
        ("struct Box<T> { var value: T }\nstruct Box { var x: Int }\nprint(1)",
         "duplicate type 'Box'"),
        ("protocol P { func f<T>(_ x: T) -> T }; "
         "struct S: P { func f(_ x: Int) -> Int { return x } }; print(1)",
         "struct 'S' method 'f' does not match protocol 'P'"),
        ("protocol P { func f<T>(_ x: T) -> T }; "
         "extension P { func f<T>(_ x: T) -> String { return \"x\" } }; print(1)",
         "default method 'P.f' does not match the requirement"),
        ("protocol P { func f<T>() -> T }; print(1)",
         "cannot infer generic type parameter 'T' for 'f'"),
        ("actor A { init() {}; func f<T>(_ x: T) -> T { return x } }\nprint(1)",
         "generic methods are only supported on concrete structs, enums and classes in the S8b subset"),
        ("class Box<T> { init<U>() {} }\nprint(1)",
         "cannot infer generic type parameter 'U' for 'init'"),
        ("struct S { var x: Int; func f<T>(_ x: T) -> T { return x } }\n"
         "var s = S(x: 1); print(s.f<Int>(2))",
         "explicit generic arguments are not in the S8b subset"),
        ("func make<T>() -> T { return 1 }\nprint(1)",
         "cannot infer generic type parameter 'T' for 'make'"),
        ("func f<T>(_ x: T) -> T { return x }\nprint(f(nil))",
         "cannot infer generic type parameter 'T' for 'f'"),
        ("func pair<T>(_ a: T, _ b: T) -> T { return a }\n"
         "print(pair(1, \"x\"))",
         "conflicting inferred types for generic parameter 'T' of 'pair'"),
        ("func f<T>(_ a: [T]) -> T { return a[0] }\nprint(1)",
         "array of a generic type parameter is not in the S8a subset"),
        ("func f<T>(_ a: T?) -> Int { return 0 }\nprint(1)",
         "optional generic type parameter is not in the S8a subset"),
        ("func f<T>(_ a: (T, Int)) -> Int { return 0 }\nprint(1)",
         "tuple with a generic type parameter is not in the S8a subset"),
        ("func f<T>(_ a: inout T) { }\nprint(1)",
         "inout generic type parameters are not in the S8a subset"),
        ("func f<T: Equatable>(_ a: T) -> T { return a }\nprint(1)",
         "unknown protocol 'Equatable' in generic constraint"),
        ("protocol P { func f() -> Int }\n"
         "struct S { func f() -> Int { return 1 } }\n"
         "func g<T: P>(_ x: T) -> T { return x }\nprint(g(S()))",
         "type does not conform to protocol 'P' required by generic parameter 'T' of 'g'"),
        ("protocol C { associatedtype Item }\n"
         "struct S: C { var x: Int }\nprint(1)",
         "does not implement protocol 'C' associated type 'Item'"),
        ("protocol C { associatedtype Item; func get() -> Item }\n"
         "struct S: C { typealias Item = Int; func get() -> Bool { return true } }\n"
         "print(1)", "does not match protocol 'C'"),
        ("protocol P { func f() -> Int }\n"
         "protocol C { associatedtype Item: P }\n"
         "struct S: C { typealias Item = Int }\nprint(1)",
         "associated type 'Item' does not conform to protocol 'P'"),
        ("protocol C { associatedtype Item; func get() -> Item }\n"
         "struct S: C { typealias Item = Int; var v: Int; "
         "func get() -> Int { return self.v } }\n"
         "let x: C = S(v: 1)\nprint(1)",
         "has associated types and cannot be used as an existential type in the S8d subset"),
        ("protocol C { associatedtype Item; func get() -> Item }\n"
         "func f<T: C>(_ x: T) -> T.Missing { return 1 }\nprint(1)",
         "associated type 'Missing' is not declared by constraints of generic parameter 'T'"),
        ("func f<T>(_ x: T) -> T where T: Equatable { return x }\nprint(1)",
         "unknown protocol 'Equatable' in generic constraint"),
        ("func f<T>(_ x: T) -> T where T.Item == Int { return x }\nprint(1)",
         "associated type 'Item' is not declared by constraints of generic parameter 'T'"),
        ("func same<T>(_ a: T, _ b: T) -> T where T == Int { return a + b }\n"
         "print(same(\"a\", \"b\"))",
         "where equality constraint is not satisfied for 'same' (String == Int)"),
        ("protocol P { associatedtype Item; func a() -> Item; func b() -> Item }\n"
         "struct S: P { func a() -> Int { return 1 }; "
         "func b() -> String { return \"x\" } }\nprint(1)",
         "associated type 'Item' is inferred inconsistently for struct 'S'"),
        ("func f<T, T>(_ a: T) -> T { return a }\nprint(1)",
         "duplicate generic type parameter 'T'"),
        ("func f<T, U, V, W, X>(_ a: T) -> T { return a }\nprint(1)",
         "at most 4 type parameters"),
        ("func f<>() { }\nprint(1)",
         "requires at least one type parameter"),
        ("func f<T>(_ a: T) -> T { return a }\n"
         "func f<T>(_ a: T) -> T { return a }\nprint(1)",
         "duplicate function 'f'"),
    ):
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode != 0 and needle in r.stderr, (source, r.stderr)

    # S8a: monomorphized instances are capped at 64.
    cap_src = [f"struct S{i} {{ var x: Int }}" for i in range(32)]
    cap_src += [f"enum E{i} {{ case a{i} }}" for i in range(32)]
    cap_src.append("func id<T>(_ x: T) -> T { return x }")
    cap_src.append("let v0 = id(1)")
    cap_src += [f"let v{i + 1} = id(S{i}(x: 1))" for i in range(32)]
    cap_src += [f"let w{i} = id(E{i}.a{i})" for i in range(32)]
    r = compiler("--lang=swift", "-e", "\n".join(cap_src))
    assert r.returncode != 0 and "too many generic function instances" in r.stderr, r.stderr

    # S2: switch, payload-free enums, optionals and flattened structs.
    s2_cases = {
        "switch": ("""func classify(_ n: Int) -> Int {
    switch n {
    case 0:
        return 100
    case 1, 2:
        return 200
    case -1:
        return 300
    default:
        return 400
    }
}
print(classify(0) + classify(2) + classify(-1) + classify(9))
""", 1000),
        "enum": ("""enum Color { case red, green, blue }
func code(_ c: Color) -> Int {
    switch c {
    case .red:
        return 1
    case .green:
        return 2
    default:
        return 3
    }
}
let c: Color = Color.green
let d: Color = .blue
print(code(c) + code(.blue) + code(d) + code(.red))
""", 9),
        "optional": ("""func maybe(_ n: Int) -> Int? {
    if n < 0 { return nil }
    return n * 2
}
func value(_ n: Int) -> Int {
    if let v = maybe(n) {
        return v
    } else {
        return -1
    }
}
let x: Int? = maybe(5)
let y: Int? = nil
print(value(5) + value(-3) + (x ?? 0) + (y ?? 7) + (x! - 10))
""", 26),
        "struct": ("""struct Point {
    var x: Int
    var y: Int
}
func sum(_ p: Point) -> Int {
    return p.x + p.y
}
var p = Point(x: 3, y: 4)
let q = p
p.x = 10
print(sum(p) + sum(q) + p.x + q.y)
""", 35),
        "struct_return": ("""struct Point {
    var x: Int
    var y: Int
}
func make(_ x: Int, _ y: Int) -> Point {
    return Point(x: x, y: y)
}
func addp(_ a: Point, _ b: Point) -> Point {
    return Point(x: a.x + b.x, y: a.y + b.y)
}
let a = make(3, 4)
let b = addp(a, make(10, 20))
print(b.x + b.y + a.x + a.y)
""", 44),
        "nested_struct": ("""struct Point { var x: Int; var y: Int }
struct Rect { var a: Point; var b: Point }
func area(_ r: Rect) -> Int {
    return (r.b.x - r.a.x) * (r.b.y - r.a.y)
}
var r = Rect(a: Point(x: 1, y: 2), b: Point(x: 5, y: 7))
let p = r.a
r.a.x = 10
print(area(r) + p.x + r.a.y + r.b.x)
""", -17),
        "optional_struct": ("""struct Point { var x: Int; var y: Int }
func maybe(_ n: Int) -> Point? {
    if n < 0 { return nil }
    return Point(x: n, y: n * 2)
}
func total(_ n: Int) -> Int {
    if let p = maybe(n) { return p.x + p.y }
    return -1
}
let a: Point? = maybe(4)
let b: Point? = nil
let c: Point = a ?? Point(x: 1, y: 2)
let d: Point = b ?? Point(x: 3, y: 4)
var extra = 0
if a != nil { extra = extra + 1 }
if b == nil { extra = extra + 1 }
print(total(4) + total(-1) + c.x + c.y + d.x + d.y + extra)
""", 32),
        "tuple": ("""func pair(_ x: Int, _ y: Int) -> (Int, Int) {
    return (x + y, x - y)
}
let p: (Int, Int) = pair(10, 3)
var q = p
q.0 = 99
print(p.0 + p.1 + q.0 + q.1)
""", 126),
        "mutual": ("""func even(_ n: Int) -> Int {
    if n < 1 { return 1 }
    return odd(n - 1)
}
func odd(_ n: Int) -> Int {
    if n < 1 { return 0 }
    return even(n - 1)
}
print(even(10) * 10 + odd(9) + even(7))
""", 11),
        "forward": ("""print(add(2, 3))
func add(_ a: Int, _ b: Int) -> Int { return a + b }
""", 5),
        "tuple_destructuring": ("""func pair(_ x: Int, _ y: Int) -> (Int, Int) { return (x + y, x - y) }
let (a, b): (Int, Int) = pair(10, 3)
var (c, _) = pair(a, b)
let ((d, e), f) = ((1, 2), 3)
print(a + b + c + d * 100 + e * 10 + f)
""", 163),
        "payload_enum": ("""enum Shape {
    case none
    case circle(Int)
    case rect(Int, Int)
}
enum Maybe {
    case nothing
    case just(Int)
}
func area(_ s: Shape) -> Int {
    switch s {
    case .none:
        return 0
    case .circle(let r):
        return r * r * 3
    case .rect(let w, let h):
        return w * h
    }
}
func get(_ m: Maybe) -> Int {
    switch m {
    case let .just(x):
        return x
    case .nothing:
        return -1
    }
}
let a: Shape = .none
let b: Shape = Shape.circle(4)
let c: Shape = .rect(5, 6)
print(area(a) + area(b) + area(c) + get(.just(42)) + get(.nothing))
""", 119),
        "tuple_assign": ("""func pair(_ x: Int, _ y: Int) -> (Int, Int) { return (x + y, x - y) }
var a = 0
var b = 0
(a, b) = pair(10, 3)
let (c, d) = pair(a, b)
(a, b) = (b, a)
var x = 0
var y = 0
((x, y), _) = ((4, 5), 6)
print(a * 1000 + b * 100 + c * 10 + d + x + y)
""", 8515),
        "mutual_non_tail": ("""func f(_ n: Int) -> Int {
    if n < 1 { return 1 }
    let x = n * 2
    let y = g(n - 1)
    return x + y
}
func g(_ n: Int) -> Int {
    if n < 1 { return 3 }
    let z = n
    return z + f(n - 1)
}
print(f(4))
""", 17),
        "mutual_external": ("""func bump(_ n: Int) -> Int { return n + 1 }
func f(_ n: Int) -> Int {
    if n < 1 { return 1 }
    let x = n * 2
    let y = g(n - 1)
    return bump(x + y)
}
func g(_ n: Int) -> Int {
    if n < 1 { return 3 }
    let z = n
    return z + f(n - 1)
}
print(f(4))
""", 19),
        "non_scalar_print": ("""struct Point { var x: Int; var y: Int }
enum Color { case red, green, blue }
enum Shape { case none; case circle(Int); case rect(Int, Int); case box(x: Int, y: Int) }
let p = Point(x: 3, y: 4)
let col = Color.green
let s1: Shape = .circle(4)
let s2: Shape = .rect(5, 6)
let s3: Shape = .box(x: 1, y: 2)
let s4: Shape = .none
let o: Int? = 5
let n: Int? = nil
let t = (1, (2, 3))
print(p)
print(col)
print(s1)
print(s2)
print(s3)
print(s4)
print(o)
print(n)
print(t)
print(p.x, col)
""", """Point(x: 3, y: 4)
green
circle(4)
rect(5, 6)
box(x: 1, y: 2)
none
Optional(5)
nil
(1, (2, 3))
3 green
"""),
        "short_circuit": ("""func chat(_ x: Int) -> Int {
    print(x)
    return x
}
var s = 0
if chat(0) != 0 && chat(2) != 0 { s = s + 1 }
if chat(1) != 0 || chat(3) != 0 { s = s + 10 }
if (chat(1) != 0) && (chat(4) != 0) { s = s + 100 }
if (chat(0) != 0) || (chat(5) != 0) { s = s + 1000 }
if chat(1) != 0 && chat(1) != 0 && chat(0) != 0 { s = s + 10000 }
if chat(0) != 0 || chat(0) != 0 || chat(6) != 0 { s = s + 100000 }
print(s)
""", """0
1
1
4
0
5
1
1
0
0
0
6
101110
"""),
        "optional_switch": ("""func describe(_ x: Int?) -> Int {
    switch x {
    case nil:
        return -1
    case .some(let v):
        return v * 2
    }
}
func alt(_ x: Int?) -> Int {
    switch x {
    case .none:
        return 0
    case let v?:
        return v + 10
    }
}
func lit(_ x: Int?) -> Int {
    switch x {
    case 1?:
        return 111
    case 2?:
        return 222
    default:
        return 333
    }
}
struct P { var x: Int; var y: Int }
func optstruct(_ p: P?) -> Int {
    switch p {
    case nil:
        return 0
    case let q?:
        return q.x + q.y
    }
}
let a: Int? = 5
let b: Int? = nil
let one: Int? = 1
let two: Int? = 2
print(describe(a) + describe(b) + alt(a) + alt(b) + lit(one) + lit(two) + lit(b) + lit(a) + optstruct(P(x: 3, y: 4)) + optstruct(nil))
""", 1030),
        "optional_binding_destructuring": ("""func pairOpt(_ n: Int) -> (Int, Int)? {
    if n < 0 { return nil }
    return (n, n + 1)
}
func sumPair(_ n: Int) -> Int {
    if let (a, b): (Int, Int) = pairOpt(n) {
        return a + b
    }
    return -1
}
func deep(_ n: Int) -> ((Int, Int), Int)? {
    if n < 0 { return nil }
    return ((n, n + 1), n + 2)
}
func deepSum(_ n: Int) -> Int {
    if var ((a, b), c) = deep(n) {
        a = a + 1
        return a + b + c
    }
    return -1
}
print(sumPair(3) + sumPair(-2))
print(deepSum(4) + deepSum(-1))
""", """6
15
"""),
        "nested_optional_patterns": ("""enum Maybe { case nothing; case just(Int) }
func optEnum(_ n: Int) -> Maybe? {
    if n < 0 { return nil }
    if n == 0 { return .nothing }
    return .just(n)
}
func classify(_ n: Int) -> Int {
    switch optEnum(n) {
    case nil: return -1
    case .some(.nothing): return 0
    case .some(.just(let v)): return v * 2
    }
}
func innerOpt(_ n: Int) -> Int? {
    if n < 0 { return nil }
    return n
}
func doubleOpt(_ n: Int) -> Int?? {
    if n < -10 { return nil }
    return innerOpt(n)
}
func classify2(_ n: Int) -> Int {
    switch doubleOpt(n) {
    case nil: return -2
    case .some(nil): return -1
    case .some(.some(let v)): return v + 10
    }
}
func pairOpt(_ n: Int) -> (Int, Int)? {
    if n < 0 { return nil }
    return (n, n + 1)
}
func classifyTuple(_ n: Int) -> Int {
    switch pairOpt(n) {
    case nil: return -100
    case .some((let a, let b)): return a * 10 + b
    }
}
func classifyLit(_ n: Int) -> Int {
    switch doubleOpt(n) {
    case .some(.some(1)): return 111
    default: return 7
    }
}
print(classify(5) + classify(0) + classify(-1))
print(classify2(6) + classify2(-5) + classify2(-20))
print(classifyTuple(3) + classifyTuple(-1))
print(classifyLit(3) + classifyLit(1))
""", """9
13
-66
118
"""),
        "bool_semantics": ("""func isEven(_ n: Int) -> Bool {
    return n % 2 == 0
}
func check(_ n: Int) -> Int {
    if isEven(n) && n > 0 {
        return 1
    }
    if isEven(n) || n < 0 {
        return 2
    }
    return 3
}
let a: Bool = true
let b: Bool = false
let c: Bool? = a
let d: Bool? = nil
let e: Bool? = true
print(a)
print(b)
print(!a)
print(a && b)
print(a || b)
print(1 < 2, 2 < 1, 3 == 3, 3 != 3, true == false, true != false)
print(c)
print(d)
var extra = 0
if c == e { extra = extra + 10 }
if d == nil { extra = extra + 20 }
if a != b { extra = extra + 30 }
print(extra)
print(check(4) + check(-3) + check(1))
var i = 0
var s = 0
while i < 5 && !(i == 2) {
    s = s + i
    i = i + 1
}
print(s)
""", """true
false
false
false
true
true false true false false true
Optional(true)
nil
60
6
1
"""),
        "multi_conditions": ("""func maybe(_ n: Int) -> Int? {
    if n < 0 { return nil }
    return n
}
func noisy(_ n: Int) -> Int {
    print(n)
    return n
}
func pairOpt(_ n: Int) -> (Int, Int)? {
    if n < 0 { return nil }
    return (n, n + 1)
}
func score(_ a: Int, _ b: Int) -> Int {
    if let x = maybe(a), let y = maybe(noisy(b)), x > 0, y > 0 {
        return x + y
    } else {
        return -1
    }
}
func pairScore(_ n: Int) -> Int {
    if let (a, b) = pairOpt(n), a > 0 {
        return a * 10 + b
    }
    return -1
}
print(score(2, 3))
print(score(-1, 9))
print(pairScore(4))
print(pairScore(-2))
var i = 5
var s = 0
while let v = maybe(i), v > 2 {
    s = s + v
    i = i - 1
}
print(s)
var flag = 0
if true, 2 > 1, 1 < 2 {
    flag = 7
}
print(flag)
""", """3
5
-1
45
-1
12
7
"""),
        "optional_constructors": ("""enum Shape { case none; case circle(Int); case rect(Int, Int) }
struct Box { var value: Int?; var flag: Bool? }
func mk(_ n: Int) -> Int? {
    if n < 0 { return .none }
    return .some(n * 2)
}
func wrapNil() -> Int?? {
    return .some(nil)
}
func wrapNone() -> Int?? {
    return .some(.none)
}
func use(_ value: Int?) -> Int {
    if let v = value { return v }
    return -1
}
let x: Int? = .some(5)
let y: Int? = .none
let z: Int?? = .some(nil)
let w: Int?? = .some(.some(7))
let v: Int?? = .some(.none)
print(x)
print(y)
print(z)
print(w)
print(v)
print(wrapNil())
print(wrapNone())
print(use(.some(9)) + use(.none))
print(.some(4) ?? 0)
print(mk(3) ?? 0)
print(mk(-1) ?? 100)
let box = Box(value: .some(11), flag: .some(true))
print(box.value)
print(box.flag)
let s1: Shape = .none
let s2: Shape = Shape.circle(4)
let s3: Shape = .rect(5, 6)
func area(_ s: Shape) -> Int {
    switch s {
    case .none: return 0
    case .circle(let r): return r * r
    case .rect(let a, let b): return a * b
    }
}
print(area(s1) + area(s2) + area(s3))
switch w {
case .some(.some(let n)): print(n)
case .some(nil): print(-1)
case nil: print(-2)
}
""", """Optional(5)
nil
Optional(nil)
Optional(Optional(7))
Optional(nil)
Optional(nil)
Optional(nil)
8
4
6
100
Optional(11)
Optional(true)
46
7
"""),
        "classes": ("""struct Point { var x: Int; var y: Int }
class Node {
    var value: Int
    var next: Node?
    var point: Point
    init(_ value: Int, _ point: Point) {
        self.value = value
        self.next = nil
        self.point = point
    }
    func add(_ n: Int) -> Int {
        self.value = self.value + n
        return self.value
    }
    func bump() -> Int {
        return self.add(2) + 1
    }
}
class Pair {
    var a: Node
    var b: Node
    init(_ a: Node, _ b: Node) {
        self.a = a
        self.b = b
    }
    func sum() -> Int {
        return self.a.value + self.b.value
    }
}
func run() -> Int {
    let n = Node(3, Point(x: 4, y: 5))
    let alias = n
    let r = alias.bump()
    let m = Node(10, Point(x: 1, y: 1))
    n.next = .some(m)
    n.point.x = 9
    var total = r + n.value + n.point.x + n.point.y
    if let q = n.next {
        total = total + q.value
    }
    let p = Pair(n, m)
    total = total + p.sum()
    return total
}
func identityCheck() -> Int {
    let a = Node(1, Point(x: 2, y: 3))
    let b = Node(1, Point(x: 2, y: 3))
    let c = a
    var r = 0
    if a === b { r = r + 1 }
    if a !== b { r = r + 2 }
    if a === c { r = r + 4 }
    return r
}
print(run() + identityCheck())
let maybe: Node? = .some(Node(7, Point(x: 1, y: 1)))
if let p = maybe {
    print(p.add(1))
}
let none: Node? = nil
if none == nil { print(1) }
""", """56
8
1
"""),
        "protocols": ("""protocol Shape {
    func area() -> Int
    func scaled(_ k: Int) -> Int
}
class Rect: Shape {
    var w: Int
    var h: Int
    init(_ w: Int, _ h: Int) {
        self.w = w
        self.h = h
    }
    func area() -> Int { return self.w * self.h }
    func scaled(_ k: Int) -> Int { return self.area() * k }
}
class Square: Shape {
    var s: Int
    init(_ s: Int) {
        self.s = s
    }
    func area() -> Int { return self.s * self.s }
    func scaled(_ k: Int) -> Int { return self.area() * k }
}
func areaOf(_ shape: Shape) -> Int {
    return shape.area()
}
class Holder {
    var shape: Shape
    init(_ shape: Shape) {
        self.shape = shape
    }
    func area() -> Int {
        return self.shape.area()
    }
}
let r: Shape = Rect(3, 4)
let s: Shape = Square(5)
print(areaOf(r) + areaOf(s) + r.scaled(2) + s.scaled(3))
let maybe: Shape? = .some(Rect(2, 6))
if let q = maybe {
    print(q.area())
}
let none: Shape? = nil
if none == nil { print(1) }
let h = Holder(Square(7))
print(h.area())
""", """136
12
1
49
"""),
        "protocols_aggregate": ("""struct Pair { var x: Int; var y: Int }
protocol Maker {
    func make(_ n: Int) -> Pair
    func sum(_ p: Pair) -> Int
}
class MakerImpl: Maker {
    var base: Int
    init(_ base: Int) { self.base = base }
    func make(_ n: Int) -> Pair { return Pair(x: n, y: self.base) }
    func sum(_ p: Pair) -> Int { return p.x + p.y + self.base }
}
func use(_ m: Maker) -> Int {
    let p = m.make(3)
    return p.x + p.y + m.sum(p)
}
print(use(MakerImpl(4)))
""", """18
"""),
        "protocols_value_types": ("""protocol Shape {
    func area() -> Int
    func describe() -> Int
}
struct Rect: Shape {
    var w: Int
    var h: Int
    func area() -> Int { return self.w * self.h }
    func describe() -> Int { return self.area() + 1 }
}
enum Kind: Shape {
    case none
    case small(Int)
    case big(Int, Int)
    func area() -> Int {
        switch self {
        case .none: return 0
        case .small(let n): return n * n
        case .big(let a, let b): return a * b
        }
    }
    func describe() -> Int { return self.area() * 2 }
}
class Circle: Shape {
    var r: Int
    init(_ r: Int) { self.r = r }
    func area() -> Int { return self.r * self.r * 3 }
    func describe() -> Int { return self.area() + 5 }
}
func use(_ shape: Shape) -> Int { return shape.area() + shape.describe() }
let r: Shape = Rect(w: 3, h: 4)
let k1: Shape = Kind.small(5)
let k2: Shape = Kind.big(2, 3)
let k0: Shape = Kind.none
let c: Shape = Circle(2)
print(use(r) + use(k1) + use(k2) + use(k0) + use(c))
let maybe: Shape? = .some(Rect(w: 2, h: 5))
if let s = maybe { print(s.area()) }
print(r.area() + k1.describe())
let p = Rect(w: 7, h: 2)
print(p.area(), p.describe())
""", """147
10
62
14 15
"""),
        "mutating_values": ("""struct Point { var x: Int; var y: Int }
struct Counter {
    var value: Int
    var p: Point
    mutating func add(_ n: Int) -> Int {
        self.value = self.value + n
        self.p.x = self.p.x + n
        return self.value + self.p.x
    }
    mutating func replace(_ v: Int) -> Point {
        self.value = v
        return Point(x: self.value, y: self.p.y)
    }
}
enum Light {
    case off
    case on
    mutating func toggle() -> Int {
        switch self {
        case .off: self = .on; return 1
        case .on: self = .off; return 0
        }
    }
    func value() -> Int {
        switch self {
        case .off: return 0
        case .on: return 1
        }
    }
}
var c = Counter(value: 3, p: Point(x: 1, y: 2))
print(c.add(4))
print(c.add(2))
var d = c
print(d.add(1))
print(c.value)
let q = c.replace(10)
print(q.x + q.y)
print(c.value)
var l = Light.off
print(l.toggle())
print(l.value())
print(l.toggle())
print(l.value())
""", """12
16
18
9
12
10
1
1
0
0
"""),
        "protocol_properties": ("""protocol Counterish {
    var value: Int { get set }
    var tag: Int { get }
    mutating func bump(_ n: Int) -> Int
    func total() -> Int
}
struct Counter: Counterish {
    var value: Int
    let tag: Int
    mutating func bump(_ n: Int) -> Int {
        self.value = self.value + n
        return self.value
    }
    func total() -> Int { return self.value * 2 }
}
class Box: Counterish {
    var value: Int
    let tag: Int
    init(_ v: Int, _ t: Int) {
        self.value = v
        self.tag = t
    }
    func bump(_ n: Int) -> Int {
        self.value = self.value + n
        return self.value
    }
    func total() -> Int { return self.value * 3 }
}
func readTotal(_ c: Counterish) -> Int { return c.value + c.tag + c.total() }
var c: Counterish = Counter(value: 5, tag: 1)
print(c.value)
print(c.tag)
print(c.bump(2))
print(c.value)
print(readTotal(c))
var c2 = c
c.value = 100
print(c.value)
print(c2.value)
print(c.bump(1))
print(c.value)
var b: Counterish = Box(10, 2)
print(b.value + b.tag)
print(b.bump(3))
print(b.value)
b.value = 20
print(b.value)
""", """5
1
7
7
22
100
7
101
101
12
13
13
20
"""),
        "actors": ("""func twice(_ x: Int) -> Int { return x * 2 }
actor Counter {
    var value: Int
    var calls: Int
    init(_ start: Int) {
        self.value = start
        self.calls = 0
    }
    func add(_ n: Int) -> Int {
        self.value = self.value + twice(n)
        self.calls = self.calls + 1
        return self.value
    }
    func state() -> Int { return self.calls * 1000 + self.value }
}
actor Ledger {
    var total: Int
    init(_ start: Int) { self.total = start }
    func put(_ x: Int) -> Int {
        self.total = self.total + x
        return self.total
    }
    func reset() { self.total = 0 }
}
let c = Counter(10)
let l = Ledger(-100)
var i = 1
var sum = 0
while i <= 3 {
    sum = sum + (await c.add(i))
    sum = sum + (await l.put(-i))
    i = i + 1
}
await c.add(10000000000)
await l.reset()
print(sum)
print(await c.state())
print(await l.put(7))
""", """-260
20000004022
7
"""),
        "actor_instances": ("""actor Counter {
    var v: Int
    init(_ s: Int) { self.v = s }
    func add(_ n: Int) -> Int {
        self.v = self.v + n
        return self.v
    }
}
let a = Counter(10)
let b = Counter(100)
let alias = a
print(await a.add(1))
print(await b.add(2))
print(await alias.add(3))
print(await b.add(4))
print(await a.add(5))
""", """11
102
14
106
19
"""),
        "actor_values": ("""struct Point { var x: Int; var y: Int }
actor Box {
    var p: Point
    var flag: Bool
    var maybe: Int?
    init(_ x: Int) {
        self.p = Point(x: x, y: 2)
        self.flag = true
        self.maybe = nil
    }
    func move(_ d: Int) -> Int {
        self.p.x = self.p.x + d
        if self.flag {
            self.flag = false
            return self.p.x * 10 + self.p.y
        }
        return self.p.x
    }
    func set(_ v: Int) -> Int {
        self.maybe = .some(v)
        if let m = self.maybe { return m }
        return -1
    }
}
let b = Box(3)
print(await b.move(4))
print(await b.move(1))
print(await b.set(9))
""", """72
8
9
"""),
        "actor_async_let": ("""actor Counter {
    var v: Int
    var total: Int
    init(_ s: Int) { self.v = s; self.total = 0 }
    func add(_ n: Int) -> Int {
        self.v = self.v + n
        self.total = self.total + n
        return n * 2
    }
    func get() -> Int { return self.v }
}
actor Echo {
    var bias: Int
    init(_ b: Int) { self.bias = b }
    func ping(_ n: Int) -> Int { return n + self.bias }
}
let a = Counter(0)
let b = Echo(100)
async let r1 = a.add(1)
async let r2 = b.ping(1)
async let r3 = a.add(2)
async let r4 = a.add(3)
async let r5 = a.add(4)
async let r6 = a.add(5)
async let r7 = a.add(6)
async let r8 = b.ping(2)
var s = await r8
s = s + (await r2)
s = s + (await r1)
s = s + (await r3)
s = s + (await r4)
s = s + (await r5)
s = s + (await r6)
s = s + (await r7)
print(s + (await a.get()) * 1000)
print(await r1)
""", """21245
2
"""),
        "actor_async_loop": ("""actor Counter {
    var v: Int
    init(_ s: Int) { self.v = s }
    func add(_ n: Int) -> Int {
        self.v = self.v + n
        return self.v
    }
}
let a = Counter(10)
var i = 1
var sum = 0
while i <= 3 {
    async let r = await a.add(i)
    sum = sum + (await r)
    i = i + 1
}
print(sum)
print(await a.add(0))
""", """40
16
"""),
        "actor_async_queue": ("""actor Counter {
    var v: Int
    var total: Int
    init(_ s: Int) { self.v = s; self.total = 0 }
    func add(_ n: Int) -> Int {
        self.v = self.v + n
        self.total = self.total + n
        return n * 2
    }
    func get() -> Int { return self.v }
}
let a = Counter(0)
async let r1 = a.add(1)
async let r2 = a.add(2)
async let r3 = a.add(3)
async let r4 = a.add(4)
var s = await r4
s = s + (await r3)
s = s + (await r2)
s = s + (await r1)
print(s + (await a.get()) * 1000)
print(await r1)
""", """10020
2
"""),
        "arrays": ("""func firstPair() -> Int {
    let pair = [9, 8]
    return pair[0] * 10 + pair[1]
}
var a = [1, 2, 3]
print(a.count)
print(a[0] + a[2])
a[1] = 10
var b = a
b[1] = 20
a = [4, 5, 6]
var i = 0
var sum = 0
while i < a.count {
    sum = sum + a[i]
    i = i + 1
}
print(sum)
print(a[1] + b[1] + firstPair())
var c: [Int] = [7, 8]
print(c.count + c[1])
var d = [1, 2, 3]
var e = [4, 5, 6]
d = e
e[0] = 99
print(d[0] + e[0])
""", """3
4
15
123
10
103
"""),
        "arrays_rtl": ("""func firstPair() -> Int {
    let pair = [9, 8]
    return pair[0] * 10 + pair[1]
}
var a = [1, 2, 3]
a[1] = 10
var b = a
b[1] = 20
var i = 0
var sum = 0
while i < a.count {
    sum = sum + a[i]
    i = i + 1
}
var c: [Int] = [7, 8]
var d = [1, 2, 3]
var e = [4, 5, 6]
d = e
e[0] = 99
print(a.count * 1000 + sum * 10 + b[1] + c[1] + firstPair() + d[0] + e[0])
""", 3369),
        "array_params": ("""func sum(_ a: [Int]) -> Int {
    var i = 0
    var total = 0
    while i < a.count {
        total = total + a[i]
        i = i + 1
    }
    return total
}
func bumped(_ a: [Int]) -> Int {
    var b = a
    b[0] = 99
    return b[0]
}
func doubled(_ n: Int) -> [Int] {
    return [n, n * 2, n * 3]
}
func addFirst(_ a: [Int], _ b: Int) -> Int {
    return a[0] + b
}
func zip(_ a: [Int], _ b: [Int]) -> Int {
    var i = 0
    var total = 0
    while i < a.count {
        total = total + a[i] * b[i]
        i = i + 1
    }
    return total
}
func identity(_ a: [Int]) -> [Int] {
    return a
}
var a = [1, 2, 3]
print(sum(a))
print(sum([4, 5, 6, 7]))
print(bumped(a))
print(a[0])
var r = doubled(4)
print(r.count)
print(r[0] + r[2])
print(addFirst(doubled(2), 10))
print(zip(a, [4, 5, 6]))
print(zip([7, 8], [9, 10]))
var q = identity([9, 8])
print(q.count + q[1])
""", """6
22
99
1
3
16
12
32
143
10
"""),
        "ranges": ("""func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [1, 2, 3, 4, 5]
var r = 1..<4
var s = 0
for i in r {
    s = s + a[i]
}
print(s)
var b = a[1..<4]
print(b.count)
var bs = 0
for x in b {
    bs = bs + x
}
print(bs)
var c = a[2...4]
print(c.count)
var cs = 0
for x in c {
    cs = cs + x
}
print(cs)
print(total(a))
var lo = 1
var hi = 4
var d = a[lo..<hi]
print(d.count)
var t = 0
for i in 1...3 {
    t = t + i
}
print(t)
""", """9
3
9
3
12
15
3
6
"""),
        "ranges_rtl": ("""func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [1, 2, 3, 4, 5]
var s = 0
for i in 0..<a.count {
    s = s + a[i]
}
var b = a[1..<4]
var bs = 0
for x in b {
    bs = bs + x
}
print(s * 1000 + bs * 10 + b.count + total(a))
""", 15108),
        "protocol_defaults": ("""protocol P {
    func base() -> Int
    func add(_ x: Int) -> Int
    func twice() -> Int
}
extension P {
    func add(_ x: Int) -> Int {
        return self.base() + x
    }
    func twice() -> Int {
        return self.add(0) * 2
    }
}
struct S: P {
    var v: Int
    func base() -> Int { return self.v }
}
enum E: P {
    case low
    case high
    func base() -> Int {
        switch self {
        case .low: return 1
        case .high: return 10
        }
    }
}
class C: P {
    var v: Int
    init(_ v: Int) { self.v = v }
    func base() -> Int { return self.v + 100 }
}
let s = S(v: 5)
print(s.add(3))
print(s.twice())
let e: P = E.high
print(e.add(4))
print(e.twice())
let c: P = C(7)
print(c.add(1))
print(c.twice())
print(E.high.twice())
print(C(9).twice())
""", """8
10
14
20
108
214
20
218
"""),
        "protocol_default_after": ("""protocol P {
    func base() -> Int
    func twice() -> Int
}
struct S: P {
    var v: Int
    func base() -> Int { return self.v }
}
extension P {
    func twice() -> Int { return self.base() * 2 }
}
let s: P = S(v: 6)
print(s.twice())
""", 12),
        "protocol_default_property": ("""protocol P {
    var v: Int { get }
    func bump() -> Int
}
extension P {
    func bump() -> Int { return self.v + 1 }
}
struct S: P {
    var v: Int
}
class C: P {
    var v: Int
    init(_ v: Int) { self.v = v }
}
let s: P = S(v: 4)
print(s.bump())
let c: P = C(9)
print(c.bump())
""", """5
10
"""),
        "protocol_defaults_rtl": ("""protocol P {
    func area() -> Int
    func describe() -> Int
}
extension P {
    func describe() -> Int {
        return self.area() * 10
    }
}
struct S: P {
    var v: Int
    func area() -> Int { return self.v }
}
enum E: P {
    case low
    case high
    func area() -> Int {
        switch self {
        case .low: return 2
        case .high: return 3
        }
    }
}
class C: P {
    var v: Int
    init(_ v: Int) { self.v = v }
    func area() -> Int { return self.v * 2 }
}
let s: P = S(v: 4)
let e: P = E.high
let c: P = C(5)
print(s.describe() * 1000 + e.describe() * 100 + c.describe())
""", 43100),
        "array_params_rtl": ("""func sum(_ a: [Int]) -> Int {
    var i = 0
    var total = 0
    while i < a.count {
        total = total + a[i]
        i = i + 1
    }
    return total
}
func bumped(_ a: [Int]) -> Int {
    var b = a
    b[0] = 99
    return b[0]
}
func doubled(_ n: Int) -> [Int] {
    return [n, n * 2, n * 3]
}
func identity(_ a: [Int]) -> [Int] {
    return a
}
var a = [1, 2, 3]
var r = doubled(4)
var q = identity([9, 8])
print(sum(a) * 1000 + sum(r) * 10 + r.count + bumped(a) - a[0] + q.count + q[1])
""", 6351),
        "inout_arrays": ("""func bump(_ a: inout [Int]) {
    var i = 0
    while i < a.count {
        a[i] = a[i] * 2
        i = i + 1
    }
}
func addOne(_ a: inout [Int]) {
    bump(&a)
    for i in 0..<a.count {
        a[i] = a[i] + 1
    }
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
func peek(_ a: inout [Int]) -> Int {
    var b = a
    b[0] = 1000
    return b[0] - a[0]
}
var a = [1, 2, 3]
var b = [10, 20]
addOne(&a)
addOne(&b)
print(a[0] * 100 + a[1] * 10 + a[2])
print(b[0] * 100 + b[1] * 10 + b.count)
print(total(a) + total(b))
print(peek(&a))
print(a[0])
var sliceSum = 0
for x in a[1..<3] {
    sliceSum = sliceSum + x
}
print(sliceSum)
""", """357
2512
77
997
3
12
"""),
        "inout_arrays_rtl": ("""func bump(_ a: inout [Int]) {
    var i = 0
    while i < a.count {
        a[i] = a[i] + i * 10
        i = i + 1
    }
}
func twice(_ a: inout [Int]) {
    bump(&a)
    bump(&a)
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [1, 2, 3]
twice(&a)
var b = [5, 6]
bump(&b)
print(total(a) * 100 + total(b))
""", 6621),
        "inout_replace": ("""func reset(_ a: inout [Int]) {
    a = [7, 8, 9]
}
func shrink(_ a: inout [Int]) {
    a = [1]
}
func grow(_ a: inout [Int], _ n: Int) {
    a = [n, n + 1, n + 2, n + 3]
}
func copyFrom(_ dst: inout [Int], _ src: [Int]) {
    dst = src
}
func fill(_ a: inout [Int], _ n: Int) -> Int {
    a = [n, n * 2, n * 3]
    return a.count * 100 + a[2]
}
func outer(_ a: inout [Int]) {
    grow(&a, 4)
    shrink(&a)
}
func maybe(_ a: inout [Int], _ n: Int) -> Int {
    if n < 0 {
        a = [1, 2]
        return 1
    }
    a = [3, 4, 5]
    return 2
}
struct Pair {
    var a: Int
    var b: Int
}
func pair(_ a: inout [Int], _ n: Int) -> Pair {
    a = [n, n + 1]
    return Pair(a: a.count, b: n * 10)
}
func two(_ x: inout [Int], _ y: inout [Int]) {
    x = [1, 2, 3, 4]
    y = [9]
}
var a = [1, 2, 3]
reset(&a)
print(a.count)
print(a[0] * 100 + a[1] * 10 + a[2])
shrink(&a)
print(a.count)
print(a[0])
grow(&a, 5)
print(a.count)
print(a[3])
copyFrom(&a, [9, 9])
print(a.count)
print(a[0] + a[1])
print(fill(&a, 2))
print(a.count)
print(a[1])
outer(&a)
print(a.count)
print(a[0])
print(maybe(&a, -1))
print(a.count * 10 + a[1])
print(maybe(&a, 0))
print(a.count * 10 + a[2])
var p = pair(&a, 6)
print(p.a * 10 + p.b)
print(a.count)
var x = [0, 0]
var y = [0]
two(&x, &y)
print(x.count * 100 + y.count * 10 + x[3])
""", """3
789
1
1
4
8
2
18
306
3
4
1
1
1
22
2
35
80
2
414
"""),
        "inout_replace_rtl": ("""struct Pair {
    var a: Int
    var b: Int
}
func reset(_ a: inout [Int]) {
    a = [7, 8, 9]
}
func grow(_ a: inout [Int], _ n: Int) {
    a = [n, n + 1, n + 2, n + 3]
}
func split(_ a: inout [Int], _ n: Int) -> Pair {
    a = [n, n + 1]
    return Pair(a: a.count, b: n)
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [1, 2, 3]
reset(&a)
var t = total(a) * 10 + a.count
grow(&a, 5)
var p = split(&a, 2)
print(t * 10000 + total(a) * 100 + a.count * 10 + p.a * 2 + p.b)
""", 2430526),
        "inout_recursive": ("""func fill(_ a: inout [Int], _ i: Int, _ n: Int) {
    if i >= n {
        return
    }
    a[i] = i * 10
    fill(&a, i + 1, n)
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [0, 0, 0, 0, 0]
fill(&a, 0, 5)
print(total(a) + a.count)
""", 105),
        "array_methods": ("""var a = [1, 2, 3]
print(a.isEmpty)
print(a.first ?? -1)
print(a.last ?? -1)
print(a.contains(2))
print(a.contains(9))
a.append(4)
a.append(5)
print(a.count)
print(a[4])
a.insert(9, at: 0)
print(a[0] * 1000 + a.count)
print(a.removeLast() * 10 + a.count)
print(a.remove(at: 1) * 10 + a.count)
print(a.first ?? -1)
print(a.last ?? -1)
a.removeAll()
print(a.count)
print(a.isEmpty)
var e = [5]
e.removeLast()
print(e.count)
print(e.isEmpty)
print(e.first ?? 7)
print(e.last ?? 8)
""", """false
1
3
true
false
5
5
9006
55
14
9
4
0
true
0
true
7
8
"""),
        "array_methods_inout": ("""func build(_ a: inout [Int], _ n: Int) {
    a.removeAll()
    var i = 0
    while i < n {
        a.append(i * i)
        i = i + 1
    }
}
func local(_ a: [Int]) -> Int {
    var b = a
    b.append(99)
    return b.count * 10 + (b.last ?? 0)
}
func sum(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [7, 7, 7, 7]
build(&a, 5)
print(a.count * 1000 + sum(a))
print(a.last ?? -1)
print(a.first ?? -1)
print(a.contains(9))
var x = [1, 2]
print(local(x))
print(x.count)
var q = [4, 5, 6]
q.insert(0, at: q.count)
print(q.count * 100 + (q.last ?? 0))
var j = 0
var found = 0
while j < 3 {
    if q.contains(j * 2) {
        found = found * 10 + 1
    } else {
        found = found * 10 + 2
    }
    j = j + 1
}
print(found)
""", """5030
16
0
true
129
2
400
121
"""),
        "array_methods_rtl": ("""func squares(_ a: inout [Int], _ n: Int) {
    a.removeAll()
    var i = 0
    while i < n {
        a.append(i * 2)
        i = i + 1
    }
}
func total(_ a: [Int]) -> Int {
    var s = 0
    for x in a {
        s = s + x
    }
    return s
}
var a = [9, 9, 9, 9, 9, 9]
squares(&a, 6)
var t = total(a) * 10 + a.count
var gone = a.remove(at: 1) + a.removeLast()
a.insert(7, at: 1)
a.insert(8, at: 0)
var bonus = 0
if a.contains(7) {
    bonus = 1
}
print(t * 1000 + total(a) + a.count * 10 + gone + (a.first ?? 0) + bonus)
""", 306114),
        "strings": ("""let a = "hello"
print(a.count)
print(a.isEmpty)
let b = ""
print(b.count)
print(b.isEmpty)
let c = "hello, " + "world"
print(c.count)
print(c == "hello, world")
print(c != "hello")
print(c < "hello, xyz")
print(c <= "hello, world")
print(c > "abc")
print(c >= "hello, world")
print(a.hasPrefix("he"))
print(a.hasPrefix("lo"))
print(a.hasSuffix("lo"))
print(a.hasSuffix("he"))
var d = a
d = d + "!"
print(d.count)
print(d == "hello!")
var e = "abc"
e = "x"
print(e.count)
print(e == "x")
""", """5
false
0
true
12
true
true
true
true
true
true
true
false
true
false
6
true
1
true
"""),
        "strings_ops": (r"""func score() -> Int {
    let x = "abc"
    let y = "abd"
    var s = 0
    if x < y { s = s + 1 }
    if y > x { s = s + 10 }
    if x != y { s = s + 100 }
    if x == x { s = s + 1000 }
    if x.hasPrefix("ab") { s = s + 10000 }
    if y.hasSuffix("bd") { s = s + 100000 }
    return s
}
print(score())
let esc = "a\tb\nc\\d\"e"
print(esc.count)
print(esc == "a\tb\nc\\d\"e")
print("".isEmpty)
print("x".isEmpty)
print("" == "")
print("a" < "aa")
print("aa" > "a")
print("ab" < "b")
print("b" < "ab")
print("".hasPrefix(""))
print("abc".hasSuffix(""))
var v = "start"
v = v + "-middle"
v = "end"
print(v.count)
print(v == "end")
print(v >= "end")
print(v <= "end")
print("a" < "")
""", """111111
9
true
true
false
true
true
true
true
false
true
true
3
true
true
true
false
"""),
        "strings_rtl": ("""func score() -> Int {
    var s = 0
    let a = "cfabric"
    let b = "swift"
    if a != b {
        s = s + 1
    }
    if a.hasPrefix("cf") {
        s = s + 10
    }
    if b.hasSuffix("ft") {
        s = s + 100
    }
    let c = a + "-" + b
    if c == "cfabric-swift" {
        s = s + 1000
    }
    s = s + c.count * 10000
    return s
}
var t = score()
var u = "abc" < "abd"
if u {
    t = t + 100000
}
print(t)
""", 231111),
        "strings_interpolation": (r"""let n = 42
print("n=\(n)")
print("neg=\(0 - 7)")
print("zero=\(0)")
print("nested=\(n + 1) and \("abc")")
print("empty=\(String(0))")
func double(_ x: Int) -> Int { return x * 2 }
print("call=\(double(21))")
var s = "pre"
s = "\(s)-post"
print(s)
print("\(String(12345))".count)
print("\(12345)".hasPrefix("123"))
print("a\("b\(n)")c")
print("\(999999999999)")
if "v=\(n)" == "v=42" { print("eq") }
print(String(-98765))
print("x" + String(7) + "y")
print("\(n)\(n)\(n)")
""", """n=42
neg=-7
zero=0
nested=43 and abc
empty=0
call=42
pre-post
5
true
ab42c
999999999999
eq
-98765
x7y
424242
"""),
        "strings_functions": ("""func greet(_ name: String) -> String {
    return "hello, " + name
}
func length(_ s: String) -> Int {
    return s.count
}
func pick(_ s: String, _ n: Int) -> String {
    if n > 0 {
        return s + "!"
    }
    return s
}
func twice(_ s: String) -> String {
    return s + s
}
func id(_ s: String) -> String {
    return s
}
print(greet("world"))
print(length(greet("cfabric")))
print(pick("hi", 1))
print(pick("hi", 0))
print(twice("ab"))
var s = greet("x")
print(s)
s = greet("longer")
print(s.count)
print(s == "hello, longer")
var a = "a"
print(twice(twice(a)))
var one = "one"
var kept = id(one)
one = "two"
print(kept)
print(one)
print(id(greet("q")))
if greet("a") == "hello, a" {
    print("yes")
} else {
    print("no")
}
""", """hello, world
14
hi!
hi
abab
hello, x
13
true
aaaa
one
two
hello, q
yes
"""),
        "optional_values": ("""func show(_ s: String?) -> String {
    if let v = s {
        return "some:" + v
    }
    return "nil"
}
func pick(_ s: String?, _ fallback: String) -> String {
    return s ?? fallback
}
func makeOpt(_ n: Int) -> String? {
    if n < 0 { return nil }
    return "n" + String(n)
}
struct S {
    var name: String?
    var nums: [Int]?
}
class C {
    var name: String?
    var nums: [Int]?
    init(_ n: String?, _ a: [Int]?) { self.name = n; self.nums = a }
}
protocol P {
    var tag: String? { get set }
    var data: [Int]? { get }
}
struct SP: P {
    var tag: String?
    var data: [Int]?
}
class CP: P {
    var tag: String?
    var data: [Int]?
    init(_ t: String?, _ d: [Int]?) { self.tag = t; self.data = d }
}
var a: String? = "hello"
var b: String? = nil
print(a)
print(b)
print(show(a))
print(show(b))
print(pick(nil, "fallback"))
print(pick("given", "fallback"))
print(makeOpt(5))
print(makeOpt(-1))
print(a == "hello")
print(a == "no")
print(a != nil)
print(a == b)
var copy = a
a = "changed"
print(copy)
print(a)
var arr: [Int]? = [1, 2, 3]
var arrNil: [Int]? = nil
print(arr)
print(arrNil)
print(arr ?? [9])
print(arrNil ?? [4, 5])
if let vals = arr {
    print(vals.count * 10 + vals[1])
}
if let vals = arrNil {
    print(vals.count)
} else {
    print("no arr")
}
var arrCopy = arr
arr = [7]
print(arrCopy)
print(arr)
print(arr == [7])
print(arr == arrCopy)
var s = S(name: "sname", nums: [8, 9])
print(s.name)
print(s.nums)
s.name = nil
s.nums = [1]
print(s.name)
print(s.nums)
let c = C("cname", nil)
print(c.name)
print(c.nums)
c.name = "next"
c.nums = [5, 6]
print(c.name)
print(c.nums)
var p: P = SP(tag: "stag", data: [2, 3])
print(p.tag)
print(p.data)
p.tag = nil
print(p.tag)
let cp: P = CP(nil, [4])
print(cp.tag)
print(cp.data)
struct Box<T> {
    var value: T
}
let b1 = Box<String?>(value: "box")
print(b1.value)
var raw: String? = nil
raw = "made"
print(raw)
let out = makeOpt(8)!
print(out)
""", """Optional("hello")
nil
some:hello
nil
fallback
given
Optional("n5")
nil
true
false
true
false
Optional("hello")
Optional("changed")
Optional([1, 2, 3])
nil
[1, 2, 3]
[4, 5]
32
no arr
Optional([1, 2, 3])
Optional([7])
true
false
Optional("sname")
Optional([8, 9])
nil
Optional([1])
Optional("cname")
nil
Optional("next")
Optional([5, 6])
Optional("stag")
Optional([2, 3])
nil
nil
Optional([4])
Optional("box")
Optional("made")
n8
"""),
        "optional_methods_fields": ("""struct S {
    var name: String?
    var nums: [Int]?
    mutating func set(_ n: String?, _ a: [Int]?) -> String? {
        self.name = n
        self.nums = a
        return self.name
    }
    func value() -> String {
        if let n = self.name { return n }
        return "none"
    }
}
class C {
    var s: S
    init(_ s: S) { self.s = s }
    func rename(_ n: String?) -> String? {
        self.s.name = n
        return self.s.name
    }
}
enum E {
    case none
    case text(String?)
    case list([Int]?)
    func describe() -> String {
        switch self {
        case .none: return "none"
        case .text(let s):
            if let v = s { return "t:" + v }
            return "t:nil"
        case .list(let a):
            if let v = a { return "l:" + String(v.count) }
            return "l:nil"
        }
    }
}
func id<T>(_ x: T) -> T { return x }
func optArray(_ a: [Int]?) -> Int {
    if let v = a { return v.count * 10 + v[0] }
    return -1
}
var s = S(name: "abc", nums: [1, 2])
var t = s
s.name = "xyz"
s.nums = nil
print(s.name ?? "nil")
print(t.name ?? "nil")
print(t.nums ?? [9])
print(s.value())
var r = s.set(nil, [3, 4])
print(r ?? "was nil")
print(s.name ?? "nil")
print(s.nums ?? [0])
let c = C(S(name: "base", nums: nil))
print(c.rename("new") ?? "nil")
print(c.rename(nil) ?? "nil")
print(c.s.value())
let e1 = E.text("hello")
let e2: E = .text(nil)
let e3 = E.list([1, 2, 3])
let e4: E = .list(nil)
print(e1.describe())
print(e2.describe())
print(e3.describe())
print(e4.describe())
let so: String? = "str"
print(id(so) ?? "x")
var oa: [Int]? = [4, 5]
print(optArray(oa))
print(optArray(nil))
let io = id(oa)
print(io ?? [9])
struct Wrap {
    var value: String?
}
let w = Wrap(value: "w")
print(w.value ?? "nil")
var wv = w.value
wv = nil
print(w.value ?? "nil")
print(wv ?? "nil")
let ss: S? = S(name: "deep", nums: [7])
if let x = ss {
    print(x.value())
    print(x.nums ?? [0])
}
""", """xyz
abc
[1, 2]
xyz
was nil
nil
[3, 4]
new
nil
none
t:hello
t:nil
l:3
l:nil
str
24
-1
[4, 5]
w
w
nil
deep
[7]
"""),
        "nested_optionals": ("""func show(_ s: String??) -> String {
    if let x = s {
        if let v = x { return "some:" + v }
        return "some:nil"
    }
    return "nil"
}
func pick(_ s: String??, _ fb: String) -> String? {
    return s ?? fb
}
func make(_ n: Int) -> String?? {
    if n < 0 { return nil }
    if n == 0 { return .some(nil) }
    return "n" + String(n)
}
func makeA(_ n: Int) -> [Int]?? {
    if n < 0 { return nil }
    if n == 0 { return .some(nil) }
    return [n, n + 1]
}
let a: String?? = "x"
let b: String?? = nil
let d: String?? = .some(nil)
let e: String?? = .some("y")
print(a)
print(b)
print(d)
print(e)
print(show(a))
print(show(d))
print(show(b))
print(pick(a, "fb") ?? "nil")
print(pick(d, "fb") ?? "nil")
print(pick(b, "fb") ?? "nil")
print(a == "x")
print(a == e)
print(a == d)
print(d == .some(nil))
print(b == nil)
var c = a
c = .some("z")
print(a)
print(c)
print(a != c)
let m1 = make(5)
let m0 = make(0)
let mn = make(-1)
print(m1)
print(m0)
print(mn)
let arr: [Int]?? = [1, 2]
let arrNil: [Int]?? = nil
let arrSomeNil: [Int]?? = .some(nil)
print(arr)
print(arrNil)
print(arrSomeNil)
print(arr == [1, 2])
print(arr == arrNil)
print(arrSomeNil == .some(nil))
if let x = arr {
    if let y = x { print(y.count * 10 + y[1]) } else { print("inner nil") }
}
if let x = arrSomeNil {
    if let y = x { print(y.count) } else { print("inner nil") }
}
var rr = makeA(3)
if let x = rr {
    if let y = x { print(y[0] + y[1]) }
}
print(rr ?? [9])
""", """Optional(Optional("x"))
nil
Optional(nil)
Optional(Optional("y"))
some:x
some:nil
nil
x
nil
fb
true
false
false
true
true
Optional(Optional("x"))
Optional(Optional("z"))
true
Optional(Optional("n5"))
Optional(nil)
nil
Optional(Optional([1, 2]))
nil
Optional(nil)
true
false
true
22
inner nil
7
Optional([3, 4])
"""),
        "optional_lvalues": ("""struct S {
    var name: String?
    var nums: [Int]?
    var plain: String
    var plainNums: [Int]
    var deep: String??
    var deepArr: [Int]??
    mutating func tag(_ suffix: String, _ add: Int) -> String {
        self.name! += suffix
        self.nums!.append(add)
        self.plain += "!"
        self.plainNums[0] = self.plainNums[0] + 1
        self.deep!! += "?"
        self.deepArr!!.insert(add, at: 1)
        return self.name ?? "nil"
    }
    func score() -> Int {
        if let n = self.nums {
            if let d = self.deepArr {
                if let a = d {
                    return n.count * 100 + a[0] * 10 + a[1]
                }
            }
        }
        return 0
    }
}
class C {
    var s: S
    var label: String?
    init(_ s: S) { self.s = s; self.label = "c" }
    func bump(_ n: Int) -> String {
        var i = 0
        while i < n {
            self.s.nums!.append(i)
            self.label! += "!"
            i = i + 1
        }
        self.s.nums![1] = self.s.nums![1] + 10
        return self.label ?? "nil"
    }
}
var s = S(name: "a", nums: [1, 2], plain: "p", plainNums: [4, 5],
          deep: "d", deepArr: [7, 8])
var t = s
let tag = s.tag("b", 3)
print(tag)
print(s.score())
print(t.name ?? "nil")
print(t.name ?? "nil")
print(t.nums ?? [0])
print(s.plain)
print(t.plain)
print(s.plainNums)
print(t.plainNums)
print(s.deep)
print(t.deep)
print(s.deepArr)
print(t.deepArr)
s.name! = "whole"
print(s.name ?? "nil")
s.nums!.removeLast()
print(s.nums ?? [0])
print(s.nums!.remove(at: 0))
print(s.nums ?? [0])
let c = C(s)
let c2 = c
print(c.bump(2))
print(c2.label ?? "nil")
print(c2.s.nums ?? [0])
print(c.s.nums ?? [0])
var oname: String? = "local"
oname! += "!"
print(oname ?? "nil")
var onums: [Int]? = [1, 2]
onums!.append(5)
onums![0] = 9
print(onums ?? [0])
var deepOpt: String?? = .some(nil)
deepOpt! = "made"
print(deepOpt)
var deepArr: [Int]?? = .some([1])
deepArr!![0] = 6
deepArr!!.removeAll()
print(deepArr)
struct Box<T> { var value: T }
var box = Box<String??>(value: "bx")
box.value! = .some("by")
box.value!! += "!"
print(box.value)
var boxA = Box<[Int]??>(value: [1, 2])
boxA.value!!.append(3)
boxA.value!![0] = 9
print(boxA.value)
""", """ab
373
a
a
[1, 2]
p!
p
[5, 5]
[4, 5]
Optional(Optional("d?"))
Optional(Optional("d"))
Optional(Optional([7, 3, 8]))
Optional(Optional([7, 8]))
whole
[1, 2]
1
[2]
c!!
c!!
[2, 10, 1]
[2, 10, 1]
local!
[9, 2, 5]
Optional(Optional("made"))
Optional(Optional([]))
Optional(Optional("by!"))
Optional(Optional([9, 2, 3]))
"""),
        "generic_initializers": ("""protocol Scorable {
    func score() -> Int
}
struct A: Scorable {
    var v: Int
    func score() -> Int { return self.v }
}
struct B: Scorable {
    var v: Int
    func score() -> Int { return self.v * 2 + 1 }
}
class Wrap {
    var value: Int
    init<T: Scorable>(_ x: T) {
        self.value = x.score()
    }
}
class Box<T> {
    var item: T
    var tag: Int
    init<U: Scorable>(_ t: T, _ u: U) {
        self.item = t
        self.tag = u.score()
    }
}
class Pair<T> {
    var a: T
    var b: T
    init<U>(_ x: T, _ y: U) where U == T {
        self.a = x
        self.b = y
    }
}
let wa = Wrap(A(v: 5))
let wb = Wrap(B(v: 4))
print(wa.value)
print(wb.value)
let b1 = Box<String>("hello", A(v: 7))
print(b1.item)
print(b1.tag)
let b2: Box<Int> = Box<Int>(42, B(v: 3))
print(b2.item + b2.tag)
let b3 = Box("implicit", B(v: 6))
print(b3.item)
print(b3.tag)
let p1 = Pair(1, 2)
print(p1.a + p1.b)
let p2 = Pair("x", "y")
print(p2.a + p2.b)
""", """5
9
hello
7
49
implicit
13
3
xy
"""),
        "generic_initializer_fields": ("""protocol Named {
    var name: String { get }
    func weight() -> Int
}
struct Dog: Named {
    var name: String
    var size: Int
    func weight() -> Int { return self.size }
}
struct Cat: Named {
    var name: String
    var size: Int
    func weight() -> Int { return self.size * 2 }
}
class Registry {
    var summary: String
    var total: Int
    var tags: [Int]
    var maybe: String?
    init<T: Named>(_ x: T, _ base: Int) {
        self.summary = x.name + ":" + String(x.weight() + base)
        self.total = x.weight() + base
        self.tags = [base, x.weight()]
        self.maybe = x.name
    }
    func describe() -> String {
        return self.summary + "/" + String(self.total) + "/" + String(self.tags[0] + self.tags[1]) + "/" + (self.maybe ?? "nil")
    }
}
class Holder<T> {
    var value: T
    var count: Int
    init<U: Named>(_ v: T, _ item: U, _ n: Int) where U: Named {
        self.value = v
        self.count = item.weight() * n + item.name.count
    }
}
var r1 = Registry(Dog(name: "d", size: 4), 3)
print(r1.describe())
var r2 = Registry(Cat(name: "c", size: 5), 2)
print(r2.describe())
let h1 = Holder<String>("tag", Dog(name: "dd", size: 6), 2)
print(h1.value)
print(h1.count)
let h2 = Holder([1, 2], Cat(name: "cc", size: 2), 3)
print(h2.count)
let h3: Holder<Int?> = Holder<Int?>(nil, Dog(name: "x", size: 1), 4)
print(h3.value ?? 9)
print(h3.count)
""", """d:7/7/7/d
c:12/12/12/c
tag
14
14
9
5
"""),
        "generic_protocols": ("""protocol Echo {
    func echo<T>(_ x: T) -> T
    func label<T>(_ x: T, _ n: Int) -> String
}
struct S: Echo {
    var base: Int
    func echo<T>(_ x: T) -> T { return x }
    func label<T>(_ x: T, _ n: Int) -> String { return "S" + String(n + self.base) }
}
class C: Echo {
    var base: Int
    init(_ b: Int) { self.base = b }
    func echo<T>(_ x: T) -> T { return x }
    func label<T>(_ x: T, _ n: Int) -> String { return "C" + String(n * self.base) }
}
enum E: Echo {
    case small
    case big
    func echo<T>(_ x: T) -> T { return x }
    func label<T>(_ x: T, _ n: Int) -> String {
        switch self {
        case .small: return "e" + String(n)
        case .big: return "E" + String(n)
        }
    }
}
protocol Named {
    func name() -> String
}
struct Dog: Named {
    var n: String
    func name() -> String { return self.n }
}
struct Cat: Named {
    var n: String
    func name() -> String { return self.n + "!" }
}
protocol Joiner {
    func describe<T: Named>(_ x: T, _ k: Int) -> String
    func join<T>(_ a: T, _ b: T) -> String where T: Named
}
struct J: Joiner {
    func describe<T: Named>(_ x: T, _ k: Int) -> String {
        return x.name() + String(k)
    }
    func join<T: Named>(_ a: T, _ b: T) -> String {
        return a.name() + b.name()
    }
}
protocol Defaulted {
    func ident<T>(_ x: T) -> T
    func base() -> Int
}
extension Defaulted {
    func ident<T>(_ x: T) -> T {
        let n = self.base()
        return x
    }
}
struct D1: Defaulted {
    func base() -> Int { return 3 }
}
class D2: Defaulted {
    var b: Int
    init(_ b: Int) { self.b = b }
    func base() -> Int { return self.b }
}
var s = S(base: 4)
let c = C(3)
var e = E.big
var ep: Echo = s
print(ep.echo(7))
print(ep.echo("abc"))
print(ep.label(true, 2))
ep = c
print(ep.echo(9))
print(ep.label("z", 4))
ep = e
print(ep.label(false, 5))
let j = J()
let jp: Joiner = j
let d = Dog(n: "d")
let cat = Cat(n: "c")
print(jp.describe(d, 2))
print(jp.describe(cat, 5))
print(jp.join(d, d))
print(jp.join(cat, cat))
let d1 = D1()
let dp: Defaulted = d1
let d2 = D2(6)
let dp2: Defaulted = d2
print(dp.ident(11))
print(dp.ident("made"))
print(dp2.ident(true))
print(d1.ident(42))
print(d2.ident("x"))
""", """7
abc
S6
9
C12
E5
d2
c!5
dd
c!c!
11
made
true
42
x
"""),
        "generic_protocol_defaults": ("""protocol Valuable {
    func value() -> Int
}
struct V1: Valuable {
    var v: Int
    func value() -> Int { return self.v }
}
struct V2: Valuable {
    var v: Int
    func value() -> Int { return self.v * 2 }
}
protocol Accumulator {
    mutating func add<T: Valuable>(_ x: T) -> Int
}
struct Acc: Accumulator {
    var total: Int
    mutating func add<T: Valuable>(_ x: T) -> Int {
        self.total = self.total + x.value()
        return self.total
    }
}
protocol DefaultEq {
    func pick<A, B>(_ a: A, _ b: B) -> A where B == A
    func mark(_ n: Int) -> Int
}
extension DefaultEq {
    func pick<A, B>(_ a: A, _ b: B) -> A where B == A {
        let k = self.mark(3)
        return a
    }
}
struct M: DefaultEq {
    func mark(_ n: Int) -> Int { return n + 1 }
}
var acc = Acc(total: 10)
var ap: Accumulator = acc
print(ap.add(V1(v: 4)))
print(ap.add(V2(v: 5)))
let m = M()
let mp: DefaultEq = m
print(mp.pick(8, 9))
print(mp.pick("aa", "bb"))
print(m.pick(12, 13))
""", """14
24
8
aa
12
"""),
        "generic_completeness": ("""protocol Container {
    associatedtype Item
    func get() -> Item
}
protocol Named {
    associatedtype Value
    var val: Value { get }
    func read() -> Value
}
struct IntBox: Container {
    var v: Int
    func get() -> Int { return self.v }
}
struct TextBox: Container {
    var s: String
    func get() -> String { return self.s }
}
struct Inferred: Named {
    var val: Int
    func read() -> Int { return self.val }
}
struct PropInferred: Named {
    var val: String
    func read() -> String { return self.val }
}
func readInt<C: Container>(_ c: C) -> Int where C.Item == Int {
    return c.get()
}
func readItem<C: Container>(_ c: C) -> C.Item where C.Item == Int {
    return c.get()
}
func sameAsInt<T>(_ a: T, _ b: T) -> T where T == Int {
    return a + b
}
func showNamed<N: Named>(_ n: N) -> N.Value {
    return n.read()
}
struct Pair<T: Container> where T.Item == Int {
    var c: T
    func value() -> Int { return self.c.get() }
}
struct Box<T> {
    var value: T
    func get() -> T { return self.value }
    func echo<U>(_ u: U) -> U { return u }
    func pick<U>(_ t: T, _ u: U) -> T { return t }
    mutating func setBoth<U>(_ t: T, _ u: U) -> U {
        self.value = t
        return u
    }
    func mapOuter<U>(_ u: U) -> T {
        return self.value
    }
}
class Cell<T> {
    var value: T
    init(_ v: T) { self.value = v }
    func echo<U>(_ u: U) -> U { return u }
    func mix<U>(_ t: T, _ u: U) -> T { return t }
}
enum Maybe<T> {
    case none
    case some(T)
    func echo<U>(_ u: U) -> U { return u }
    func pick<U>(_ t: T, _ u: U) -> U {
        switch self {
        case .none: return u
        case .some(let v): return u
        }
    }
}
struct GenBox<T>: Container {
    var v: T
    func get() -> T { return self.v }
}
struct ConstrainedBox<T: Container> {
    var c: T
    func id<U>(_ u: U) -> U { return u }
    func item() -> T.Item { return self.c.get() }
}
print(readInt(IntBox(v: 7)))
print(readItem(IntBox(v: 8)))
print(sameAsInt(4, 5))
print(showNamed(Inferred(val: 9)))
print(showNamed(PropInferred(val: "prop")))
print(Pair(c: IntBox(v: 10)).value())
var b = Box(value: 3)
print(b.get())
print(b.echo("hello"))
print(b.echo(12))
print(b.pick(4, "ignored"))
print(b.setBoth(6, true))
print(b.value)
print(b.mapOuter("x"))
let c = Cell("cell")
print(c.echo(5))
print(c.mix("m", 6))
var m = Maybe<Int>.some(2)
print(m.echo("e"))
print(m.pick(1, "u"))
let z: Maybe<Int> = .none
print(z.pick(1, "v"))
func showContainer<C: Container>(_ c: C) -> C.Item { return c.get() }
let gb = GenBox(v: "inferred")
print(showContainer(gb))
let gbi = GenBox(v: 21)
print(showContainer(gbi))
let cbox = ConstrainedBox(c: IntBox(v: 11))
print(cbox.id("cid"))
print(cbox.id(13))
print(cbox.item())
""", """7
8
9
9
prop
10
3
hello
12
4
true
6
6
5
m
e
u
v
inferred
21
cid
13
11
"""),
        "fields_structs_values": ("""struct Inner {
    var s: String
    var a: [Int]
}
struct Outer {
    var inner: Inner
    var title: String
}
enum Payload {
    case none
    case text(String)
    case pair([Int], Int)
    func score() -> Int {
        switch self {
        case .none: return 0
        case .text(let s): return s.count * 10
        case .pair(let a, let k): return a.count + a[0] + k
        }
    }
}
func make(_ n: Int) -> Outer {
    var arr = [n, n + 1]
    return Outer(inner: Inner(s: "v" + String(n), a: arr), title: "t" + String(n))
}
var src = "abc"
var arr = [1, 2]
var o = Outer(inner: Inner(s: src, a: arr), title: src)
src += "d"
arr[0] = 99
print(o.inner.s)
print(o.inner.a[0])
print(o.title)
o.inner.s = "changed"
o.title = src
print(o.inner.s)
print(o.title)
var copy = o
copy.inner.s = "copy"
print(o.inner.s)
print(copy.inner.s)
let a = make(1)
let b = make(2)
print(a.inner.s)
print(b.inner.s)
print(a.inner.a[1] * 10 + b.inner.a[0])
var items = [5, 6]
var loc = items
loc.append(7)
print(items.count * 10 + loc.count)
print(Payload.none.score())
print(Payload.text("hello").score())
let p = Payload.pair([3, 4], 2)
print(p.score())
let z = Outer(inner: Inner(s: "q", a: [7]), title: "z")
print(z.inner.s)
print(z.inner.a)
print(z.title)
print(Payload.text("hi"))
""", """abc
1
abc
changed
abcd
changed
copy
v1
v2
22
23
0
50
7
q
[7]
z
text("hi")
"""),
        "fields_classes_generics": ("""class Account {
    var name: String
    var scores: [Int]
    init(_ name: String, _ scores: [Int]) {
        self.name = name
        self.scores = scores
    }
    func summary() -> String {
        return self.name + ":" + String(self.scores.count)
    }
    func rename(_ n: String) -> String {
        self.name = n
        return self.name + n
    }
}
protocol Tagged {
    var title: String { get set }
    var data: [Int] { get }
}
struct StructTag: Tagged {
    var title: String
    var data: [Int]
}
class ClassTag: Tagged {
    var title: String
    var data: [Int]
    init(_ t: String, _ d: [Int]) { self.title = t; self.data = d }
}
struct Box<T> {
    var value: T
    func get() -> T { return self.value }
    mutating func set(_ v: T) -> T {
        self.value = v
        return self.value
    }
}
class Cell<T> {
    var value: T
    init(_ v: T) { self.value = v }
    func get() -> T { return self.value }
    func set(_ v: T) -> T { self.value = v; return self.value }
}
enum Maybe<T> {
    case none
    case some(T)
    func value(_ fallback: T) -> T {
        switch self {
        case .none: return fallback
        case .some(let v): return v
        }
    }
}
var a = Account("alice", [1, 2, 3])
var b = a
print(a.summary())
print(a.rename("bob"))
print(b.name)
a.name = "carol"
print(a.name)
print(b.name)
var arr = [4, 5]
a.scores = arr
arr[0] = 40
print(a.scores.count * 10 + a.scores[0])
var st: Tagged = StructTag(title: "st", data: [1, 2])
print(st.title)
print(st.data.count)
st.title = "next"
print(st.title)
let ct: Tagged = ClassTag("ct", [3, 4, 5])
print(ct.title)
print(ct.data[2])
var b1 = Box(value: "one")
print(b1.get())
print(b1.set("two"))
let b2 = Box(value: [8, 9])
print(b2.get().count)
let c1 = Cell("cell")
print(c1.get())
let c2 = Cell([6, 7])
print(c2.get()[1])
let m1 = Maybe<String>.some("maybe")
print(m1.value("no"))
let m2: Maybe<[Int]> = .none
print(m2.value([1, 2, 3]).count)
let c3 = Cell([1])
print(c3.set([2, 3]).count)
""", """alice:3
bobbob
bob
carol
carol
24
st
2
next
ct
5
one
two
2
cell
7
maybe
3
2
"""),
        "method_strings": ("""struct Formatter {
    var bias: Int
    func decorate(_ s: String) -> String {
        if self.bias > 0 { return "[" + s + "]" }
        return s
    }
    mutating func bumpAndTag(_ n: Int, _ tag: String) -> String {
        self.bias = self.bias + n
        return tag + ":" + String(self.bias)
    }
}
class Label {
    var x: Int
    init(_ x: Int, _ s: String) { self.x = x + s.count }
    func tag(_ s: String) -> String { return s + "#" + String(self.x) }
}
enum Mode {
    case off
    case on
    func wrap(_ s: String) -> String {
        switch self {
        case .off: return s
        case .on: return "(" + s + ")"
        }
    }
    mutating func flip(_ s: String) -> String {
        switch self {
        case .off: self = .on; return s + "1"
        case .on: self = .off; return s + "0"
        }
    }
}
protocol P {
    func wrap(_ s: String) -> String
    func twice(_ s: String) -> String
}
extension P {
    func twice(_ s: String) -> String { return self.wrap(s) + self.wrap(s) }
}
struct S: P {
    func wrap(_ s: String) -> String { return "W" + s }
}
struct EmptyP: P {
    func wrap(_ s: String) -> String { return "E" + s }
}
var f = Formatter(bias: 2)
print(f.decorate("hi"))
print(f.bumpAndTag(3, "n"))
print(f.bias)
let l = Label(5, "ab")
print(l.tag("id"))
print(l.tag(l.tag("x")))
var m = Mode.on
print(m.wrap("z"))
print(m.flip("z"))
print(m.wrap("z"))
let p: P = S()
print(p.wrap("a"))
print(p.wrap(p.wrap("b")))
print(p.twice("c"))
print(S().twice("d"))
let pe: P = EmptyP()
print(pe.twice("e"))
""", """[hi]
n:5
5
id#7
x#7#7
(z)
z0
z
Wa
WWb
WcWc
WdWd
EeEe
"""),
        "method_arrays": ("""struct ArrayOps {
    var bias: Int
    func sum(_ a: [Int]) -> Int {
        var s = 0
        for x in a { s = s + x }
        return s + self.bias
    }
    func doubled(_ a: [Int]) -> [Int] {
        var b = a
        var i = 0
        while i < b.count {
            b[i] = b[i] * 2
            i = i + 1
        }
        return b
    }
    mutating func bump(_ a: [Int]) -> [Int] {
        self.bias = self.bias + a.count
        return a
    }
    mutating func scaled(_ a: [Int], _ k: Int) -> [Int] {
        var b = a
        var i = 0
        while i < b.count {
            b[i] = b[i] * k + self.bias
            i = i + 1
        }
        self.bias = self.bias + 1
        return b
    }
}
class Holder {
    var x: Int
    init(_ x: Int) { self.x = x }
    func firstPlus(_ a: [Int]) -> Int { return a[0] + self.x }
    func appendCopy(_ a: [Int], _ n: Int) -> [Int] {
        var b = a
        b.append(n + self.x)
        return b
    }
}
enum Mode {
    case off
    case on(Int)
    func pick(_ a: [Int]) -> [Int] {
        switch self {
        case .off: return a
        case .on(let k):
            var b = a
            b[0] = b[0] + k
            return b
        }
    }
    mutating func advance(_ a: [Int]) -> Int {
        switch self {
        case .off: self = .on(3); return a.count + a[0]
        case .on(let k): self = .off; return a.count + k
        }
    }
}
protocol P {
    func tag(_ a: [Int]) -> Int
    func twice(_ a: [Int]) -> Int
    mutating func step(_ a: [Int], _ s: String) -> String
}
extension P {
    func twice(_ a: [Int]) -> Int { return self.tag(a) + self.tag(a) }
}
struct SA: P {
    var base: Int
    func tag(_ a: [Int]) -> Int { return a[0] + self.base }
    mutating func step(_ a: [Int], _ s: String) -> String {
        self.base = self.base + a.count
        return s + String(self.base) + String(a[0])
    }
}
struct EmptyP: P {
    var n: Int
    func tag(_ a: [Int]) -> Int { return a.count + self.n }
    mutating func step(_ a: [Int], _ s: String) -> String {
        self.n = self.n + a[0]
        return s + String(self.n)
    }
}
class CA: P {
    var base: Int
    init(_ base: Int) { self.base = base }
    func tag(_ a: [Int]) -> Int { return a[1] + self.base }
    func step(_ a: [Int], _ s: String) -> String {
        self.base = self.base + 1
        return s + String(a[0]) + String(self.base)
    }
}
var ops = ArrayOps(bias: 5)
print(ops.sum([1, 2, 3]))
let d = ops.doubled([2, 4])
print(d.count * 100 + d[0] + d[1])
let b = ops.bump([7, 8])
print(b.count * 10 + b[1] + ops.bias)
let sc = ops.scaled([1, 2], 3)
print(sc[0] * 100 + sc[1] * 10 + ops.bias)
let h = Holder(10)
print(h.firstPlus([4, 5]))
let ac = h.appendCopy([1, 2], 3)
print(ac.count * 100 + ac[2])
var m = Mode.on(5)
let p1 = m.pick([1, 2])
print(p1[0] * 10 + p1[1])
print(m.advance([1, 2, 3]))
print(m.pick([9]).count)
let p: P = SA(base: 4)
print(p.twice([2, 3]))
print(p.tag([4, 5]))
let pe: P = EmptyP(n: 1)
print(pe.twice([1, 2, 3]))
let pc: P = CA(6)
print(pc.twice([1, 2]))
var sp: P = SA(base: 2)
print(sp.step([4, 5], "m"))
print(sp.step([6], "m"))
var ep: P = EmptyP(n: 2)
print(ep.step([7], "e"))
var cp: P = CA(9)
print(cp.step([8], "c"))
""", """11
212
35
1138
14
313
62
8
1
12
8
8
16
m44
m56
e9
c810
"""),
        "method_generics": ("""struct Tag<T> {
    var count: Int
    func echo(_ x: T) -> T { return x }
    mutating func keep(_ x: T) -> T {
        self.count = self.count + 1
        return x
    }
}
class Box<T> {
    var n: Int
    init(_ n: Int) { self.n = n }
    func echo(_ x: T) -> T { return x }
}
enum Maybe<T> {
    case none
    case just(Int)
    func pass(_ x: T) -> T {
        switch self {
        case .none: return x
        case .just(_): return x
        }
    }
}
protocol Container {
    associatedtype Item
    func get(_ x: Item) -> Item
}
struct TextBox: Container {
    typealias Item = String
    func get(_ x: String) -> String { return "[" + x + "]" }
}
struct IntList: Container {
    typealias Item = [Int]
    func get(_ a: [Int]) -> [Int] {
        var b = a
        b[0] = b[0] + 1
        return b
    }
}
func wrap<C: Container>(_ c: C, _ x: C.Item) -> C.Item { return c.get(x) }
var t = Tag<String>(count: 2)
print(t.echo("a"))
print(t.keep("b"))
print(t.count)
let b = Box<String>(4)
print(b.echo("c"))
let m = Maybe<[Int]>.none
let ma = m.pass([3, 4])
print(ma.count)
let mi = Maybe<String>.just(1)
print(mi.pass("z"))
let tx = TextBox()
print(wrap(tx, "k"))
print(tx.get("q"))
let il = IntList()
let r = wrap(il, [5, 6])
print(r.count * 10 + r[0])
let r2 = il.get([8, 9])
print(r2[0] * 10 + r2[1])
""", """a
b
3
c
2
z
[k]
[q]
26
99
"""),
        "strings_print": (r"""let a = "hello"
print("Hello, CFabric")
print(a)
var b = "cf" + "abric"
print(b)
print("tab\tend")
print("line1\nline2")
print("quote\"slash\\done")
print("", "x")
print(42, "mixed")
print(b.count, b.hasPrefix("cf"))
""", """Hello, CFabric
hello
cfabric
tab	end
line1
line2
quote"slash\\done
 x
42 mixed
7 true
"""),
        "strings_methods": ("""let s = "Cfabric"
print(s.contains("fab"))
print(s.contains("xyz"))
print(s.contains(""))
print("".contains(""))
print("".contains("x"))
print("aaa".contains("aa"))
print("abc".contains("abcd"))
print("abc".contains("abc"))
print(s.uppercased())
print(s.lowercased())
print("aBc123!".uppercased())
print("aBc123!".lowercased())
print("".uppercased().count)
print("ABC".lowercased() == "abc")
print("hello".uppercased().contains("ELL"))
var t = "ab"
t += "cd"
print(t)
t += "ef"
print(t)
print(t.count)
var u = "x"
u += t
print(u)
print(u.uppercased())
if t.hasPrefix("ab") { print("prefix") }
print("cf" + "abric".uppercased())
""", """true
false
true
true
false
true
false
true
CFABRIC
cfabric
ABC123!
abc123!
0
true
true
abcd
abcdef
6
xabcdef
XABCDEF
prefix
cfABRIC
"""),
        "associated_types": ("""protocol Container {
    associatedtype Item
    func get() -> Item
}
protocol Named {
    var tag: Int { get }
    func name() -> Int
}
struct Box<T>: Container {
    typealias Item = T
    var value: T
    func get() -> T { return self.value }
}
struct Both: Container, Named {
    typealias Item = Int
    var value: Int
    var tag: Int
    func get() -> Int { return self.value }
    func name() -> Int { return self.tag + 1 }
}
class Cell: Container {
    typealias Item = Int
    var value: Int
    init(_ v: Int) { self.value = v }
    func get() -> Int { return self.value }
}
func extract<C: Container>(_ c: C) -> C.Item { return c.get() }
func echo<C: Container>(_ c: C, _ v: C.Item) -> C.Item {
    let x: C.Item = v
    return x
}
func pick<T: Container & Named>(_ x: T) -> T.Item { return x.get() }
func addTag<T>(_ x: T) -> Int where T: Named { return x.tag + x.name() }
struct Holder<T: Container> {
    var value: T
    var item: T.Item
    func itemValue() -> T.Item { return self.item }
    func inner() -> T.Item { return self.value.get() }
}
struct Wrapper<T: Container> {
    var inner: T
    func read() -> T.Item { return self.inner.get() }
}
var b = Box(value: 5)
print(extract(b))
print(echo(b, 7))
print(b.get())
let both = Both(value: 8, tag: 3)
print(pick(both))
print(addTag(both))
let c = Cell(9)
print(extract(c))
let h = Holder(value: Box(value: 10), item: 11)
print(h.itemValue())
print(h.inner())
let w = Wrapper(inner: b)
print(w.read())
let hb = Holder<Box<Int>>(value: Box<Int>(value: 12), item: 13)
print(hb.itemValue())
print(hb.inner())
""", """5
7
5
8
7
9
11
10
5
13
12
"""),
        "generic_types": ("""struct Box<T> {
    var value: T
    func get() -> T { return self.value }
    mutating func set(_ v: T) -> T {
        self.value = v
        return v
    }
}
struct Pair<A, B> {
    var a: A
    var b: B
    func first() -> A { return self.a }
}
struct MaybeBox<T> { var value: T? }
class Cell<T> {
    var value: T
    init(_ v: T) { self.value = v }
    func get() -> T { return self.value }
    func set(_ v: T) -> T { self.value = v; return v }
}
enum Maybe<T> {
    case none
    case just(T)
    func getOr(_ fallback: T) -> T {
        switch self {
        case .none: return fallback
        case .just(let v): return v
        }
    }
}
var b = Box(value: 7)
print(b)
print(b.get())
print(b.set(9))
print(b.get())
var bi: Box<Int> = Box<Int>(value: 11)
print(bi.get())
var bb = Box(value: true)
print(bb)
print(bb.get())
var p = Pair(a: 3, b: false)
print(p.first())
print(p.b)
let q = Pair<Int, Bool>(a: 5, b: true)
print(q.first())
let mb = MaybeBox(value: 12)
print(mb.value)
let c = Cell(5)
print(c.get())
print(c.set(8))
print(c.get())
let m: Maybe<Int> = Maybe<Int>.just(6)
print(m)
print(m.getOr(0))
let n = Maybe<Int>.just(9)
print(n.getOr(0))
let z: Maybe<Int> = Maybe<Int>.none
print(z)
print(z.getOr(4))
""", """Box<Int>(value: 7)
7
9
9
11
Box<Bool>(value: true)
true
3
false
5
Optional(12)
5
8
8
just(6)
6
9
none
4
"""),
        "generic_methods": ("""func idf<T>(_ x: T) -> T { return x }
struct Point { var x: Int; var y: Int }
struct Box {
    var v: Int
    func pick<T>(_ x: T, _ y: T) -> T {
        if self.v > 0 { return x }
        return y
    }
    func id<T>(_ x: T) -> T { return idf(x) }
    func countDown<T>(_ x: T, _ n: Int) -> T {
        if n <= 0 { return x }
        return self.countDown(x, n - 1)
    }
    mutating func bump<T>(_ x: T, _ n: Int) -> T {
        self.v = self.v + n
        return x
    }
    mutating func makePoint(_ n: Int) -> Point {
        self.v = self.v + n
        return Point(x: self.v, y: n)
    }
}
enum Light {
    case off
    case on
    func choose<T>(_ a: T, _ b: T) -> T {
        switch self {
        case .off: return a
        case .on: return b
        }
    }
    mutating func flip<T>(_ x: T) -> T {
        switch self {
        case .off: self = .on
        case .on: self = .off
        }
        return x
    }
}
class C {
    var x: Int
    init(_ x: Int) { self.x = x }
    func second<T, U>(_ a: T, _ b: U) -> U { return b }
    func pick<T>(_ x: T, _ y: T) -> T {
        if self.x > 0 { return x }
        return y
    }
    func countDown<T>(_ x: T, _ n: Int) -> T {
        if n <= 0 { return x }
        return self.countDown(x, n - 1)
    }
}
var b = Box(v: 2)
print(b.pick(10, 20))
print(b.id(7))
print(b.countDown(true, 3))
print(b.bump(99, 3))
print(b.v)
let p = b.makePoint(4)
print(p.x)
print(p.y)
print(b.v)
var l = Light.on
print(l.choose(1, 2))
print(l.choose(false, true))
print(l.flip(42))
print(l.choose(1, 2))
let c = C(5)
print(c.second(1, Point(x: 3, y: 4)).y)
print(c.pick(5, 6))
print(c.countDown(8, 2))
let c2 = C(0)
print(c2.pick(5, 6))
""", """10
7
true
99
5
9
4
9
2
true
42
1
4
5
8
6
"""),
        "generics": ("""func identity<T>(_ x: T) -> T { return x }
func choose<T>(_ c: Bool, _ a: T, _ b: T) -> T {
    if c { return a }
    return b
}
func show<T>(_ x: T) -> T {
    print(x)
    return x
}
func second<T, U>(_ a: T, _ b: U) -> U { return b }
func countDown<T>(_ x: T, _ n: Int) -> T {
    if n <= 0 { return x }
    return countDown(x, n - 1)
}
func wrap<T>(_ x: T, _ label: String) -> T {
    if label.isEmpty { return x }
    return x
}
func head<T>(_ x: T) -> T {
    let a: [T] = [x]
    return a[0]
}
func mark<T>(_ x: T) -> T {
    var y: T = x
    y = x
    return y
}
struct Point { var x: Int; var y: Int }
func idp<T>(_ p: T) -> T { return p }
var s = "abc"
var kept = identity(s)
s = "xyz"
print(kept)
var pa = [1, 2]
var pb = pa
print(identity(pb).count)
let p = idp(Point(x: 3, y: 4))
print(p.x + p.y)
print(identity(42))
print(identity("abc"))
print(choose(true, 7, 9))
print(choose(false, true, false))
print(show(5))
print(show("hi"))
print(second(1, "two"))
print(countDown(11, 3))
print(wrap("keep", "label"))
print(wrap("keep", ""))
print(head(41))
print(mark(13))
""", """abc
2
7
42
abc
7
false
5
5
hi
hi
two
11
keep
keep
41
13
"""),
    }
    def expected_text(want):
        return want if isinstance(want, str) else f"{want}\n"

    if shutil.which("swiftc"):
        with tempfile.TemporaryDirectory() as s2tmp:
            for name, (source, want) in s2_cases.items():
                path = Path(s2tmp) / f"{name}.swift"
                path.write_text(source)
                oracle = subprocess.run(["swiftc", "-O", str(path), "-o",
                                         str(Path(s2tmp) / name)],
                                        capture_output=True, text=True, timeout=180)
                assert oracle.returncode == 0, oracle.stderr
                got = subprocess.run([str(Path(s2tmp) / name)], capture_output=True,
                                     text=True, timeout=30)
                assert got.stdout == expected_text(want), (name, got.stdout, got.stderr)
    for name, (source, want) in s2_cases.items():
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode == 0 and r.stdout == expected_text(want), \
            (name, r.returncode, r.stdout, r.stderr)

    # S8a: unconstrained type parameters are checked per instantiation, so
    # requiring no Swift constraints makes `+` usable for Int and String
    # instances (swiftc would require a constraint on T). This is a native
    # and RTL test, not part of the swiftc oracle cases above.
    generics_ops_source = """func id<T>(_ x: T) -> T { return x }
func twice<T>(_ x: T) -> T { return x + x }
func quad<T>(_ x: T) -> T { return twice(twice(x)) }
func repeatTwice<T>(_ x: T, _ n: Int) -> T {
    if n <= 0 { return x }
    return repeatTwice(x + x, n - 1)
}
struct Point { var x: Int; var y: Int }
func idp<T>(_ p: T) -> T { return p }
var s = "abc"
var kept = id(s)
s = "xyz"
print(kept)
print(quad(4))
let p = idp(Point(x: 3, y: 4))
print(p.x + p.y)
print(twice(21))
print(twice("ab"))
print(repeatTwice(3, 2))
print(repeatTwice("x", 2))
"""
    r = compiler("--lang=swift", "-e", generics_ops_source)
    assert r.returncode == 0 and r.stdout == \
        "abc\n16\n7\n42\nabab\n12\nxxxx\n", (r.returncode, r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e",
                 "func twice<T>(_ x: T) -> T { return x + x }\nprint(twice(true))")
    assert r.returncode != 0 and "requires an Int value" in r.stderr, r.stderr

    # S7e: Foundation-style replacingOccurrences is implemented by the subset
    # but is not part of the Swift standard library, so it is verified natively
    # and on RTL rather than in the swiftc-oracle cases above.
    strings_replace_source = """var s = "a-b-c"
print(s.replacingOccurrences(of: "-", with: "+"))
print("aaa".replacingOccurrences(of: "aa", with: "b"))
print("abc".replacingOccurrences(of: "z", with: "!"))
print("abc".replacingOccurrences(of: "", with: "!"))
print("a-b-c".replacingOccurrences(of: "-", with: ""))
print("xx".replacingOccurrences(of: "x", with: "long"))
print("hello world".replacingOccurrences(of: "l", with: "LL"))
var long10 = "0123456789"
print("aaaaaaaaaa".replacingOccurrences(of: "a", with: long10).count)
print("abcdef".replacingOccurrences(of: "cd", with: "XY").uppercased())
print("abc".replacingOccurrences(of: "b", with: "LONG").lowercased())
"""
    r = compiler("--lang=swift", "-e", strings_replace_source)
    assert r.returncode == 0 and r.stdout == \
        ("a+b+c\nba\nabc\nabc\nabc\nlonglong\nheLLLLo worLLd\n64\n"
         "ABXYEF\nalongc\n"), (r.returncode, r.stdout, r.stderr)

    if shutil.which("verilator"):
        with tempfile.TemporaryDirectory() as tmp:
            def run_rtl(name, source, want, recursive=False, forbid=None):
                out = Path(tmp) / f"{name}.v"
                r = compiler("--verilog", "--tb", "--lang=swift", "-e", source,
                             "-o", str(out))
                assert r.returncode == 0, r.stderr
                rtl = out.read_text()
                allowed_caps = ("cfrt_pool8_alloc", "cfrt_block_copy8",
                                "cfrt_block_fill8")
                bad_caps = [ln for ln in rtl.splitlines()
                            if ln.startswith("module cfrt_")
                            and not any(f"module {cap} (" in ln for cap in allowed_caps)]
                assert "module main (" in rtl and not bad_caps, bad_caps
                if recursive:
                    assert "rec_mem" in rtl, "the recursive call stack was not emitted"
                obj = Path(tmp) / f"obj_{name}"
                b = subprocess.run(["verilator", "--binary", "--Wno-lint",
                                    "--top-module", "tb_main", "--Mdir", str(obj),
                                    "-o", "sim", str(out)], capture_output=True,
                                   text=True, timeout=600)
                assert b.returncode == 0, b.stderr
                sim = subprocess.run([str(obj / "sim")], capture_output=True,
                                     text=True, timeout=120)
                assert f"PRINTF={want}" in sim.stdout, sim.stdout
                if forbid is not None:
                    assert forbid not in sim.stdout, sim.stdout

            strings_interp_rtl_source = r"""func label(_ n: Int) -> String {
    return "v" + String(n)
}
var s = "n="
s = s + String(7)
print(s)
print(label(12))
print("sum=\(3 + 4)")
print("neg=\(0 - 9)")
var t = "x"
t = "\(t)\(label(1))"
print(t)
"""

            strings_fn_rtl_source = r"""func join(_ a: String, _ b: String) -> String {
    return a + "-" + b
}
func score(_ s: String) -> Int {
    var n = 0
    if s.hasPrefix("cf") {
        n = n + 10
    }
    if s.hasSuffix("ric") {
        n = n + 1
    }
    return n + s.count
}
var x = join("cf", "abric")
print(x)
print(score(x))
print(join(x, "!"))
print(score(join("cf", "abric")))
"""

            print_rtl_source = r"""func greet(_ n: Int) -> Int {
    var s = "hi"
    if n > 0 {
        s = "hello"
    }
    print(s)
    print(s + ", world")
    return s.count
}
var n = greet(1)
print(n)
var t = "a\tb"
print(t)
"""

            def run_rtl_text(name, source, want):
                out = Path(tmp) / f"{name}.v"
                r = compiler("--verilog", "--tb", "--lang=swift", "-e", source,
                             "-o", str(out))
                assert r.returncode == 0, r.stderr
                obj = Path(tmp) / f"obj_{name}"
                b = subprocess.run(["verilator", "--binary", "--Wno-lint",
                                    "--top-module", "tb_main", "--Mdir", str(obj),
                                    "-o", "sim", str(out)], capture_output=True,
                                   text=True, timeout=600)
                assert b.returncode == 0, b.stderr
                sim = subprocess.run([str(obj / "sim")], capture_output=True,
                                     text=True, timeout=120)
                for frag in (want if isinstance(want, (list, tuple)) else [want]):
                    assert frag in sim.stdout, sim.stdout

            def run_actor_rtl(name, source, want, channels):
                out = Path(tmp) / f"{name}.v"
                r = compiler("--verilog", "--tb", "--lang=swift", "-e", source,
                             "-o", str(out))
                assert r.returncode == 0, r.stderr
                rtl = out.read_text()
                assert "module main (" in rtl and "module __actor_dispatch (" in rtl
                assert "module cf_top (" in rtl
                assert rtl.count("module cf_fifo_") == channels, rtl[:400]
                for wrapper in ("init", "send", "recv", "ready"):
                    assert f"module cfrt_actor_{wrapper} (" not in rtl
                obj = Path(tmp) / f"obj_{name}"
                b = subprocess.run(["verilator", "--binary", "--Wno-lint",
                                    "--Wno-MULTITOP", "--top-module", "tb_cf_top",
                                    "--Mdir", str(obj), "-o", "sim", str(out)],
                                   capture_output=True, text=True, timeout=600)
                assert b.returncode == 0, b.stderr
                sim = subprocess.run([str(obj / "sim")], capture_output=True,
                                     text=True, timeout=120)
                assert f"PRINTF={want}" in sim.stdout, sim.stdout
                if shutil.which("yosys"):
                    design = Path(tmp) / f"{name}_design.v"
                    d = compiler("--verilog", "--lang=swift", "-e", source,
                                 "-o", str(design))
                    assert d.returncode == 0, d.stderr
                    js = Path(tmp) / f"{name}.json"
                    # Disable FSM detection on wires for the same Yosys 0.72
                    # regression (issue #6676): ConstEval asserts on the
                    # Y-less $fsm cells left by earlier FSM extractions in a
                    # flattened module. The rest of the iCE40 flow is
                    # unaffected.
                    syn = subprocess.run(
                        ["yosys", "-q", "-p",
                         f'read_verilog {design}; setattr -set fsm_encoding "none" w:*; '
                         f"synth_ice40 -top cf_top -json {js}"],
                        capture_output=True, text=True, timeout=600)
                    assert syn.returncode == 0, (name, syn.stderr[-1200:])

            run_rtl("s1", "func sq(_ n: Int) -> Int { return n * n }\nprint(sq(7))", 49)
            run_rtl("fact10", "func fact(_ n: Int) -> Int {\n"
                              "    if n < 2 { return 1 }\n"
                              "    return n * fact(n - 1)\n}\nprint(fact(10))",
                    3628800, True)
            run_rtl("fib2", "func fib(_ n: Int) -> Int {\n"
                            "    if n < 2 { return n }\n"
                            "    let a: Int = fib(n - 1)\n"
                            "    let b: Int = fib(n - 2)\n"
                            "    return a + b\n}\nprint(fib(8))", 21, True)
            run_rtl("mutual", "func even(_ n: Int) -> Int {\n"
                              "    if n < 1 { return 1 }\n"
                              "    return odd(n - 1)\n}\n"
                              "func odd(_ n: Int) -> Int {\n"
                              "    if n < 1 { return 0 }\n"
                              "    return even(n - 1)\n}\n"
                              "print(even(10) * 10 + odd(9) + even(7))", 11, True)
            run_rtl("mutual_helpers", "func bump(_ n: Int) -> Int { return n + 1 }\n"
                                      "func f(_ n: Int) -> Int {\n"
                                      "    if n < 1 { return 1 }\n"
                                      "    let x: Int = n * 2\n"
                                      "    let y: Int = g(n - 1)\n"
                                      "    return bump(x + y)\n}\n"
                                      "func g(_ n: Int) -> Int {\n"
                                      "    if n < 1 { return 3 }\n"
                                      "    let z: Int = n\n"
                                      "    return z + f(n - 1)\n}\n"
                                      "print(f(4))", 19, True)
            run_rtl("struct_ret", "struct Point { var x: Int; var y: Int }\n"
                                  "func make(_ x: Int, _ y: Int) -> Point {\n"
                                  "    return Point(x: x, y: y)\n}\n"
                                  "func sum(_ p: Point) -> Int { return p.x + p.y }\n"
                                  "print(sum(make(3, 4)))", 7)
            run_rtl("mutual_struct", "struct P { var x: Int; var y: Int }\n"
                                     "func f(_ n: Int) -> P {\n"
                                     "    if n < 1 { return P(x: 1, y: 2) }\n"
                                     "    return g(n - 1)\n}\n"
                                     "func g(_ n: Int) -> P {\n"
                                     "    if n < 1 { return P(x: 3, y: 4) }\n"
                                     "    let p = f(n - 1)\n"
                                     "    return P(x: p.x + 1, y: p.y + 1)\n}\n"
                                     "print(f(3).x + f(3).y)", 9, True)
            run_rtl("short_circuit",
                    "func noisy(_ n: Int) -> Int { print(999); return n }\n"
                    "var s = 0\n"
                    "if false && noisy(1) != 0 { s = s + 1 }\n"
                    "if true || noisy(1) != 0 { s = s + 7 }\n"
                    "if (1 != 0) && (2 != 0) { s = s + 10 }\n"
                    "if (0 != 0) || (3 != 0) { s = s + 100 }\n"
                    "print(s)", 117, forbid="PRINTF=999")
            run_rtl("optional_switch",
                    "func describe(_ x: Int?) -> Int {\n"
                    "    switch x {\n"
                    "    case nil: return -1\n"
                    "    case .some(let v): return v * 2\n"
                    "    }\n}\n"
                    "func alt(_ x: Int?) -> Int {\n"
                    "    switch x {\n"
                    "    case .none: return 0\n"
                    "    case let v?: return v + 10\n"
                    "    }\n}\n"
                    "func lit(_ x: Int?) -> Int {\n"
                    "    switch x {\n"
                    "    case 1?: return 111\n"
                    "    default: return 333\n"
                    "    }\n}\n"
                    "struct P { var x: Int; var y: Int }\n"
                    "func optstruct(_ p: P?) -> Int {\n"
                    "    switch p {\n"
                    "    case nil: return 0\n"
                    "    case let q?: return q.x + q.y\n"
                    "    }\n}\n"
                    "let a: Int? = 5\nlet b: Int? = nil\nlet one: Int? = 1\n"
                    "print(describe(a) + describe(b) + alt(a) + alt(b) + "
                    "lit(one) + optstruct(P(x: 3, y: 4)) + optstruct(nil))", 142)
            run_rtl("optional_destructuring",
                    "func pairOpt(_ n: Int) -> (Int, Int)? {\n"
                    "    if n < 0 { return nil }\n"
                    "    return (n, n + 1)\n}\n"
                    "func sumPair(_ n: Int) -> Int {\n"
                    "    if let (a, b) = pairOpt(n) { return a + b }\n"
                    "    return -1\n}\n"
                    "func deep(_ n: Int) -> ((Int, Int), Int)? {\n"
                    "    if n < 0 { return nil }\n"
                    "    return ((n, n + 1), n + 2)\n}\n"
                    "func deepSum(_ n: Int) -> Int {\n"
                    "    if var ((a, b), c) = deep(n) {\n"
                    "        a = a + 1\n"
                    "        return a + b + c\n"
                    "    }\n"
                    "    return -1\n}\n"
                    "print(sumPair(3) + sumPair(-2) + deepSum(4) + deepSum(-1))", 21)
            run_rtl("nested_optional_patterns",
                    "enum Maybe { case nothing; case just(Int) }\n"
                    "func optEnum(_ n: Int) -> Maybe? {\n"
                    "    if n < 0 { return nil }\n"
                    "    if n == 0 { return .nothing }\n"
                    "    return .just(n)\n}\n"
                    "func classify(_ n: Int) -> Int {\n"
                    "    switch optEnum(n) {\n"
                    "    case nil: return -1\n"
                    "    case .some(.nothing): return 0\n"
                    "    case .some(.just(let v)): return v * 2\n"
                    "    }\n}\n"
                    "func innerOpt(_ n: Int) -> Int? {\n"
                    "    if n < 0 { return nil }\n"
                    "    return n\n}\n"
                    "func doubleOpt(_ n: Int) -> Int?? {\n"
                    "    if n < -10 { return nil }\n"
                    "    return innerOpt(n)\n}\n"
                    "func classify2(_ n: Int) -> Int {\n"
                    "    switch doubleOpt(n) {\n"
                    "    case nil: return -2\n"
                    "    case .some(nil): return -1\n"
                    "    case .some(.some(let v)): return v + 10\n"
                    "    }\n}\n"
                    "func pairOpt(_ n: Int) -> (Int, Int)? {\n"
                    "    if n < 0 { return nil }\n"
                    "    return (n, n + 1)\n}\n"
                    "func classifyTuple(_ n: Int) -> Int {\n"
                    "    switch pairOpt(n) {\n"
                    "    case nil: return -100\n"
                    "    case .some((let a, let b)): return a * 10 + b\n"
                    "    }\n}\n"
                    "func classifyLit(_ n: Int) -> Int {\n"
                    "    switch doubleOpt(n) {\n"
                    "    case .some(.some(1)): return 111\n"
                    "    default: return 7\n"
                    "    }\n}\n"
                    "print(classify(5) + classify(0) + classify(-1) + "
                    "classify2(6) + classify2(-5) + classify2(-20) + "
                    "classifyTuple(3) + classifyTuple(-1) + "
                    "classifyLit(3) + classifyLit(1))", 74)
            run_rtl("bool_ops",
                    "func isEven(_ n: Int) -> Bool { return n % 2 == 0 }\n"
                    "func check(_ n: Int) -> Int {\n"
                    "    if isEven(n) && n > 0 { return 1 }\n"
                    "    if isEven(n) || n < 0 { return 2 }\n"
                    "    return 3\n}\n"
                    "var i = 0\nvar s = 0\n"
                    "while i < 5 && !(i == 2) { s = s + i; i = i + 1 }\n"
                    "print(s + check(4) + check(-3) + check(1))", 7)
            run_rtl("multi_conditions",
                    "func maybe(_ n: Int) -> Int? {\n"
                    "    if n < 0 { return nil }\n"
                    "    return n\n}\n"
                    "func pairOpt(_ n: Int) -> (Int, Int)? {\n"
                    "    if n < 0 { return nil }\n"
                    "    return (n, n + 1)\n}\n"
                    "func score(_ a: Int, _ b: Int) -> Int {\n"
                    "    if let x = maybe(a), let y = maybe(b), x > 0, y > 0 {\n"
                    "        return x + y\n"
                    "    }\n"
                    "    return -1\n}\n"
                    "func pairScore(_ n: Int) -> Int {\n"
                    "    if let (a, b) = pairOpt(n), a > 0 { return a * 10 + b }\n"
                    "    return -1\n}\n"
                    "var i = 5\nvar s = 0\n"
                    "while let v = maybe(i), v > 2 { s = s + v; i = i - 1 }\n"
                    "print(score(2, 3) + score(-1, 9) + pairScore(4) + "
                    "pairScore(-2) + s)", 60)
            run_rtl("optional_constructors",
                    "enum Shape { case none; case circle(Int); case rect(Int, Int) }\n"
                    "struct Box { var value: Int?; var flag: Bool? }\n"
                    "func mk(_ n: Int) -> Int? {\n"
                    "    if n < 0 { return .none }\n"
                    "    return .some(n * 2)\n}\n"
                    "func wrapNil() -> Int?? { return .some(nil) }\n"
                    "func unwrapOr(_ value: Int?) -> Int {\n"
                    "    if let v = value { return v }\n"
                    "    return -1\n}\n"
                    "func area(_ s: Shape) -> Int {\n"
                    "    switch s {\n"
                    "    case .none: return 0\n"
                    "    case .circle(let r): return r * r\n"
                    "    case .rect(let a, let b): return a * b\n"
                    "    }\n}\n"
                    "let box = Box(value: .some(11), flag: .some(true))\n"
                    "let w: Int?? = .some(.some(7))\n"
                    "var total = 0\n"
                    "total = total + unwrapOr(.some(9)) + unwrapOr(.none)\n"
                    "total = total + (mk(3) ?? 0) + (mk(-1) ?? 100)\n"
                    "let s1: Shape = .none\n"
                    "let s2: Shape = Shape.circle(4)\n"
                    "let s3: Shape = .rect(5, 6)\n"
                    "total = total + area(s1) + area(s2) + area(s3)\n"
                    "if let b = box.value { total = total + b }\n"
                    "if let f = box.flag { if f { total = total + 5 } }\n"
                    "switch w {\n"
                    "case .some(.some(let n)): total = total + n\n"
                    "case .some(nil): total = total - 1\n"
                    "case nil: total = total - 2\n"
                    "}\n"
                    "switch wrapNil() {\n"
                    "case .some(nil): total = total + 20\n"
                    "case .some(.some(let n)): total = total + n\n"
                    "case nil: total = total - 1\n"
                    "}\n"
                    "print(total)", 203)
            run_rtl("verilog_keywords",
                    "func use(_ value: Int) -> Int { return value + 1 }\n"
                    "func cf_use(_ n: Int) -> Int { return use(n) * 2 }\n"
                    "func input(_ n: Int) -> Int { return cf_use(n) + 1 }\n"
                    "func wire(_ n: Int) -> Int { return input(n) + 1 }\n"
                    "print(wire(5))", 14)
            run_rtl("classes",
                    "struct Point { var x: Int; var y: Int }\n"
                    "class Node {\n"
                    "    var value: Int\n"
                    "    var next: Node?\n"
                    "    var point: Point\n"
                    "    init(_ value: Int, _ point: Point) {\n"
                    "        self.value = value\n"
                    "        self.next = nil\n"
                    "        self.point = point\n"
                    "    }\n"
                    "    func add(_ n: Int) -> Int {\n"
                    "        self.value = self.value + n\n"
                    "        return self.value\n"
                    "    }\n"
                    "    func bump() -> Int { return self.add(2) + 1 }\n"
                    "}\n"
                    "class Pair {\n"
                    "    var a: Node\n"
                    "    var b: Node\n"
                    "    init(_ a: Node, _ b: Node) { self.a = a; self.b = b }\n"
                    "    func sum() -> Int { return self.a.value + self.b.value }\n"
                    "}\n"
                    "func run() -> Int {\n"
                    "    let n = Node(3, Point(x: 4, y: 5))\n"
                    "    let alias = n\n"
                    "    let r = alias.bump()\n"
                    "    let m = Node(10, Point(x: 1, y: 1))\n"
                    "    n.next = .some(m)\n"
                    "    n.point.x = 9\n"
                    "    var total = r + n.value + n.point.x + n.point.y\n"
                    "    if let q = n.next { total = total + q.value }\n"
                    "    let p = Pair(n, m)\n"
                    "    total = total + p.sum()\n"
                    "    return total\n"
                    "}\n"
                    "func identityCheck() -> Int {\n"
                    "    let a = Node(1, Point(x: 2, y: 3))\n"
                    "    let b = Node(1, Point(x: 2, y: 3))\n"
                    "    let c = a\n"
                    "    var r = 0\n"
                    "    if a === b { r = r + 1 }\n"
                    "    if a !== b { r = r + 2 }\n"
                    "    if a === c { r = r + 4 }\n"
                    "    return r\n"
                    "}\n"
                    "print(run() + identityCheck())\n"
                    "let maybe: Node? = .some(Node(7, Point(x: 1, y: 1)))\n"
                    "if let p = maybe { print(p.add(1)) }\n"
                    "let none: Node? = nil\n"
                    "if none == nil { print(1) }\n", 56)
            run_rtl("protocols",
                    "protocol Shape {\n"
                    "    func area() -> Int\n"
                    "    func scaled(_ k: Int) -> Int\n"
                    "}\n"
                    "class Rect: Shape {\n"
                    "    var w: Int\n    var h: Int\n"
                    "    init(_ w: Int, _ h: Int) { self.w = w; self.h = h }\n"
                    "    func area() -> Int { return self.w * self.h }\n"
                    "    func scaled(_ k: Int) -> Int { return self.area() * k }\n"
                    "}\n"
                    "class Square: Shape {\n"
                    "    var s: Int\n"
                    "    init(_ s: Int) { self.s = s }\n"
                    "    func area() -> Int { return self.s * self.s }\n"
                    "    func scaled(_ k: Int) -> Int { return self.area() * k }\n"
                    "}\n"
                    "func areaOf(_ shape: Shape) -> Int { return shape.area() }\n"
                    "class Holder {\n"
                    "    var shape: Shape\n"
                    "    init(_ shape: Shape) { self.shape = shape }\n"
                    "    func area() -> Int { return self.shape.area() }\n"
                    "}\n"
                    "let r: Shape = Rect(3, 4)\n"
                    "let s: Shape = Square(5)\n"
                    "var total = areaOf(r) + areaOf(s) + r.scaled(2) + s.scaled(3)\n"
                    "let maybe: Shape? = .some(Rect(2, 6))\n"
                    "if let q = maybe { total = total + q.area() }\n"
                    "let none: Shape? = nil\n"
                    "if none == nil { total = total + 1 }\n"
                    "let h = Holder(Square(7))\n"
                    "total = total + h.area()\n"
                    "print(total)", 198)
            run_rtl("protocols_values",
                    "protocol Shape {\n"
                    "    func area() -> Int\n"
                    "    func describe() -> Int\n"
                    "}\n"
                    "struct Rect: Shape {\n"
                    "    var w: Int\n    var h: Int\n"
                    "    func area() -> Int { return self.w * self.h }\n"
                    "    func describe() -> Int { return self.area() + 1 }\n"
                    "}\n"
                    "enum Kind: Shape {\n"
                    "    case none\n    case small(Int)\n    case big(Int, Int)\n"
                    "    func area() -> Int {\n"
                    "        switch self {\n"
                    "        case .none: return 0\n"
                    "        case .small(let n): return n * n\n"
                    "        case .big(let a, let b): return a * b\n"
                    "        }\n"
                    "    }\n"
                    "    func describe() -> Int { return self.area() * 2 }\n"
                    "}\n"
                    "class Circle: Shape {\n"
                    "    var r: Int\n"
                    "    init(_ r: Int) { self.r = r }\n"
                    "    func area() -> Int { return self.r * self.r * 3 }\n"
                    "    func describe() -> Int { return self.area() + 5 }\n"
                    "}\n"
                    "func use(_ shape: Shape) -> Int { return shape.area() + shape.describe() }\n"
                    "let r: Shape = Rect(w: 3, h: 4)\n"
                    "let k1: Shape = Kind.small(5)\n"
                    "let k2: Shape = Kind.big(2, 3)\n"
                    "let k0: Shape = Kind.none\n"
                    "let c: Shape = Circle(2)\n"
                    "var total = use(r) + use(k1) + use(k2) + use(k0) + use(c)\n"
                    "let maybe: Shape? = .some(Rect(w: 2, h: 5))\n"
                    "if let s = maybe { total = total + s.area() }\n"
                    "total = total + r.area() + k1.describe()\n"
                    "let p = Rect(w: 7, h: 2)\n"
                    "total = total + p.area() + p.describe()\n"
                    "print(total)", 248)
            run_rtl("mutating_values",
                    "struct Point { var x: Int; var y: Int }\n"
                    "struct Counter {\n"
                    "    var value: Int\n    var p: Point\n"
                    "    mutating func add(_ n: Int) -> Int {\n"
                    "        self.value = self.value + n\n"
                    "        self.p.x = self.p.x + n\n"
                    "        return self.value + self.p.x\n"
                    "    }\n"
                    "    mutating func replace(_ v: Int) -> Point {\n"
                    "        self.value = v\n"
                    "        return Point(x: self.value, y: self.p.y)\n"
                    "    }\n"
                    "}\n"
                    "enum Light {\n"
                    "    case off\n    case on\n"
                    "    mutating func toggle() -> Int {\n"
                    "        switch self {\n"
                    "        case .off: self = .on; return 1\n"
                    "        case .on: self = .off; return 0\n"
                    "        }\n"
                    "    }\n"
                    "    func value() -> Int {\n"
                    "        switch self {\n"
                    "        case .off: return 0\n"
                    "        case .on: return 1\n"
                    "        }\n"
                    "    }\n"
                    "}\n"
                    "var c = Counter(value: 3, p: Point(x: 1, y: 2))\n"
                    "var total = c.add(4) + c.add(2)\n"
                    "var d = c\n"
                    "total = total + d.add(1) + c.value\n"
                    "let q = c.replace(10)\n"
                    "total = total + q.x + q.y + c.value\n"
                    "var l = Light.off\n"
                    "total = total + l.toggle() + l.value()\n"
                    "total = total + l.toggle() + l.value()\n"
                    "print(total)", 79)
            run_rtl("protocol_properties",
                    "protocol Counterish {\n"
                    "    var value: Int { get set }\n"
                    "    var tag: Int { get }\n"
                    "    mutating func bump(_ n: Int) -> Int\n"
                    "    func total() -> Int\n"
                    "}\n"
                    "struct Counter: Counterish {\n"
                    "    var value: Int\n    let tag: Int\n"
                    "    mutating func bump(_ n: Int) -> Int {\n"
                    "        self.value = self.value + n\n"
                    "        return self.value\n"
                    "    }\n"
                    "    func total() -> Int { return self.value * 2 }\n"
                    "}\n"
                    "class Box: Counterish {\n"
                    "    var value: Int\n    let tag: Int\n"
                    "    init(_ v: Int, _ t: Int) { self.value = v; self.tag = t }\n"
                    "    func bump(_ n: Int) -> Int {\n"
                    "        self.value = self.value + n\n"
                    "        return self.value\n"
                    "    }\n"
                    "    func total() -> Int { return self.value * 3 }\n"
                    "}\n"
                    "func readTotal(_ c: Counterish) -> Int { return c.value + c.tag + c.total() }\n"
                    "var c: Counterish = Counter(value: 5, tag: 1)\n"
                    "var total = c.value + c.tag + c.bump(2) + c.value + readTotal(c)\n"
                    "var c2 = c\n"
                    "c.value = 100\n"
                    "total = total + c.value + c2.value + c.bump(1) + c.value\n"
                    "var b: Counterish = Box(10, 2)\n"
                    "total = total + b.value + b.tag + b.bump(3) + b.value\n"
                    "b.value = 20\n"
                    "total = total + b.value\n"
                    "print(total)", 409)
            run_rtl("arrays_rtl", s2_cases["arrays_rtl"][0], 3369)
            run_rtl("array_params_rtl", s2_cases["array_params_rtl"][0], 6351)
            run_rtl("ranges_rtl", s2_cases["ranges_rtl"][0], 15108)
            run_rtl("protocol_defaults_rtl",
                    s2_cases["protocol_defaults_rtl"][0], 43100)
            run_rtl("inout_arrays_rtl",
                    s2_cases["inout_arrays_rtl"][0], 6621)
            run_rtl("inout_replace_rtl",
                    s2_cases["inout_replace_rtl"][0], 2430526)
            run_rtl("inout_recursive",
                    s2_cases["inout_recursive"][0], 105, recursive=True)
            run_rtl("array_methods_rtl",
                    s2_cases["array_methods_rtl"][0], 306114)
            run_rtl("strings_rtl", s2_cases["strings_rtl"][0], 231111)
            run_rtl_text("strings_print_rtl", print_rtl_source,
                         ["hello\nhello, world\n", "a\tb\n"])
            run_rtl_text("strings_fn_rtl", strings_fn_rtl_source,
                         ["cf-abric\n", "cf-abric-!\n", "PRINTF=19"])
            run_rtl_text("strings_interp_rtl", strings_interp_rtl_source,
                         "n=7\nv12\nsum=7\nneg=-9\nxv1\n")
            run_rtl_text("generics_rtl", generics_ops_source,
                         ["abc\n", "PRINTF=16", "PRINTF=7", "PRINTF=42",
                          "abab\n", "PRINTF=12", "xxxx\n"])
            generic_methods_rtl_source = """struct Box {
    var v: Int
    func pick<T>(_ x: T, _ y: T) -> T {
        if self.v > 0 { return x }
        return y
    }
    mutating func bump<T>(_ x: T, _ n: Int) -> T {
        self.v = self.v + n
        return x
    }
}
enum Light {
    case off
    case on
    func choose<T>(_ a: T, _ b: T) -> T {
        switch self {
        case .off: return a
        case .on: return b
        }
    }
}
class C {
    var x: Int
    init(_ x: Int) { self.x = x }
    func second<T, U>(_ a: T, _ b: U) -> U { return b }
}
var total = 0
var b = Box(v: 1)
total = total + b.pick(1, 2)
total = total + b.bump(5, 3)
total = total + b.v
let c = C(7)
total = total + c.second(8, 9)
var l = Light.on
total = total + l.choose(4, 6)
print(total)
"""
            run_rtl("generic_methods_rtl", generic_methods_rtl_source, 25)
            generic_types_rtl_source = """struct Box<T> {
    var value: T
    func get() -> T { return self.value }
    mutating func set(_ v: T) -> T { self.value = v; return v }
}
class Cell<T> {
    var value: T
    init(_ v: T) { self.value = v }
    func get() -> T { return self.value }
}
enum Maybe<T> {
    case none
    case just(T)
    func getOr(_ f: T) -> T {
        switch self {
        case .none: return f
        case .just(let v): return v
        }
    }
}
var b = Box(value: 3)
var total = b.get()
total = total + b.set(5)
total = total + b.get()
let c = Cell(7)
total = total + c.get()
let m = Maybe<Int>.just(9)
total = total + m.getOr(0)
let z: Maybe<Int> = .none
total = total + z.getOr(4)
print(total)
"""
            run_rtl("generic_types_rtl", generic_types_rtl_source, 33)
            generic_constraints_rtl_source = """protocol Container {
    associatedtype Item
    func get() -> Item
}
protocol Tagged {
    var tag: Int { get }
}
struct Box<T>: Container {
    typealias Item = T
    var value: T
    func get() -> T { return self.value }
}
struct Both: Container, Tagged {
    typealias Item = Int
    var value: Int
    var tag: Int
    func get() -> Int { return self.value }
}
func extract<C: Container>(_ c: C) -> C.Item { return c.get() }
func addTag<T>(_ x: T) -> Int where T: Tagged { return x.tag }
struct Holder<T: Container> {
    var value: T
    var item: T.Item
    func itemValue() -> T.Item { return self.item }
    func inner() -> T.Item { return self.value.get() }
}
var total = 0
let b = Box(value: 5)
total = total + extract(b)
let both = Both(value: 8, tag: 3)
total = total + extract(both)
total = total + addTag(both)
let h = Holder(value: Box(value: 9), item: 10)
total = total + h.itemValue()
total = total + h.inner()
print(total)
"""
            run_rtl("generic_constraints_rtl",
                    generic_constraints_rtl_source, 35)
            strings_methods_rtl_source = """func flag(_ b: Bool) -> Int {
    if b { return 1 }
    return 0
}
let s = "Cfabric"
print(flag(s.contains("fab")))
print(flag(s.contains("xyz")))
print(s.uppercased())
print(s.lowercased())
print("a-b-c".replacingOccurrences(of: "-", with: "+"))
var t = "ab"
t += "cd"
print(t)
print(flag(t.uppercased().contains("CD")))
print("hello".replacingOccurrences(of: "l", with: "L"))
"""
            method_strings_rtl_source = """struct Formatter {
    var bias: Int
    func decorate(_ s: String) -> String {
        if self.bias > 0 { return "[" + s + "]" }
        return s
    }
    mutating func bumpAndTag(_ n: Int, _ tag: String) -> String {
        self.bias = self.bias + n
        return tag + ":" + String(self.bias)
    }
}
class Label {
    var x: Int
    init(_ x: Int) { self.x = x }
    func tag(_ s: String) -> String { return s + "#" + String(self.x) }
}
enum Mode {
    case off
    case on
    func wrap(_ s: String) -> String {
        switch self {
        case .off: return s
        case .on: return "(" + s + ")"
        }
    }
    mutating func flip(_ s: String) -> String {
        switch self {
        case .off: self = .on; return s + "1"
        case .on: self = .off; return s + "0"
        }
    }
}
protocol P {
    func wrap(_ s: String) -> String
    func twice(_ s: String) -> String
}
extension P {
    func twice(_ s: String) -> String { return self.wrap(s) + self.wrap(s) }
}
struct S: P {
    func wrap(_ s: String) -> String { return "W" + s }
}
struct EmptyP: P {
    func wrap(_ s: String) -> String { return "E" + s }
}
struct Tag<T> {
    var count: Int
    func echo(_ x: T) -> T { return x }
    mutating func keep(_ x: T) -> T {
        self.count = self.count + 1
        return x
    }
}
struct G {
    func echo<T>(_ x: T) -> T { return x }
}
var f = Formatter(bias: 2)
print(f.decorate("hi"))
print(f.bumpAndTag(3, "n"))
print(f.bias)
let l = Label(5)
print(l.tag("id"))
var m = Mode.on
print(m.wrap("z"))
print(m.flip("z"))
let p: P = S()
print(p.twice("c"))
let pe: P = EmptyP()
print(pe.twice("e"))
var t = Tag<String>(count: 0)
print(t.echo("t"))
print(t.keep("k"))
print(t.count)
let g = G()
print(g.echo("g"))
"""
            run_rtl_text("method_strings_rtl", method_strings_rtl_source,
                         ["[hi]\n", "n:5\n", "PRINTF=5\n", "id#5\n",
                          "(z)\n", "z0\n", "WcWc\n", "EeEe\n", "t\n",
                          "k\n", "PRINTF=1\n", "g\n"])
            method_arrays_rtl_source = """struct ArrayOps {
    var bias: Int
    mutating func scaled(_ a: [Int], _ k: Int) -> [Int] {
        var b = a
        b[0] = b[0] * k + self.bias
        b[1] = b[1] * k + self.bias
        self.bias = self.bias + 1
        return b
    }
}
class Holder {
    var x: Int
    init(_ x: Int) { self.x = x }
    func appendCopy(_ a: [Int], _ n: Int) -> [Int] {
        var b = a
        b.append(n + self.x)
        return b
    }
}
protocol P {
    func tag(_ a: [Int]) -> Int
    func twice(_ a: [Int]) -> Int
    mutating func step(_ a: [Int]) -> Int
}
extension P {
    func twice(_ a: [Int]) -> Int { return self.tag(a) + self.tag(a) }
}
struct SA: P {
    var base: Int
    func tag(_ a: [Int]) -> Int { return a[0] + self.base }
    mutating func step(_ a: [Int]) -> Int {
        self.base = self.base + a.count
        return self.base * 10 + a[0]
    }
}
struct G {
    func echo<T>(_ x: T) -> T { return x }
}
struct Tag<T> {
    var count: Int
    mutating func keep(_ x: T) -> T {
        self.count = self.count + 1
        return x
    }
}
var ops = ArrayOps(bias: 2)
let sc = ops.scaled([1, 2], 3)
let h = Holder(4)
let ac = h.appendCopy([1, 2], 3)
let p: P = SA(base: 3)
let tw = p.twice([2, 3])
var sp: P = SA(base: 1)
let st = sp.step([4, 5])
let g = G()
let ge = g.echo([7, 8])
var t = Tag<[Int]>(count: 0)
let kept = t.keep([9])
var total = 0
total = total + sc[0] * 10 + sc[1] + ops.bias
total = total + ac.count * 100 + ac[2] + h.x
total = total + tw * 10 + st
total = total + ge[0] + ge[1] + kept[0] + t.count
print(total)
"""
            run_rtl("method_arrays_rtl", method_arrays_rtl_source, 531)
            fields_rtl_source = """struct S {
    var name: String
    var nums: [Int]
    func score() -> Int {
        return self.name.count * 10 + self.nums.count
    }
    mutating func update(_ n: String, _ a: [Int]) -> String {
        self.name = n
        self.nums = a
        return self.name
    }
}
class C {
    var name: String
    var nums: [Int]
    init(_ n: String, _ a: [Int]) { self.name = n; self.nums = a }
    func score() -> Int { return self.name.count + self.nums[0] }
}
struct Box<T> {
    var value: T
    func get() -> T { return self.value }
}
enum Choice {
    case off
    case text(String)
    case nums([Int], Int)
    func score() -> Int {
        switch self {
        case .off: return 0
        case .text(let s): return s.count * 10
        case .nums(let a, let k): return a.count + a[0] + k
        }
    }
}
protocol Tagged {
    var title: String { get set }
    var data: [Int] { get }
}
struct STag: Tagged {
    var title: String
    var data: [Int]
}
var s = S(name: "ab", nums: [1, 2, 3])
var t = s
s.name = "xy"
s.nums = [9]
let c = C("pq", [4, 5])
print(s.name)
print(t.name)
print(t.score())
print(s.update("new", [7, 8]))
print(s.nums.count * 10 + s.nums[1])
print(c.score())
var ch = Choice.text("hello")
print(ch.score())
let cn = Choice.nums([1, 2, 3], 4)
print(cn.score())
var tag: Tagged = STag(title: "st", data: [2, 4])
print(tag.title)
tag.title = "nt"
print(tag.title)
print(tag.data.count * 10 + tag.data[1])
let bx = Box(value: "box")
print(bx.get())
let ba = Box(value: [3, 4])
print(ba.get().count * 10 + ba.get()[1])
"""
            run_rtl_text("fields_rtl", fields_rtl_source,
                         ["xy\n", "ab\n", "PRINTF=23", "new\n",
                          "PRINTF=28", "PRINTF=6", "PRINTF=50", "PRINTF=8",
                          "st\n", "nt\n", "PRINTF=24", "box\n"])
            optional_rtl_source = """struct S {
    var name: String?
    var nums: [Int]?
    func score() -> Int {
        var t = 0
        if let n = self.name { t = t + n.count * 10 }
        if let a = self.nums { t = t + a.count }
        return t
    }
}
class C {
    var name: String?
    init(_ n: String?) { self.name = n }
    func get() -> String? { return self.name }
}
func pick(_ s: String?, _ fallback: String) -> String {
    return s ?? fallback
}
func make(_ n: Int) -> [Int]? {
    if n < 0 { return nil }
    return [n, n + 1]
}
protocol P {
    var tag: String? { get set }
}
struct SP: P {
    var tag: String?
}
struct Box<T> {
    var value: T
}
var s = S(name: "abc", nums: [1, 2])
var t = s
s.name = nil
s.nums = [9]
var total = s.score() * 100 + t.score()
if t.name == "abc" { total = total + 1000 }
if s.name == nil { total = total + 100 }
if t.nums == [1, 2] { total = total + 10 }
if s.nums == [9] { total = total + 1 }
print(total)
print(t.name ?? "nil")
print(pick(s.name, "fb"))
let c = C("cl")
print(c.get() ?? "none")
let arr = make(4)
if let a = arr {
    print(a.count * 10 + a[1])
}
let arrNil = make(-1)
print(arrNil ?? [7])
var p: P = SP(tag: "pt")
print(p.tag ?? "nil")
p.tag = nil
print(p.tag ?? "nil")
let bx = Box<String?>(value: nil)
print(bx.value ?? "empty")
let by = Box<[Int]?>(value: [4, 5])
print(by.value ?? [0])
"""
            run_rtl_text("optional_rtl", optional_rtl_source,
                         ["PRINTF=1243", "abc\n", "fb\n", "cl\n",
                          "PRINTF=25", "PRINTF=7", "pt\n", "nil\n",
                          "empty\n", "PRINTF=4", "PRINTF=5"])
            nested_lvalue_rtl_source = """struct S {
    var name: String?
    var nums: [Int]?
    var deep: String??
    var deepArr: [Int]??
    mutating func tag(_ x: String) -> String {
        self.name! += x
        self.nums!.append(3)
        self.deep!! += "!"
        self.deepArr!![0] = 8
        return self.name ?? "nil"
    }
}
class C {
    var s: S
    var label: String?
    init(_ s: S) { self.s = s; self.label = "c" }
    func bump() -> String {
        self.s.nums!.append(4)
        self.label! += "!"
        return self.label ?? "nil"
    }
}
var s = S(name: "a", nums: [1, 2], deep: "d", deepArr: [7, 8])
var t = s
print(s.tag("b"))
print(s.nums ?? [0])
print(t.nums ?? [0])
print(s.deep)
print(s.deepArr)
var o: String?? = .some(nil)
o! = "made"
print(o)
var oa: [Int]?? = .some([1])
oa!!.append(5)
oa!![0] = 9
print(oa)
let c = C(s)
let c2 = c
print(c.bump())
print(c2.label ?? "nil")
print(c2.s.nums ?? [0])
print(s.nums ?? [0])
"""
            run_rtl_text("nested_lvalue_rtl", nested_lvalue_rtl_source,
                         ["ab\n",
                          "PRINTF=1\nPRINTF=2\nPRINTF=3\nPRINTF=1\nPRINTF=2\n",
                          "d!PRINTF=8\nPRINTF=8\nmadePRINTF=9\nPRINTF=5\n",
                          "c!\nc!\n",
                          "PRINTF=1\nPRINTF=2\nPRINTF=3\nPRINTF=4\n"
                          "PRINTF=1\nPRINTF=2\nPRINTF=3\n",
                          "RESULT=0"])
            generic_init_rtl_source = """protocol Score {
    func score() -> Int
}
struct A: Score {
    var v: Int
    func score() -> Int { return self.v }
}
struct B: Score {
    var v: Int
    func score() -> Int { return self.v * 2 }
}
class Wrap {
    var n: Int
    init<T: Score>(_ x: T) { self.n = x.score() }
}
class Box<T> {
    var item: T
    var tag: Int
    init<U: Score>(_ t: T, _ u: U) {
        self.item = t
        self.tag = u.score()
    }
}
class Pair<T> {
    var a: T
    var b: T
    init<U>(_ x: T, _ y: U) where U == T {
        self.a = x
        self.b = y
    }
}
let w1 = Wrap(A(v: 4))
let w2 = Wrap(B(v: 3))
let b = Box("hi", A(v: 5))
let b2 = Box<Int>(9, B(v: 2))
let p = Pair(2, 7)
print(w1.n)
print(w2.n)
print(b.item)
print(b.tag + b2.tag)
print(p.a * 10 + p.b)
"""
            run_rtl_text("generic_init_rtl", generic_init_rtl_source,
                         ["PRINTF=4\n", "PRINTF=6\n", "hi\n",
                          "PRINTF=9\n", "PRINTF=27\n", "RESULT=0"])
            generic_protocol_rtl_source = """protocol Valuable {
    func value() -> Int
}
struct V1: Valuable {
    var v: Int
    func value() -> Int { return self.v }
}
struct V2: Valuable {
    var v: Int
    func value() -> Int { return self.v * 2 }
}
protocol Echo {
    func echo<T>(_ x: T) -> T
    func add<T: Valuable>(_ x: T, _ n: Int) -> Int
}
struct S: Echo {
    var base: Int
    func echo<T>(_ x: T) -> T { return x }
    func add<T: Valuable>(_ x: T, _ n: Int) -> Int { return self.base + x.value() + n }
}
class C: Echo {
    var base: Int
    init(_ b: Int) { self.base = b }
    func echo<T>(_ x: T) -> T { return x }
    func add<T: Valuable>(_ x: T, _ n: Int) -> Int { return self.base * x.value() + n }
}
protocol Defaulted {
    func ident<T>(_ x: T) -> T
    func base() -> Int
}
extension Defaulted {
    func ident<T>(_ x: T) -> T {
        let k = self.base()
        return x
    }
}
struct D: Defaulted {
    var b: Int
    func base() -> Int { return self.b }
}
var ep: Echo = S(base: 4)
let e1 = ep.echo(7)
let e2 = ep.add(V1(v: 5), 2)
ep = C(3)
let e3 = ep.echo(9)
let e4 = ep.add(V2(v: 5), 1)
let dp: Defaulted = D(b: 2)
let d1 = dp.ident(11)
let d2 = dp.ident("ok")
print(e1)
print(e2)
print(e3)
print(e4)
print(d1)
print(d2)
"""
            run_rtl_text("generic_protocol_rtl", generic_protocol_rtl_source,
                         ["PRINTF=7\n", "PRINTF=11\n", "PRINTF=9\n",
                          "PRINTF=31\n", "PRINTF=11\n", "ok\n", "RESULT=0"])
            if shutil.which("yosys"):
                synth_cases = [(name, s2_cases[name][0]) for name in
                               ("inout_arrays_rtl", "inout_replace_rtl",
                                "array_methods_rtl", "strings_rtl")]
                synth_cases.append(("strings_print_rtl", print_rtl_source))
                synth_cases.append(("strings_fn_rtl", strings_fn_rtl_source))
                synth_cases.append(("strings_interp_rtl",
                                    strings_interp_rtl_source))
                synth_cases.append(("generics_rtl", generics_ops_source))
                synth_cases.append(("generic_methods_rtl",
                                    generic_methods_rtl_source))
                synth_cases.append(("generic_types_rtl",
                                    generic_types_rtl_source))
                synth_cases.append(("generic_constraints_rtl",
                                    generic_constraints_rtl_source))
                synth_cases.append(("strings_methods_rtl",
                                    strings_methods_rtl_source))
                synth_cases.append(("method_strings_rtl",
                                    method_strings_rtl_source))
                synth_cases.append(("method_arrays_rtl",
                                    method_arrays_rtl_source))
                synth_cases.append(("fields_rtl", fields_rtl_source))
                synth_cases.append(("optional_rtl", optional_rtl_source))
                synth_cases.append(("nested_lvalue_rtl",
                                    nested_lvalue_rtl_source))
                synth_cases.append(("generic_init_rtl",
                                    generic_init_rtl_source))
                synth_cases.append(("generic_protocol_rtl",
                                    generic_protocol_rtl_source))
                for name, source in synth_cases:
                    design = Path(tmp) / f"{name}_design.v"
                    d = compiler("--verilog", "--lang=swift", "-e", source,
                                 "-o", str(design))
                    assert d.returncode == 0, d.stderr
                    js = Path(tmp) / f"{name}.json"
                    # Yosys 0.72 regression (issue #6676): $fsm cells are no
                    # longer excluded from ConstEval's nomem_noff drivers, so
                    # a second FSM reading an extracted FSM's CTRL_OUT trips
                    # the hasPort(Y) assert in consteval.h. Disabling FSM
                    # detection on wires avoids creating $fsm cells and keeps
                    # the full iCE40 flow.
                    syn = subprocess.run(
                        ["yosys", "-q", "-p",
                         f'read_verilog {design}; setattr -set fsm_encoding "none" w:*; '
                         f"synth_ice40 -top main -json {js}"],
                        capture_output=True, text=True, timeout=600)
                    assert syn.returncode == 0, (name, syn.stderr[-1200:])
            run_actor_rtl("actor_async_queue",
                    s2_cases["actor_async_queue"][0], 10020, 2)
            run_actor_rtl("actor_async_loop",
                    s2_cases["actor_async_loop"][0], 40, 2)
            run_actor_rtl("actor_instances",
                    "actor Counter {\n"
                    "    var v: Int\n"
                    "    init(_ s: Int) { self.v = s }\n"
                    "    func add(_ n: Int) -> Int { self.v = self.v + n; return self.v }\n"
                    "}\n"
                    "let a = Counter(10)\n"
                    "let b = Counter(100)\n"
                    "let alias = a\n"
                    "var total = 0\n"
                    "total = total + (await a.add(1))\n"
                    "total = total + (await b.add(2))\n"
                    "total = total + (await alias.add(3))\n"
                    "total = total + (await b.add(4))\n"
                    "total = total + (await a.add(5))\n"
                    "print(total)", 252, 3)
            run_actor_rtl("actors",
                    "struct Point { var x: Int; var y: Int }\n"
                    "func twice(_ x: Int) -> Int { return x * 2 }\n"
                    "actor Counter {\n"
                    "    var value: Int\n    var calls: Int\n"
                    "    init(_ start: Int) { self.value = start; self.calls = 0 }\n"
                    "    func add(_ n: Int) -> Int {\n"
                    "        self.value = self.value + twice(n)\n"
                    "        self.calls = self.calls + 1\n"
                    "        return self.value\n"
                    "    }\n"
                    "    func state() -> Int { return self.calls * 1000 + self.value }\n"
                    "}\n"
                    "actor Ledger {\n"
                    "    var total: Int\n"
                    "    init(_ start: Int) { self.total = start }\n"
                    "    func put(_ x: Int) -> Int {\n"
                    "        self.total = self.total + x\n"
                    "        return self.total\n"
                    "    }\n"
                    "    func reset() { self.total = 0 }\n"
                    "}\n"
                    "actor Box {\n"
                    "    var p: Point\n    var flag: Bool\n    var maybe: Int?\n"
                    "    init(_ x: Int) {\n"
                    "        self.p = Point(x: x, y: 2)\n"
                    "        self.flag = true\n"
                    "        self.maybe = nil\n"
                    "    }\n"
                    "    func move(_ d: Int) -> Int {\n"
                    "        self.p.x = self.p.x + d\n"
                    "        if self.flag { self.flag = false; return self.p.x * 10 + self.p.y }\n"
                    "        return self.p.x\n"
                    "    }\n"
                    "    func set(_ v: Int) -> Int {\n"
                    "        self.maybe = .some(v)\n"
                    "        if let m = self.maybe { return m }\n"
                    "        return -1\n"
                    "    }\n"
                    "}\n"
                    "let c = Counter(10)\n"
                    "let l = Ledger(-100)\n"
                    "let b = Box(3)\n"
                    "var i = 1\nvar total = 0\n"
                    "while i <= 3 {\n"
                    "    total = total + (await c.add(i))\n"
                    "    total = total + (await l.put(-i))\n"
                    "    i = i + 1\n"
                    "}\n"
                    "await c.add(10000000000)\n"
                    "await l.reset()\n"
                    "total = total + (await c.state()) + (await l.put(7))\n"
                    "total = total + (await b.move(4)) + (await b.move(1)) + (await b.set(9))\n"
                    "print(total)", 20000003858, 4)

    print("swift frontend tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
