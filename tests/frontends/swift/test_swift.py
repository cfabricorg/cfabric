#!/usr/bin/env python3
"""The Swift frontend, S1: the minimal Int subset lowered directly to IR.

No C emission and no VM: a function is a CFabric core and a local is a flop
slot. Each benchmark kernel under bench/swift is compiled by cfabric and its
printed checksum must match the one swiftc produces and the other hosts agree
on (tools/oracle.py checks that comparison); this test keeps the frontend
itself covered without requiring swiftc.
"""
import argparse
import json
import os
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

from swift_fixtures import fixture_path, load_s2_cases
from swift_testlib import JobPool, TestCache, cached_job

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"
EXPECTED = {"fact": 479001600, "fib": 832040, "gcd": 37476,
            "sumsq": 333833500, "primes": 24133}


def compiler(*args):
    return subprocess.run([str(CFABRIC), *args], capture_output=True, text=True,
                          timeout=180)


def check_swift_files():
    with tempfile.TemporaryDirectory() as tmp:
        library = Path(tmp) / "Index.swift"
        main = Path(tmp) / "main.swift"
        library.write_text("public enum Index { public static func get(_ n: Int) -> Int { return n - 1 } }")
        main.write_text("print(Index.get(43))")
        r = compiler(library, main)
        assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
        contract = Path(tmp) / "Contract.swift"
        library.write_text("struct Chat: Record { let count: Int }")
        contract.write_text("protocol Record { var count: Int { get } }")
        main.write_text("let chat: Record = Chat(count: 7)\nprint(chat.count)")
        for inputs in [(library, contract), (contract, library)]:
            r = compiler(*inputs, main)
            assert r.returncode == 0 and r.stdout == "7\n", (r.stdout, r.stderr)
        r = compiler(library, main)
        assert r.returncode != 0 and f"{library}:1:" in r.stderr and "unknown protocol 'Record'" in r.stderr, r.stderr
        contract.write_text("protocol Record { var title: String { get } }")
        r = compiler(library, contract, main)
        assert r.returncode != 0 and "title" in r.stderr, r.stderr
        library.write_text("""struct Chat: Equatable {
    let agent: Agent?
    var owner: Agent { agent! }
    let count: Int
    func echo(_ value: Agent) -> Agent { value }
    static func select(for agent: Agent) -> Agent { agent }
    init(agent: Agent?, count: Int) { self.agent = agent; self.count = count }
    func size() -> Int { self.count }
}
func agentID(_ agent: Agent) -> Int { agent.id }""")
        contract.write_text("struct Agent: Equatable { let name: String; let id: Int }")
        main.write_text("""let a = Agent(name: "worker", id: 8)
let chat = Chat(agent: a, count: 42)
print(chat.echo(chat.owner).name)
print(agentID(Chat.select(for: a)))
print(chat.size())
print(chat == Chat(agent: nil, count: 42))
""")
        for inputs in [(library, contract), (contract, library)]:
            r = compiler(*inputs, main)
            assert r.returncode == 0 and r.stdout == "worker\n8\n42\nfalse\n", (r.stdout, r.stderr)
        r = compiler(library, main)
        assert r.returncode != 0 and f"{library}:2:" in r.stderr and "unknown type 'Agent'" in r.stderr, r.stderr
        contract.write_text("struct Agent { let chat: Chat }")
        r = compiler(library, contract, main)
        assert r.returncode != 0 and "recursive value layout" in r.stderr, r.stderr
        library.write_text("")
        main.write_text("// diagnostic location\nprint(missing)")
        r = compiler(library, main)
        assert r.returncode != 0 and f"{main}:2:" in r.stderr, r.stderr

        main.write_text("@main enum Main { static func main() async { await CLI.main() } }")
        library.write_text("enum CLI { static let version = 42; static func main() async { await run() } }")
        contract.write_text("extension CLI { static func run() async { print(version) } }")
        for inputs in [(main, library, contract), (contract, library, main)]:
            r = compiler(*inputs)
            assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
        library.write_text("print(1)\n" + library.read_text())
        r = compiler(library, main, contract)
        assert r.returncode != 0 and "top-level code conflicts with @main" in r.stderr, r.stderr


def check_main_attribute():
    r = compiler("--lang=swift", "-e", """@main public struct App {
    static func main(_ x: Int) { print(x) }
    static func main() { print(7) }
}""")
    assert r.returncode == 0 and r.stdout == "7\n", (r.stdout, r.stderr)
    for source in ("@main enum App { case idle }",
                   "@main struct App { static func main(_ x: Int) {} }",
                   "@main enum App { static func main() -> Int { 42 } }",
                   "@main struct App {}\n@main struct Other {}",
                   "@main func run() {}"):
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode != 0 and "@main" in r.stderr, (source, r.stderr)


def check_enum_extensions():
    r = compiler("--lang=swift", "-e", """enum Mode: String { case hello }
extension Mode { func label() -> String { self.rawValue } }
print(Mode.hello.label())""")
    assert r.returncode == 0 and r.stdout == "hello\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "enum Mode { case hello }\nextension Mode { case other }")
    assert r.returncode != 0 and "enum extension" in r.stderr, r.stderr


def check_enum_getters():
    source = """enum Role: String {
    case primary, helper
    var delegated: Bool { self == .helper }
    var id: String { rawValue }
}
extension Role { var title: String { get { delegated ? id : "main" } } }
enum Result {
    case value(Int)
    var number: Int { switch self { case .value(let n): return n } }
}
"""
    r = compiler("--lang=swift", "-e", source + """
print(Role.primary.title)
print(Role.helper.title)
print(Result.value(42).number)""")
    assert r.returncode == 0 and r.stdout == "main\nhelper\n42\n", (r.stdout, r.stderr)
    for bad in ("print(Role.helper.id())", "extension Role { var id: Int { 1 } }",
                "enum E { case a; var stored: Int = 0 }",
                "protocol P { func id() -> Int }\nenum E: P { case a; var id: Int { 1 } }"):
        r = compiler("--lang=swift", "-e", source + bad)
        assert r.returncode != 0 and "swift:" in r.stderr, (bad, r.stderr)


def check_protocol_inheritance():
    r = compiler("--lang=swift", "-e", """struct Chat: Paged { let count: Int; func size() -> Int { self.count + 30 } }
protocol Paged: Stored, Extra { }
protocol Stored: Record, Codable, Sendable {}
protocol Extra: Record {}
protocol Record { var count: Int { get }; func size() -> Int }
let value = Chat(count: 12)
let child: Paged = value
let base: Record = child
print(base.size())
print(child.size())
print(child.count)
""")
    assert r.returncode == 0 and r.stdout == "42\n42\n12\n", (r.stdout, r.stderr)
    for invalid, message in [
        ("protocol A: B {} protocol B: A {}", "inheritance cycle"),
        ("protocol A { var size: Int { get } } protocol B: A {} struct Bad: B {}", "size"),
        ("protocol A { func f() -> Int } protocol B: A { func f() -> Bool }", "conflicting inherited"),
        ("protocol A: Missing {}", "unknown protocol 'Missing'"),
        ("protocol A: Equatable {} class Box {} struct Bad: A { let b: Box }", "cannot synthesize"),
    ]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and message in r.stderr, r.stderr


def check_value_arrays():
    r = compiler("--lang=swift", "-e", """struct Chat: Equatable { let messages: [Message] }
struct Message: Equatable { let title: String; let id: Int }
let a = Message(title: "x", id: 2)
let b = Message(title: "y", id: 7)
let chat = Chat(messages: [a, b])
print(chat.messages[1].title)
print(chat == Chat(messages: [a, b]))
print(chat != Chat(messages: [b, a]))
for msg in chat.messages { print(msg.id) }
let empty = Chat(messages: [])
print(empty.messages.isEmpty)
print(empty.messages == [])
var text = "first"
let names: [String] = [text, "second"]
text = "changed"
print(names[0])
print(names.count)
let flags: [Bool] = [true, false]
print(flags[1])
var xs: [Int] = []
xs.append(3)
print(xs)
print(xs != [])
""")
    assert r.returncode == 0 and r.stdout == "y\ntrue\ntrue\n2\n7\ntrue\ntrue\nfirst\n2\nfalse\n[3]\ntrue\n", (r.stdout, r.stderr)


def check_data_files():
    if sys.platform != "darwin":
        return
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp)
        (path / ".hidden").touch()
        (path / "invalid").write_bytes(bytes.fromhex("c3a9 f09f9880 eda080 e282 41 c080 f4908080 f09080"))
        payload = bytes(range(256)) * 5
        (path / "input").write_bytes(payload)
        source = r"""import Foundation
let url = URL(fileURLWithPath: "ROOT/nested/file")
try! FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
let missing = try? Data(contentsOf: url)
print(missing == nil)
let bytes = try! Data(contentsOf: URL(fileURLWithPath: "ROOT/input"))
let invalid = try! Data(contentsOf: URL(fileURLWithPath: "ROOT/invalid"))
print(String(decoding: invalid, as: UTF8.self) == "é😀����A�������")
let note = URL(fileURLWithPath: "ROOT/note")
let atomic = true
try! "café🌍".write(to: note, atomically: atomic, encoding: .utf8)
let staging = URL(fileURLWithPath: "ROOT/staging")
let copy = URL(fileURLWithPath: "ROOT/copy")
try! bytes.write(to: staging, options: .atomic)
try! FileManager.default.copyItem(at: staging, to: copy)
try! FileManager.default.moveItem(at: copy, to: url)
try! FileManager.default.removeItem(at: staging)
let saved = try! Data(contentsOf: url)
print(saved == bytes)
let names = try! FileManager.default.contentsOfDirectory(atPath: "ROOT")
print(names.contains("input") && names.contains("note") && !names.contains("copy"))
let absent = try? FileManager.default.contentsOfDirectory(atPath: "ROOT/absent")
print(absent == nil)
let root = URL(fileURLWithPath: "ROOT", isDirectory: true)
let urls = try! FileManager.default.contentsOfDirectory(at: root, includingPropertiesForKeys: [.isDirectoryKey], options: [.skipsHiddenFiles])
print(urls.contains(where: { $0.lastPathComponent == "nested" && $0.hasDirectoryPath }))
print(!urls.contains(where: { $0.lastPathComponent == ".hidden" }))
""".replace("ROOT", tmp)
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode == 0 and r.stdout == "true\n" * 7, (r.stdout, r.stderr)
        output = path / "nested/file"
        assert (path / "note").read_text() == "café🌍"
        assert output.read_bytes() == payload
        output.unlink()
        exe = path / "files"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
        assert (path / "note").read_text() == "café🌍"
        assert output.read_bytes() == payload


def check_file_handles():
    if sys.platform != "darwin":
        return
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / "log"
        exe = Path(tmp) / "handles"
        source = r"""import Foundation
struct Log { let handle: FileHandle }
let warning = "warning: 猫\n".utf8
FileHandle.standardError.write(Data(warning))
try FileHandle.standardOutput.write(contentsOf: Data("hello\n".utf8))
let url = URL(fileURLWithPath: "LOG_PATH")
let handle = try FileHandle(forWritingTo: url)
let log = Log(handle: handle)
let size = try log.handle.seekToEnd()
print(size)
try handle.write(contentsOf: Data("✓\n".utf8))
try handle.close()
let replacement = try FileHandle(forWritingTo: url)
let position = try? log.handle.seekToEnd()
print(position == nil)
try replacement.close()
let missing = try? FileHandle(forWritingTo: URL(fileURLWithPath: "LOG_PATH.missing"))
print(missing == nil)
""".replace("LOG_PATH", str(log))
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        for native in (False, True):
            log.write_bytes(b"abc")
            r = (subprocess.run([exe], capture_output=True, text=True, timeout=10)
                 if native else compiler("--lang=swift", "-e", source))
            assert r.returncode == 0 and r.stdout == "hello\n3\ntrue\ntrue\n", (r.stdout, r.stderr)
            assert r.stderr == "warning: 猫\n", r.stderr
            assert log.read_bytes() == "abc✓\n".encode(), log.read_bytes()
    for bad in ('FileHandle.standardError.write("message")', 'FileHandle(forWritingTo: "/tmp")',
                'FileHandle.standardOutput.write(contentsOf: Data("a".utf8))', 'Data("a")'):
        r = compiler("--lang=swift", "-e", "import Foundation\n" + bad)
        assert r.returncode > 0 and "swift:" in r.stderr, (bad, r.stderr)


def check_generic_field_forward_references():
    source = """struct Box<T> { let context: Context?; let value: T }
struct Context { let id: Int }
let a = Box(context: Context(id: 7), value: 42)
let b = Box(context: nil, value: true)
print(a.context!.id)
print(b.context == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\ntrue\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.splitlines()[0])
    assert r.returncode > 0 and "unknown type 'Context'" in r.stderr, r.stderr


def check_nested_actor_entries():
    if sys.platform != "darwin":
        return
    source = """import Foundation
actor Log {
    func record<Value: Encodable>(_ kind: String, value: Value) -> Int {
        let entry = Entry(kind: kind, value: value)
        let data = try! JSONEncoder().encode(entry)
        return data.count
    }
    struct Entry<Value: Encodable>: Encodable {
        let kind: String
        let value: Value
    }
}
struct Entry { let n: Int }
let log = Log()
print(await log.record("test", value: 42))
print(await log.record("log", value: "hi"))
let outside: Log.Entry<Int> = Log.Entry(kind: "ok", value: 1)
print(outside.value)
print(Entry(n: 2).n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "26\n27\n1\n2\n", (r.stdout, r.stderr)
    bad = source.replace("Log.Entry<Int>", "Log.Entry<Entry>")
    r = compiler("--lang=swift", "-e", bad)
    assert r.returncode > 0 and "does not conform to protocol 'Encodable'" in r.stderr, r.stderr


def check_generic_actor_methods():
    identity = """actor Box {
    func get<T>(_ value: T) -> T { value }
}
let box = Box()
print(await box.get(42))
"""
    r = compiler("--lang=swift", "-e", identity)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    if sys.platform != "darwin":
        return
    source = """import Foundation
actor Log {
    func record<Value: Encodable>(
        _ kind: String,
        context: Context? = nil,
        provider: String? = nil,
        attempt: Int? = nil,
        value: Value
    ) -> Int {
        let copy: Value = value
        let data = try! JSONEncoder().encode(copy)
        return kind.count + data.count + (attempt ?? 0)
    }
}
struct Context { let id: Int }
struct Entry: Encodable { let n: Int }
let log = Log()
print(await log.record("a", value: 42))
async let text = log.record("bc", provider: "test", attempt: 3, value: "hello")
async let entry = log.record("", context: Context(id: 1), value: Entry(n: 123))
print(await entry)
print(await text)
print(await log.record("other", value: 7))
"""
    expected = "3\n9\n12\n6\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "generic-actor"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for bad, replacement, error in (
        ("Entry: Encodable", "Entry", "does not conform to protocol 'Encodable'"),
        ("value: 42", "wrong: 42", "expected argument 'value'"),
    ):
        r = compiler("--lang=swift", "-e", source.replace(bad, replacement))
        assert r.returncode > 0 and error in r.stderr, r.stderr


def check_actor_callbacks():
    if sys.platform != "darwin":
        return
    source = """public actor PmaiCommandHost {
  /// Runs one command line — `/set effort high`, `/mcp list` — and returns
  /// what it printed, the way the person would have seen it.
  public typealias Runner = @Sendable (String) async throws -> String

  public static let shared = PmaiCommandHost()

  private var runner: Runner?

  public init() {}
  public func count(_ n: Int) -> Int { return n }

  /// The host's runner, or nil to take the tools out of service — used when a
  /// REPL ends so nothing keeps its commands alive afterwards.
  public func install(runner: Runner?) {
    self.runner = runner
  }

  public func run(_ command: String) async throws -> String {
    guard let runner else { throw CancellationError() }
    return try await runner(command)
  }
}
func echo(_ text: String) async throws -> String { return text + "!" }
let h = PmaiCommandHost.shared
await h.install(runner: echo)
async let pending = h.count(42)
print(try! await h.run("hello"))
print(await pending)
await h.install(runner: nil)
let result = try? await h.run("fail")
print(result ?? "missing")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "hello!\n42\nmissing\n", (r.stdout, r.stderr)
    for invalid in (source.replace("try! await h.run", "await h.run"),
                    source.replace("runner: echo", "runner: 3")):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_shared_actor():
    source = """actor Counter {
    static let shared = Counter()
    static let unused = Counter()
    var count: Int
    init() { self.count = 0; print(100) }
    func add(_ n: Int) -> Int { self.count = self.count + n; return self.count }
}
print(1)
print(await Counter.shared.add(40))
let other = Counter()
print(await other.add(7))
print(await Counter.shared.add(2))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n100\n40\n100\n7\n42\n", (r.stdout, r.stderr)
    for invalid in (source.replace("let unused", "let shared"),
                    source.replace("init()", "init(_ n: Int)"),
                    source.replace("Counter.shared.add", "Counter.missing.add")):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_explicit_existentials():
    source = """struct Timeout: Error { let underlying: any Error }
protocol Named { func name() -> String }
struct Cause: Error, Named {
    func name() -> String { "timeout" }
}
struct Box { let value: any Named }
func describe(_ item: any Named) -> String { item.name() }
func erase(_ value: any Error) -> any Error { value }
let failure = Timeout(underlying: Cause())
let copy: any Error = erase(failure.underlying)
print(describe(Box(value: Cause()).value))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "timeout\n", (r.stdout, r.stderr)
    for bad, error in [
        ("let n: any Int = 1", "requires a protocol"),
        ("struct Value {}\nlet x: any Error = Value()", "does not conform"),
    ]:
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_nonisolated_class_fields():
    source = """import Foundation
final class Signal: @unchecked Sendable {
    private let lock = NSLock()
    private var generation = 0
    var revision: Int { lock.withLock { generation } }
    func notify() { lock.withLock { generation += 1 } }
}
actor Budget {
    static let shared = Budget()
    nonisolated let changes = Signal()
    func record() -> Int {
        changes.notify()
        return self.changes.revision
    }
}
let a = Budget()
let b = Budget()
let alias = a
alias.changes.notify()
print(await a.record(), b.changes.revision)
print(alias.changes.revision, await b.record())
Budget.shared.changes.notify()
print(Budget.shared.changes.revision, a.changes.revision)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 0\n2 1\n1 2\n", (r.stdout, r.stderr)
    for before, after, error in [
        ("nonisolated let", "nonisolated var", "require let"),
        (": @unchecked Sendable", "", "Sendable class"),
        ("changes.notify()", "self.changes = Signal()", "cannot assign to nonisolated let"),
    ]:
        r = compiler("--lang=swift", "-e", source.replace(before, after, 1))
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_actor_enum_results():
    source = """enum Stop {
    case modelTurns(limit: Int)
    case time(limitSeconds: Int)
}
actor Budget {
    var count = 0
    func claim() -> Stop? {
        if count >= 2 { return .modelTurns(limit: count) }
        self.count = self.count + 1
        return nil
    }
    func allowed() -> Bool { count < 2 }
}
let a = Budget()
print(await a.allowed())
print(await a.claim() == nil, await a.claim() == nil)
if let stop = await a.claim() {
    switch stop {
    case .modelTurns(let n): print(n)
    case .time(let n): print(n + 10)
    }
}
print(await a.allowed())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue true\n2\nfalse\n", (r.stdout, r.stderr)


def check_value_array_append():
    source = """struct Call { let id: Int; let amount: Int }
actor Log {
    private var calls: [Call] = []
    func add(_ call: Call) -> Int {
        let before = calls
        calls.append(call)
        return before.count * 100 + self.calls[0].id + calls[calls.count - 1].amount
    }
}
let a = Log()
let b = Log()
print(await a.add(Call(id: 1, amount: 5)), await a.add(Call(id: 2, amount: 7)), await b.add(Call(id: 4, amount: 5)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "6 108 9\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("private var", "private let"))
    assert r.returncode != 0 and "append requires" in r.stderr, r.stderr
    source = """var names: [String] = []
var x = "abc"
names.append(x)
let old = names
x = "xyz"
names.append(x)
print(old.count, old[0], names[1])"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 abc xyz\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("var names", "let names"))
    assert r.returncode != 0 and "append requires" in r.stderr, r.stderr


def check_actor_events():
    source = """struct Call { let id: Int; let info: Detail }
enum Event { case started(Int, Call); case done(Int) }
actor Log {
    private var calls: [Call] = []
    func record(_ event: Event) -> Int {
        switch event {
        case .started(_, let call): calls.append(call)
        case .done(let n): return n
        }
        return calls[0].id + calls.count
    }
}
struct Detail { let priority: Int }
let a = Log()
print(await a.record(Event.started(1, Call(id: 7, info: Detail(priority: 1)))), await a.record(Event.done(20)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "8 20\n", (r.stdout, r.stderr)
    bad = """final class Ref { var x = 1 }
enum Event { case item(Ref) }
actor Log { func record(_ e: Event) -> Int { return 1 } }
let log = Log()
print(await log.record(Event.item(Ref())))"""
    r = compiler("--lang=swift", "-e", bad)
    assert r.returncode != 0 and "unsupported actor enum argument payload" in r.stderr, r.stderr


def check_actor_capacity():
    source = "\n".join(f"actor A{i} {{ func id() -> Int {{ {i} }} }}" for i in range(32))
    r = compiler("--lang=swift", "-e", source + "\nlet a = A31()\nprint(await a.id())")
    assert r.returncode == 0 and r.stdout == "31\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "\nactor Extra {}")
    assert r.returncode != 0 and "at most 32 actors" in r.stderr, r.stderr


def check_actor_registry():
    source = """actor Registry {
    var providers: [String: any Provider] = [:]
    func install(_ n: Int) { self.providers["x"] = Demo(code: n) }
    func remove() { providers["x"] = nil }
    func read() -> Int {
        guard let p = providers["x"] else { return 0 }
        return p.value()
    }
}
protocol Provider: Sendable { func value() -> Int }
struct Demo: Provider {
    let code: Int
    func value() -> Int { code }
}
let r = Registry()
print(await r.read())
await r.install(17)
print(await r.read())
await r.remove()
print(await r.read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n17\n0\n", (r.stdout, r.stderr)
    for bad, error in [
        ("struct Box { let value: any Absent }", "unknown protocol"),
        ("struct Box { let value: any Item }; protocol Item { associatedtype Value }", "associated types"),
        (source.replace("var providers", "let providers"), "dictionary mutation requires a variable"),
    ]:
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_actor_init_defaults():
    source = """actor Index {
    static let shared = Index()
    private let capacity: Int
    init(capacity: Int = 32_000_000) { self.capacity = capacity }
    func limit() -> Int { capacity }
}
func offset(_ n: Int = -4, positive: Bool = false) -> Int { positive ? -n : n }
let a = Index()
let b = Index(capacity: 9)
print(await a.limit(), await b.limit(), await Index.shared.limit(), offset(), offset(positive: true))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "32000000 9 32000000 -4 4\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace(" = 32_000_000", ""))
    assert r.returncode != 0 and "zero-argument init" in r.stderr, r.stderr


def check_actor_children():
    source = """actor Runtime {
    static let shared = Runtime()
    let sources = Sources()
}
actor Sources {
    let index: Index = Index()
}
actor Index {
    var count: Int
    init(capacity: Int = 32_000_000) { self.count = capacity }
    func add(_ n: Int) -> Int { self.count = count + n; return count }
}
let separate = Index(capacity: 3)
let a = Runtime()
let b = Runtime.shared
let alias = a.sources.index
print(await alias.add(4), await b.sources.index.add(2))
print(await a.sources.index.add(1), await separate.add(6))
print(await Runtime.shared.sources.index.add(1), await Runtime.shared.sources.index.add(1))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "32000004 32000002\n32000005 9\n32000003 32000004\n", (r.stdout, r.stderr)
    for bad, error in [
        ("actor A { let b = B() }; actor B { let a = A() }", "recursive actor field"),
        ("actor A { let b = B() }; actor B { init(_ n: Int) {} }", "zero-argument init"),
        ("actor A { let b = Missing() }", "expected a child actor"),
        ("actor A { let b = B() }; actor B { init() throws {} }", "nonthrowing"),
        (source.replace("let b = Runtime.shared", "let b = Runtime()"), "at most 8 actor instances"),
    ]:
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_nested_actor_types():
    source = """actor Runtime {
    struct PID { let id: Int; func number() -> Int { id } }
    final class Family {
        let root: PID
        init(root: PID) { self.root = root }
        func read() -> Int { root.number() }
    }
    func make(_ n: Int) -> Int { Family(root: PID(id: n)).read() }
}
struct PID { let other: Int }
let value: Runtime.Family = Runtime.Family(root: Runtime.PID(id: 12))
let runtime = Runtime()
print(value.read(), await runtime.make(17))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "12 17\n", (r.stdout, r.stderr)
    source = """actor A {
    final class Box<T> { var v: T; init(_ n: T) { self.v = n } }
}
let b = A.Box(8)
print(b.v)"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "8\n", (r.stdout, r.stderr)


def check_deferred_reference_collections():
    source = """actor Runtime {
    final class Family {
        var failures: [Key: Failure] = [:]
        func save(_ n: Int) -> Int {
            failures[Key(id: 1)] = Failure(code: n)
            return failures[Key(id: 1)]!.code
        }
    }
    var entries: [Key: Failure] = [:]
    func record(_ n: Int) -> Int {
        entries[Key(id: n)] = Failure(code: n)
        return entries[Key(id: n)]!.code
    }
}
struct Key: Hashable { let id: Int }
struct Failure { let code: Int }
let value = Runtime.Family()
let runtime = Runtime()
print(value.save(7), await runtime.record(23))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7 23\n", (r.stdout, r.stderr)
    for before, after, error in [
        ("struct Failure", "struct Missing", "unknown type 'Failure'"),
        ("struct Key: Hashable", "struct Key", "unsupported dictionary key"),
        ("entries: [Key: Failure] = [:]", "entries: [Key: Failure] = []", "initializer type mismatch"),
    ]:
        r = compiler("--lang=swift", "-e", source.replace(before, after))
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_set_mutations():
    source = """struct PID: Hashable { let id: Int }
actor Runtime {
    var hurried: Set<PID> = []
    func hurry(_ n: Int) -> Bool { hurried.insert(PID(id: n)).inserted }
    func clear(_ n: Int) -> Int {
        if let prior = self.hurried.remove(PID(id: n)) { return prior.id }
        return -1
    }
}
let r = Runtime()
print(await r.hurry(7), await r.hurry(7), await r.hurry(8))
print(await r.clear(7), await r.clear(7), await r.clear(8))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false true\n7 -1 8\n", (r.stdout, r.stderr)
    local = """var names: Set<String> = []
var value = "abc"
let added = names.insert(value)
let old = names
value = "changed"
print(added.inserted, added.memberAfterInsert, names.insert("abc").inserted)
print(names.remove("abc") ?? "nil", names.count, old.contains("abc"))
"""
    r = compiler("--lang=swift", "-e", local)
    assert r.returncode == 0 and r.stdout == "true abc false\nabc 0 true\n", (r.stdout, r.stderr)
    for bad in [local.replace("var names", "let names"), source.replace("var hurried", "let hurried")]:
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and "Set mutation requires" in r.stderr, r.stderr


def check_wide_actor():
    constants = " ".join(f"static let n{i} = {i};" for i in range(32))
    source = "actor Catalog {}\nextension Catalog { " + constants + """
    struct Item { let id: Int }
    static func last() -> Int { Item(id: n31).id }
}
print(Catalog.last())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "31\n", (r.stdout, r.stderr)

    fields = "".join(f"    var f{i} = {i}\n" for i in range(64))
    source = "actor Wide {\n" + fields + """    func tick() -> Int {
        f63 += 1
        self.f32 = self.f32 + 2
        return f0 + f32 + f63
    }
}
let left = Wide()
let right = Wide()
print(await left.tick(), await left.tick(), await right.tick())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "98 101 98\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "actor Wide {\n" + fields + "var extra = 1 }")
    assert r.returncode != 0 and "too many fields" in r.stderr, r.stderr


def check_optional_actor_caches():
    source = """actor Cache {
    var entries: [Item]?
    var state: (item: Item, stamp: Int)?
    func read() -> Int {
        guard let current = state else { return -1 }
        return current.item.id + current.stamp
    }
    func update(_ n: Int) { state = (item: Item(id: n), stamp: 10) }
    func empty() -> Bool { entries == nil }
}
struct Item { let id: Int }
let c = Cache()
print(await c.empty(), await c.read())
await c.update(7)
print(await c.read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true -1\n17\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("var entries:", "let entries:"))
    assert r.returncode != 0 and "requires an explicit init" in r.stderr, r.stderr


def check_actor_struct_defaults():
    source = """actor Runtime {
    var internetAccess = InternetAccessPolicy()
    func disable() { self.internetAccess.available = false }
    func online() -> Bool { internetAccess.available }
}
struct InternetAccessPolicy {
    var airplane: Bool
    var available: Bool
    init(airplane: Bool = false, available: Bool = true) {
        self.airplane = airplane
        self.available = available
    }
}
let a = Runtime()
let b = Runtime()
print(await a.online())
await a.disable()
print(await a.online(), await b.online())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse true\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("available: Bool = true", "available: Bool"))
    assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_actor_optional_strings():
    source = """actor Template {
    var brief: String?
    var previous: String??
    func update(_ text: String) {
        self.previous = .some(brief)
        self.brief = text
    }
    func reset() { self.brief = nil }
    func read() -> String { brief ?? "empty" }
    func last() -> String { (previous ?? nil) ?? "none" }
}
let t = Template()
print(await t.read())
await t.update("one")
print(await t.last())
await t.update("two")
print(await t.read(), await t.last())
await t.reset()
print(await t.read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "empty\nnone\ntwo one\nempty\n", (r.stdout, r.stderr)


def check_actor_enum_defaults():
    source = """actor Runtime {
    var strategy: SubagentStrategy = .balanced
    func name() -> String { strategy.rawValue }
    func change() { self.strategy = SubagentStrategy.parallel }
}
enum SubagentStrategy: String, Codable, Sendable {
    case parallel, balanced
}
let r = Runtime()
print(await r.name())
await r.change()
print(await r.name())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "balanced\nparallel\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace(".balanced", ".missing"))
    assert r.returncode != 0 and "no case 'missing'" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", "actor A { var e: E = .item }; enum E { case item(Int) }")
    assert r.returncode != 0 and "requires a payload" in r.stderr, r.stderr

def check_actor_optional_models():
    source = """actor Runtime {
    var usage: UsageStore?
    var status: StatusStore?
    var settings: Settings?
    func empty() -> Bool { usage == nil && status == nil && settings == nil }
    func configure() { self.settings = Settings(count: 9) }
    func count() -> Int {
        if let value = settings { return value.count }
        return 0
    }
}
actor UsageStore { var total = 0 }
final class StatusStore: @unchecked Sendable { var active = true }
struct Settings { var count: Int }
let r = Runtime()
print(await r.empty(), await r.count())
await r.configure()
print(await r.empty(), await r.count())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 0\nfalse 9\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("usage: UsageStore?", "usage: Missing?"))
    assert r.returncode != 0 and "unknown type 'Missing'" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", "actor A { let value: B? }; struct B { var n: Int }")
    assert r.returncode != 0 and "requires an explicit init" in r.stderr, r.stderr

def check_late_signal():
    source = """actor Runtime {
    nonisolated let history: History = History()
    func read() -> Int { history.count }
}
final class History: @unchecked Sendable { var count = 4 }
let r = Runtime()
print(r.history.count, await r.read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 4\n", (r.stdout, r.stderr)


def check_actor_inputs():
    source = """final class Signal: @unchecked Sendable { var count = 8 }
actor Supervisor { nonisolated let signal = Signal() }
actor Runtime {
    var count = 0
    init(supervisor: Supervisor, paused: Bool = false) {
        if paused { self.count = 1 } else { self.count = supervisor.signal.count }
    }
    func read() -> Int { count }
}
let s = Supervisor()
let a = Runtime(supervisor: s)
let b = Runtime(supervisor: s, paused: true)
print(await a.read(), await b.read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "8 1\n", (r.stdout, r.stderr)


def check_shared_handle():
    source = """actor Supervisor {
    var count = 0
    func tick() -> Int { self.count = count + 1; return count }
}
actor Runtime {
    nonisolated let supervisor: Supervisor
    init(supervisor: Supervisor) { self.supervisor = supervisor }
}
let s = Supervisor()
let a = Runtime(supervisor: s)
let b = Runtime(supervisor: s)
let x = a.supervisor
let y = b.supervisor
print(await x.tick(), await y.tick(), await s.tick())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 2 3\n", (r.stdout, r.stderr)
    for assignment, error in [("", "uninitialized"), ("self.supervisor = supervisor; self.supervisor = supervisor", "cannot assign"), ("self.supervisor = self.supervisor", "before initialization")]:
        r = compiler("--lang=swift", "-e", source.replace("self.supervisor = supervisor", assignment))
        assert r.returncode != 0 and error in r.stderr, r.stderr

def check_late_supervisor():
    source = """actor Runtime {
    nonisolated let supervisor: Supervisor
    init(supervisor: Supervisor) { self.supervisor = supervisor }
}
actor Supervisor {
    var count = 0
    func tick() -> Int { self.count = count + 1; return count }
}
let s = Supervisor()
let a = Runtime(supervisor: s)
let b = Runtime(supervisor: s)
let x = a.supervisor
let y = b.supervisor
print(await x.tick(), await y.tick(), await s.tick())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 2 3\n", (r.stdout, r.stderr)


def check_actor_protocol_input():
    source = """protocol ApprovalHandler: Sendable { func approve() -> Bool }
struct Deny: ApprovalHandler {
    var allowed: Bool = false
    func approve() -> Bool { allowed }
}
actor Runtime {
    let handler: any ApprovalHandler
    init(handler: any ApprovalHandler) { self.handler = handler }
    func check() -> Bool { handler.approve() }
}
let r = Runtime(handler: Deny(allowed: true))
print(await r.check())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("ApprovalHandler: Sendable", "ApprovalHandler"))
    assert r.returncode != 0 and "must inherit Sendable" in r.stderr, r.stderr

def check_approval_default():
    source = """protocol ApprovalHandler: Sendable { func approve() -> Bool }
struct Deny: ApprovalHandler {
    var allowed: Bool = false
    func approve() -> Bool { allowed }
}
actor Runtime {
    let handler: any ApprovalHandler
    init(handler: any ApprovalHandler = Deny()) { self.handler = handler }
    func check() -> Bool { handler.approve() }
}
let a = Runtime()
let b = Runtime(handler: Deny(allowed: true))
print(await a.check(), await b.check())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false true\n", (r.stdout, r.stderr)


def check_supervisor_default():
    source = """actor Runtime {
    nonisolated let supervisor: Supervisor
    init(supervisor: Supervisor = Supervisor()) { self.supervisor = supervisor }
}
actor Supervisor {
    var count = 0
    func tick() -> Int { self.count = count + 1; return count }
}
let s = Supervisor()
let a = Runtime()
let b = Runtime()
let c = Runtime(supervisor: s)
let x = a.supervisor
let y = b.supervisor
let z = c.supervisor
print(await x.tick(), await y.tick(), await z.tick(), await s.tick())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 1 1 2\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "actor A { init(a: A = A()) {} }")
    assert r.returncode != 0 and "recursive actor default" in r.stderr, r.stderr

def check_runtime_labels():
    source = """protocol ApprovalHandler: Sendable { func approve() -> Bool }
struct Deny: ApprovalHandler {
    var allowed: Bool = false
    func approve() -> Bool { allowed }
}
actor Runtime {
    let handler: any ApprovalHandler
    nonisolated let supervisor: Supervisor
    let paused: Bool
    init(handler: any ApprovalHandler = Deny(), supervisor: Supervisor = Supervisor(), paused: Bool = false) {
        self.handler = handler
        self.supervisor = supervisor
        self.paused = paused
    }
    func check() -> Bool { paused || handler.approve() }
}
actor Supervisor {
    var count = 0
    func tick() -> Int { self.count = count + 1; return count }
}
let s = Supervisor()
let a = Runtime(supervisor: s)
let b = Runtime(paused: true)
let c = Runtime(handler: Deny(allowed: true), supervisor: s)
let x = a.supervisor
let y = b.supervisor
let z = c.supervisor
print(await a.check(), await b.check(), await c.check())
print(await x.tick(), await y.tick(), await z.tick())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false true true\n1 1 2\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("Runtime(paused: true)", "Runtime(unknown: true)"))
    assert r.returncode != 0 and "unexpected actor initializer argument" in r.stderr, r.stderr

def check_shared_capacity():
    source = """actor Runtime {
    nonisolated let supervisor: Supervisor
    init(supervisor: Supervisor = Supervisor()) { self.supervisor = supervisor }
}
actor Supervisor {
    var count = 0
    func tick() -> Int { self.count = count + 1; return count }
}
let s = Supervisor()
let a = Runtime(supervisor: s)
let b = Runtime(supervisor: s)
let c = Runtime(supervisor: s)
let d = Runtime(supervisor: s)
let x = a.supervisor
let y = d.supervisor
print(await x.tick(), await y.tick(), await s.tick())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 2 3\n", (r.stdout, r.stderr)


def check_actor_noop():
    if sys.platform != "darwin":
        return
    source = """typealias Handler = @Sendable (Int) async -> Void
actor Runtime {
    func run(_ value: Int, emit: @escaping Handler = { _ in }) async -> Int {
        await emit(value)
        return value + 1
    }
}
func observe(_ n: Int) async { print(n) }
let r = Runtime()
print(await r.run(7))
print(await r.run(9, emit: observe))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "8\n9\n10\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("{ _ in }", "{ _ in print(1) }"))
    assert r.returncode != 0 and "swift:" in r.stderr, r.stderr

def check_actor_messages():
    source = """struct Message: Sendable { var text: String }
actor Runtime {
    func count(_ messages: [Message]) -> Int { messages.count }
    func first(_ messages: [Message]) -> String { messages[0].text }
}
let r = Runtime()
let messages: [Message] = [Message(text: "hello"), Message(text: "world")]
print(await r.count(messages), await r.first(messages))
print(await r.count([]))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 hello\n0\n", (r.stdout, r.stderr)


def check_actor_late_result():
    source = """struct Result: Sendable { let model: Model }
actor Runtime {
    func run() async -> Result { Result(model: Model(id: 7)) }
}
struct Model: Sendable { let id: Int }
let r = Runtime()
let result = await r.run()
print(result.model.id)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n", (r.stdout, r.stderr)


def check_actor_string_defaults():
    source = """actor Runtime {
    func allocateProcess(agentID: String, task: String = "") -> String { agentID + task }
}
func status(_ label: String = "ready") -> String { label }
let r = Runtime()
print(await r.allocateProcess(agentID: "a"), await r.allocateProcess(agentID: "b", task: "2"), status())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a b2 ready\n", (r.stdout, r.stderr)


def check_actor_overloads():
    source = """actor Runtime {
    func run(agent: Int) -> Int { agent + 10 }
    func run(_ value: Int, extra: Int = 1) -> Int { value + extra }
    func run(_ name: String) -> String { name + "!" }
}
let r = Runtime()
print(await r.run(agent: 5), await r.run(7), await r.run("a"))
async let n = r.run(4, extra: 5)
print(await n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "15 8 a!\n9\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("run(agent: Int)", "run(_ agent: String)"))
    assert r.returncode != 0 and "duplicate actor method" in r.stderr, r.stderr

def check_actor_controls():
    source = """import Foundation
struct PID: Sendable { let value: Int }
actor Runtime {
    func run(_ n: Int, process: PID? = nil, pause: Bool = false, parent: UUID? = nil) -> Int {
        if pause { return -1 }
        if let process { return process.value }
        if parent != nil { return 0 }
        return n
    }
}
let r = Runtime()
let id = UUID()
print(await r.run(7), await r.run(7, process: PID(value: 4)), await r.run(7, pause: true), await r.run(7, parent: id))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7 4 -1 0\n", (r.stdout, r.stderr)


def check_actor_late_method():
    source = """actor Runtime {
    func run(_ value: Int, derived: Derived? = nil, extra: Int) -> Result {
        if let model = derived { return Result(count: model.count + extra) }
        return Result(count: value + extra)
    }
}
struct Derived: Sendable { let count: Int }
struct Result: Sendable { let count: Int }
let r = Runtime()
let a = await r.run(2, extra: 3)
let b = await r.run(0, derived: Derived(count: 7), extra: 2)
print(a.count, b.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5 9\n", (r.stdout, r.stderr)


def check_actor_static_members():
    source = """actor Runtime {
    static let shared = Runtime()
    static let maximum = 3
    static let prompt = "limit"
    static func remaining(_ n: Int) -> Int { maximum - n }
    func label() -> String { Runtime.prompt }
}
print(Runtime.remaining(1), Runtime.maximum, await Runtime.shared.label())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 3 limit\n", (r.stdout, r.stderr)


def check_many_actor_methods():
    methods = "".join(f"func m{i}() -> Int {{ {i} }}\n" for i in range(192))
    source = "actor Supervisor { " + methods + """}
let supervisor = Supervisor()
print(await supervisor.m0(), await supervisor.m191())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 191\n", (r.stdout, r.stderr)


def check_inout_callback():
    if sys.platform != "darwin":
        return
    source = """struct List { var count: Int }
func increment(_ list: inout List) throws -> Int {
    list.count = list.count + 1
    return list.count
}
func update(_ edit: @Sendable (inout List) throws -> Int) throws -> Int {
    var list = List(count: 4)
    let result = try edit(&list)
    return list.count + result
}
let n = try? update(increment)
print(n ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "10\n", (r.stdout, r.stderr)
    for bad in (source.replace("&list", "list"), source.replace("var list", "let list")):
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr

def check_generic_edit():
    if sys.platform != "darwin":
        return
    source = """struct List: Sendable { var count: Int }
func increment(_ list: inout List) throws -> Int {
    list.count = list.count + 1
    return list.count
}
struct Store {
    static func update<Result: Sendable>(_ edit: @Sendable (inout List) throws -> Result) async throws -> Result {
        var list = List(count: 4)
        return try edit(&list)
    }
}
let n = try? await Store.update(increment)
print(n ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5\n", (r.stdout, r.stderr)


def check_static_array_map():
    source = """enum Tools {
    static let definitions: [Definition] = [Definition(name: "a", cost: 1), Definition(name: "b", cost: 3)]
    static let scoped = definitions.map { definition in
        var definition = definition
        definition.cost = definition.cost + 2
        return definition
    }
    static let names: [String] = scoped.map { item in item.name + "!" }
}
struct Definition: Sendable { var name: String; var cost: Int }
print(Tools.scoped[1].cost, Tools.definitions[1].cost)
print(Tools.names[0], Tools.names[1], Tools.scoped[0].cost)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5 3\na! b! 3\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("definitions.map", "missing.map"))
    assert r.returncode != 0 and "unknown static constant" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", source.replace("names: [String]", "names: [Bool]"))
    assert r.returncode != 0 and "swift:" in r.stderr, r.stderr

def check_nonisolated_static():
    source = """actor UsageStore {
    nonisolated static func persist(counts: [String: Int], recent: [String]) throws -> Int {
        return (counts["read"] ?? 0) + recent.count
    }
}
let count = try? UsageStore.persist(counts: ["read": 2], recent: ["a", "b"])
print(count ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\n", (r.stdout, r.stderr)


def check_struct_subscript():
    source = """struct Transcript {
    var messages: [Message]
    public subscript(index: Int) -> Message { messages[index] }
}
struct Message { var text: String }
let t = Transcript(messages: [Message(text: "first"), Message(text: "second")])
print(t[1].text, t[0].text)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "second first\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("let t =", "var t =") + "t[0] = t[1]")
    assert r.returncode != 0 and "read-only subscript" in r.stderr, r.stderr

def check_nested_turns():
    source = """struct Message { var text: String }
struct Conversation { var history: [[Message]] = [] }
var turns: [[Message]] = [[], [Message(text: "first")]]
let before = turns
turns[turns.count - 1].append(Message(text: "next"))
turns[0].append(Message(text: "start"))
turns.append([Message(text: "last")])
print(before.count, before[0].count, before[1].count)
print(turns.count, turns[0][0].text, turns[1][1].text, turns[2][0].text)
print(Conversation().history.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 0 1\n3 start next last\n0\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("var turns:", "let turns:"))
    assert r.returncode != 0 and "mutable array" in r.stderr, r.stderr

def check_authorization_status():
    if sys.platform != "darwin":
        return
    source = """#if canImport(UserNotifications)
import UserNotifications
import UserNotifications
func available(_ status: UNAuthorizationStatus) -> Bool {
    status == .authorized || status == .provisional
}
print(UNAuthorizationStatus.notDetermined.rawValue, UNAuthorizationStatus.denied.rawValue)
print(UNAuthorizationStatus.authorized.rawValue, UNAuthorizationStatus.provisional.rawValue)
print(available(.denied), available(.authorized), available(.provisional))
#endif
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 1\n2 3\nfalse true true\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace(".notDetermined", ".ephemeral"))
    assert r.returncode != 0 and "no case" in r.stderr, r.stderr

def check_main_actor_class():
    source = """@MainActor
public final class Alerts {
    nonisolated private static let prefix = "pmai.reminder."
    var count = 0
    nonisolated public static func owns(_ identifier: String) -> Bool {
        identifier.hasPrefix(prefix)
    }
    func record() { self.count = count + 1 }
}
func owns(_ id: String) -> Bool { Alerts.owns(id) }
let alerts = Alerts()
alerts.record()
print(alerts.count, owns("pmai.reminder.1"), owns("test"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 true false\n", (r.stdout, r.stderr)
    for bad in ("func read(_ a: Alerts) -> Int { a.count }", "func write(_ a: Alerts) { a.count = 2 }", "func make() { let a = Alerts() }"):
        r = compiler("--lang=swift", "-e", source + bad)
        assert r.returncode != 0 and "requires main actor isolation" in r.stderr, r.stderr

def check_notification_bridge():
    if sys.platform != "darwin":
        return
    # A process-local test double avoids touching the system notification center.
    with tempfile.TemporaryDirectory() as tmp:
        swift = Path(tmp) / "main.swift"
        bridge = Path(tmp) / "center.c"
        exe = Path(tmp) / "app"
        swift.write_text(r"""import Foundation
import UserNotifications
@_extern(c) func testCenter() -> UNUserNotificationCenter
@_extern(c) func testDefaults() -> UserDefaults
let center = testCenter()
print(center.supportsContentExtensions)
let yes = try! await center.requestAuthorization(options: [.alert, .sound])
let no = try! await center.requestAuthorization(options: [.badge])
let failure = try? await center.requestAuthorization(options: [])
print(yes, no, failure == nil)
let status = await center.notificationSettings().authorizationStatus
print(status == .authorized)
let defaults = testDefaults()
let missing = defaults.dictionary(forKey: "test") as? [String: Double]
print(missing == nil)
let dates: [String: Double] = ["A": 1.5, "B": 2.75]
defaults.set(dates, forKey: "test")
let saved = defaults.dictionary(forKey: "test") as? [String: Double] ?? [:]
print(saved.count, saved["B"] == 2.75)
let wrong = defaults.dictionary(forKey: "test") as? [String: String]
print(wrong == nil)
let pending = await center.pendingNotificationRequests().filter { $0.identifier == "sample" }
let delivered = await center.deliveredNotifications().map(\.request)
print(pending.count, delivered[0].content.title, pending[0].content.userInfo.count)
print(pending[0].content.userInfo["B"] as? Double == 2.75)
center.removePendingNotificationRequests(withIdentifiers: pending.map(\.identifier))
center.removeDeliveredNotifications(withIdentifiers: [])
@_extern(c) func removed() -> Int
print(removed())
let content = UNMutableNotificationContent()
content.title = "Hi"
content.threadIdentifier = "test"
content.userInfo = ["due": 2.5, "alert": "alarm"]
content.sound = .default
var calendar = Calendar(identifier: .gregorian)
calendar.timeZone = TimeZone(secondsFromGMT: 3600)!
let earlier = calendar
calendar.timeZone = TimeZone(secondsFromGMT: 0)!
let date = Date(timeIntervalSince1970: 12345.0)
print(earlier.component(.hour, from: date), calendar.component(.hour, from: date))
let components = calendar.dateComponents([.calendar, .timeZone, .year, .month, .day, .hour, .minute, .second], from: date)
let trigger: UNNotificationTrigger?
if calendar.component(.hour, from: date) == 3 {
    trigger = UNCalendarNotificationTrigger(dateMatching: components, repeats: false)
} else { trigger = nil }
print(trigger != nil)
try! await center.add(.init(identifier: "first", content: content, trigger: trigger))
let failed = try? await center.add(.init(identifier: "second", content: content, trigger: nil))
print(failed == nil)
""")
        bridge.write_text(r"""extern void *objc_getClass(const char *);
extern void *objc_allocateClassPair(void *, const char *, unsigned long);
extern void objc_registerClassPair(void *);
extern void *class_createInstance(void *, unsigned long);
extern int class_addMethod(void *, void *, void *, const char *);
extern void *sel_registerName(const char *);
extern void *_Block_copy(void *);
extern void _Block_release(void *);
struct Completion { void *isa; long flags; void (*invoke)(void *, int, void *); };
extern void *dispatch_get_global_queue(long, unsigned long);
extern void dispatch_async_f(void *, void *, void (*)(void *));
static void grant(void *opaque) {
    struct Completion *block = opaque;
    block->invoke(block, 1, (void *)0);
    _Block_release(block);
}
static void request(void *self, void *cmd, long options, void *handler) {
    struct Completion *block = _Block_copy(handler);
    if (options == 6) {
        dispatch_async_f(dispatch_get_global_queue(0, 0), block, grant);
        return;
    }
    block->invoke(block, 0, options == 0 ? self : (void *)0);
    _Block_release(block);
}
struct Reply { void *isa; long flags; void (*invoke)(void *, void *); };
static void settings(void *self, void *cmd, struct Reply *reply) { reply->invoke(reply, self); }
static long status(void *self, void *cmd) { return 2; }
extern void *objc_retain(void *);
extern void objc_release(void *);
static void *stored;
static void store(void *self, void *cmd, void *dict, void *key) {
    objc_release(stored);
    stored = objc_retain(dict);
}
static void *load(void *self, void *cmd, void *key) { return stored; }
void *testDefaults(void) {
    void *cls = objc_allocateClassPair(objc_getClass("NSObject"), "CFTestPreferences", 0);
    class_addMethod(cls, sel_registerName("setObject:forKey:"), (void *)store, "v@:@@");
    class_addMethod(cls, sel_registerName("dictionaryForKey:"), (void *)load, "@@:@");
    objc_registerClassPair(cls);
    return class_createInstance(cls, 0);
}
extern void *objc_msgSend(void *, void *, void *);
static void list(void *self, void *cmd, struct Reply *reply) {
    void *array = objc_msgSend(objc_getClass("NSArray"), sel_registerName("arrayWithObject:"), self);
    reply->invoke(reply, array);
}
static void *sample(void *self, void *cmd) {
    return objc_msgSend(objc_getClass("NSString"), sel_registerName("stringWithUTF8String:"), "sample");
}
static void *identity(void *self, void *cmd) { return self; }
static void *info(void *self, void *cmd) { return stored; }
static long removals;
long removed(void) { return removals; }
static void removeIDs(void *self, void *cmd, void *ids) {
    long count = (long)objc_msgSend(ids, sel_registerName("count"), (void *)0);
    removals = removals * 10 + count + 1;
}
static void add(void *self, void *cmd, void *request, struct Reply *reply) {
    void *trigger = objc_msgSend(request, sel_registerName("trigger"), (void *)0);
    void *content = objc_msgSend(request, sel_registerName("content"), (void *)0);
    void *dict = objc_msgSend(content, sel_registerName("userInfo"), (void *)0);
    long count = (long)objc_msgSend(dict, sel_registerName("count"), (void *)0);
    reply->invoke(reply, trigger && count == 2 ? (void *)0 : self);
}
static int supported(void *self, void *cmd) { return 1; }
void *testCenter(void) {
    void *cls = objc_allocateClassPair(objc_getClass("NSObject"), "CFTestCenter", 0);
    class_addMethod(cls, sel_registerName("supportsContentExtensions"), (void *)supported, "B@:");
    class_addMethod(cls, sel_registerName("requestAuthorizationWithOptions:completionHandler:"), (void *)request, "v@:Q@?");
    class_addMethod(cls, sel_registerName("getNotificationSettingsWithCompletionHandler:"), (void *)settings, "v@:@?");
    class_addMethod(cls, sel_registerName("getPendingNotificationRequestsWithCompletionHandler:"), (void *)list, "v@:@?");
    class_addMethod(cls, sel_registerName("getDeliveredNotificationsWithCompletionHandler:"), (void *)list, "v@:@?");
    class_addMethod(cls, sel_registerName("request"), (void *)identity, "@@:");
    class_addMethod(cls, sel_registerName("content"), (void *)identity, "@@:");
    class_addMethod(cls, sel_registerName("identifier"), (void *)sample, "@@:");
    class_addMethod(cls, sel_registerName("title"), (void *)sample, "@@:");
    class_addMethod(cls, sel_registerName("userInfo"), (void *)info, "@@:");
    class_addMethod(cls, sel_registerName("removePendingNotificationRequestsWithIdentifiers:"), (void *)removeIDs, "v@:@");
    class_addMethod(cls, sel_registerName("removeDeliveredNotificationsWithIdentifiers:"), (void *)removeIDs, "v@:@");
    class_addMethod(cls, sel_registerName("addNotificationRequest:withCompletionHandler:"), (void *)add, "v@:@@?");
    class_addMethod(cls, sel_registerName("authorizationStatus"), (void *)status, "q@:");
    objc_registerClassPair(cls);
    return class_createInstance(cls, 0);
}
""")
        r = compiler("-o", exe, swift, bridge)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == "true\ntrue false true\ntrue\ntrue\n2 true\ntrue\n1 sample 2\ntrue\n21\n4 3\ntrue\ntrue\n"


def check_native_singletons():
    if sys.platform != "darwin":
        return
    source = """import Foundation
import UserNotifications
@MainActor
final class Alerts {
    private let center = UNUserNotificationCenter.current()
    private let preferences = UserDefaults.standard
    func supported() -> Bool { center.supportsContentExtensions }
}
final class Settings {
    private let preferences = UserDefaults.standard
    func enabled() -> Bool { preferences.bool(forKey: "cfabric.missing.test.4A987B") }
}
let settings = Settings()
print(settings.enabled(), UserDefaults.standard.bool(forKey: "cfabric.missing.test.4A987B"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false false\n", (r.stdout, r.stderr)


def check_forward_class_field():
    source = """final class Holder {
    let store: Store
    var marker = 9
    init(store: Store) { self.store = store }
}
struct Store {
    let a: Int
    let b: Int
    let c: Int
}
let h = Holder(store: Store(a: 2, b: 3, c: 4))
print(h.store.a, h.store.c, h.marker)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 4 9\n", (r.stdout, r.stderr)


def check_class_status():
    source = """final class Tracker {
    public private(set) var status = ""
    let label = "initial"
    func update() { self.status = "ready" }
}
let item = Tracker()
print(item.status.count, item.label)
item.update()
print(item.status)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 initial\nready\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + 'item.status = "outside"')
    assert r.returncode != 0 and "setter for 'status' is private" in r.stderr, r.stderr

def check_class_enum():
    source = """final class Job {
    enum State: String {
        case ready
        case done
        var label: String { self.rawValue }
    }
    func describe(_ state: State) -> String { state.label }
}
let job = Job()
print(job.describe(Job.State.ready), job.describe(.done))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "ready done\n", (r.stdout, r.stderr)


def check_observable_model():
    if sys.platform != "darwin":
        return
    source = """import Observation
@MainActor @Observable public final class Toggle {
    public private(set) var enabled = false
    @ObservationIgnored private var changes = 0
    func start() { self.enabled = true; self.changes = changes + 1 }
    func count() -> Int { changes }
}
func accepts(_ value: any Observable) -> Bool { true }
let toggle = Toggle()
toggle.start()
print(accepts(toggle), toggle.enabled, toggle.count())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true 1\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "withObservationTracking({ toggle.enabled }, onChange: {})")
    assert r.returncode != 0 and "withObservationTracking" in r.stderr, r.stderr

def check_uint32_checked():
    source = """let a: UInt32 = 4294967295
let b = UInt32(255)
print(a, Int(b), a > b, b + 1, a - b)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4294967295 255 true 256 4294967040\n", (r.stdout, r.stderr)
    if sys.platform == "darwin":
        for expr in ("UInt32(-1)", "UInt32(4294967296)", "UInt32(0) - 1", "UInt32(4294967295) + 1"):
            r = compiler("--lang=swift", "-e", "print(" + expr + ")")
            assert r.returncode in (-signal.SIGTRAP, -signal.SIGILL), r.returncode

def check_power():
    if sys.platform != "darwin":
        return
    source = """import IOKit.pwr_mgt
let handle: IOPMAssertionID = 0
let level = IOPMAssertionLevel(kIOPMAssertionLevelOn)
print(handle, level, kIOPMAssertionLevelOff, kIOReturnSuccess)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 255 0 0\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "import IOKit.other")
    assert r.returncode != 0 and "IOKit.pwr_mgt" in r.stderr, r.stderr

def check_class_alias():
    source = """final class Store {
    typealias Key = String
    typealias Name = Key
    let name: Name
    init(name: Name) { self.name = name }
    func read() -> Key { name }
}
let key: Store.Key = "example"
let value: Store.Name = Store(name: key).read()
print(value)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "example\n", (r.stdout, r.stderr)


def check_main_callback():
    if sys.platform != "darwin":
        return
    source = """@MainActor final class Controller {
    typealias Release = @MainActor () -> Void
    typealias Acquire = @MainActor () throws -> Release
    func run(_ release: Release) { release() }
}
func stop() { print("released") }
func acquire() throws -> Controller.Release { stop }
let start: Controller.Acquire = acquire
let end = try! start()
let controller = Controller()
controller.run(end)
end()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "released\nreleased\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "func bad(_ cb: @MainActor () -> Void) { cb() }")
    assert r.returncode != 0 and "requires main actor isolation" in r.stderr, r.stderr

def check_isolated_shared():
    source = """@MainActor final class Manager {
    static let shared = Manager()
    static let initial = 2
    nonisolated static let key = "manager"
    var count = 0
    static func update() { let ref = shared; ref.count = initial }
    static var current: Int { shared.count }
}
func key() -> String { Manager.key }
let manager = Manager.shared
Manager.update()
print(key(), manager.count, Manager.current)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "manager 2 2\n", (r.stdout, r.stderr)
    for stmt in ("Manager.update()", "let s = Manager.shared", "let i = Manager.initial", "let c = Manager.current"):
        r = compiler("--lang=swift", "-e", source + "func bad() { " + stmt + " }")
        assert r.returncode != 0 and "requires main actor isolation" in r.stderr, r.stderr

def check_identifiable():
    source = """func identity<T: Identifiable>(_ value: T) -> T.ID { value.id }
struct Row: Identifiable { let id: String }
struct Index: Identifiable { let id: Int }
print(identity(Row(id: "first")), identity(Index(id: 7)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "first 7\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "struct Row: Identifiable { let id: [Int: String] }")
    assert r.returncode == 0, r.stderr
    for field in ("let name: String", "let id: Plain"):
        r = compiler("--lang=swift", "-e", "struct Plain { let x: Int }; struct Missing: Identifiable { " + field + " }")
        assert r.returncode != 0 and "Identifiable" in r.stderr, r.stderr

def check_refined_id():
    source = """protocol Record: Identifiable where ID == String {
    var count: Int { get }
}
struct Entry: Record { let id: String; let count: Int }
func show(_ row: any Record) { print(row.id, row.count) }
show(Entry(id: "chat", count: 3))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "chat 3\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "protocol Row: Identifiable where ID == String {} ; struct Wrong: Row { let id: Int }")
    assert r.returncode != 0 and "same-type constraint" in r.stderr, r.stderr
    if sys.platform == "darwin":
        r = compiler("--lang=swift", "-e", "import Foundation; protocol Row: Identifiable where ID == UUID {} ; struct Value: Row { let id: UUID }; let x = Value(id: UUID()); print(x.id == x.id)")
        assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)

def check_factory_results():
    if sys.platform != "darwin":
        return
    source = """import Foundation
struct Factories {
    let makeEncoder: @Sendable () -> JSONEncoder
}
struct Pair { let x: Int; let y: Int }
func encoder() -> JSONEncoder { JSONEncoder() }
func pair() -> Pair { Pair(x: 4, y: 7) }
let f = Factories(makeEncoder: encoder)
let create: () -> Pair = pair
let p = create()
let data = try! f.makeEncoder().encode(p.x + p.y)
FileHandle.standardOutput.write(data)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "11", (r.stdout, r.stderr)


def check_json_scalars():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func decoder() -> JSONDecoder { JSONDecoder() }
struct Factory { let make: @Sendable () -> JSONDecoder }
let d = Factory(make: decoder).make()
func number(_ text: String) -> Int? { try? JSONDecoder().decode(Int.self, from: Data(text.utf8)) }
print(try! d.decode(Bool.self, from: Data(" true\n".utf8)))
print(number(" -42 ")!, number("-9223372036854775808")!, number("0")!)
print(number("+1") == nil, number("01") == nil, number("9223372036854775808") == nil, number("") == nil)
print(try! d.decode(Bool.self, from: Data("false".utf8)))
let invalid = try? d.decode(Bool.self, from: Data("1".utf8))
print(invalid == nil, number("-01") == nil, number("-") == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n-42 -9223372036854775808 0\ntrue true true true\nfalse\ntrue true true\n", (r.stdout, r.stderr)


def check_implicit_generic():
    source = """struct Box<T> {
    let value: T
    func read() -> T { value }
    func name() -> String { "item" }
}
let item = Box(value: 43)
print(item.read(), item.name(), Box(value: "text").read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "43 item text\n", (r.stdout, r.stderr)


def check_generic_static_getter():
    source = """struct Store<T> {
    static var suffix: String { "json" }
    static var backup: String { Self.suffix + ".corrupt" }
    let item: T
    func name() -> String { "chat." + Self.suffix }
}
let s = Store(item: 3)
print(Store<Int>.suffix, Store<String>.backup, s.name())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "json json.corrupt chat.json\n", (r.stdout, r.stderr)


def check_generic_init():
    source = """struct Store<T> {
    let item: T
    let level: Int
    init(value: T, offset: Int = 3) {
        self.item = value
        self.level = offset + 2
    }
}
let s = Store<String>(value: "entry")
let n = Store<Int>(value: 9, offset: 7)
print(s.item, s.level, n.item, n.level)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "entry 5 9 9\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("self.level = offset + 2", ""))
    assert r.returncode != 0 and "uninitialized field 'level'" in r.stderr, r.stderr

def check_context_static_default():
    source = """struct Coding {
    static let `default` = Coding(name: "json")
    let name: String
}
struct Store<T> {
    let item: T
    let coding: Coding
    init(item: T, coding: Coding = .default) {
        self.item = item
        self.coding = coding
    }
}
let a = Store<Int>(item: 7)
let b = Store<Int>(item: 8, coding: Coding(name: "custom"))
print(a.coding.name, b.coding.name)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "json custom\n", (r.stdout, r.stderr)


def check_throwing_store():
    source = """struct Store<T> {
    let item: T
    func load(_ fail: Bool) throws -> T {
        if fail { throw CancellationError() }
        return item
    }
}
let s = Store(item: "chat")
let miss = try? s.load(true)
print(try! s.load(false), miss == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "chat true\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("try! s.load(false)", "s.load(false)"))
    assert r.returncode != 0 and "requires try" in r.stderr, r.stderr

def check_grouped_callback():
    if sys.platform != "darwin":
        return
    source = """func emit(_ n: Int) { print(n) }
func run(_ callback: ((Int) -> Void)?) { callback?(21) }
run(nil)
run(emit)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "21\n", (r.stdout, r.stderr)


def check_generic_defaults():
    if sys.platform != "darwin":
        return
    source = """struct Store<T> {
    let item: T
    func save(_ force: Bool = false, callback: ((Int) -> Void)? = nil) throws -> Bool {
        callback?(7)
        return force
    }
}
func observe(_ n: Int) { print(n) }
let s = Store(item: "chat")
print(try! s.save())
print(try! s.save(true, callback: observe))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false\n7\ntrue\n", (r.stdout, r.stderr)


def check_template_arrays():
    source = """struct Store<T> {
    let item: T
    func load() throws -> [T] { [item] }
}
struct Chat { let id: Int; let title: String }
let store = Store(item: Chat(id: 1, title: "chat"))
let chats = try! store.load()
let ints = try! Store(item: 8).load()
print(chats[0].title, ints[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "chat 8\n", (r.stdout, r.stderr)


def check_template_overloads():
    source = """struct Store<T> {
    let item: T
    func decode(from value: Int) throws -> Int { value + 1 }
    func decode(at value: Int) throws -> Int { value + 2 }
    func save(_ force: Bool = false, replacing: Bool = true) -> Bool { force || replacing }
}
let s = Store(item: "chat")
print(try! s.decode(from: 4), try! s.decode(at: 4), s.save(replacing: false))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5 6 false\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("decode(at value", "decode(from value"))
    assert r.returncode != 0 and "duplicate method" in r.stderr, r.stderr

def check_template_static_func():
    source = """struct Store<T> {
    static var suffix: String { "json" }
    static func name(in folder: String) -> String { folder + suffix }
    static func keep(_ x: T) -> T { x }
    let item: T
    func name() -> String { Self.name(in: "live.") }
}
let s = Store(item: 3)
print(s.name(), Store<String>.name(in: "test."), Store<Int>.keep(8))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "live.json test.json 8\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace('name(in: "test.")', 'name(at: "test.")'))
    assert r.returncode != 0 and "incorrect arguments" in r.stderr, r.stderr

def check_many_store_methods():
    methods = "\n".join(f"func get{i}() -> T {{ item }}" for i in range(32))
    source = 'struct Store<T> { let item: T; ' + methods + '\n}\nlet s = Store(item: "chat")\nprint(s.get0(), s.get31())'
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "chat chat\n", (r.stdout, r.stderr)


def check_async_provider():
    source = """protocol Provider: Sendable {
    func models() async throws -> [String]
    func count() async -> Int
}
extension Provider {
    func count() async -> Int { 4 }
}
struct Local: Provider {
    let fail: Bool
    func models() async throws -> [String] {
        if fail { throw CancellationError() }
        return ["one", "two"]
    }
}
let p: any Provider = Local(fail: false)
let q: any Provider = Local(fail: true)
let names = try! await p.models()
let missing = try? await q.models()
print(names[1], await p.count(), missing == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "two 4 true\n", (r.stdout, r.stderr)
    for old, new, error in (("try! await", "try!", "requires await"), ("try! await", "await", "requires try")):
        r = compiler("--lang=swift", "-e", source.replace(old, new))
        assert r.returncode != 0 and error in r.stderr, r.stderr

def check_forward_protocol():
    source = """protocol Provider: Sendable {
    func configure(_ policy: Policy) async -> Reply
    func reset() async
}
struct Policy: Sendable { let value: Int }
struct Reply: Sendable { let code: Int }
extension Provider {
    func configure(_ policy: Policy) async -> Reply { Reply(code: policy.value + 1) }
}
struct Local: Provider {
    let n: Int
    func reset() async { print(n) }
}
let p: any Provider = Local(n: 4)
let reply = await p.configure(Policy(value: 2))
print(reply.code)
await p.reset()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\n4\n", (r.stdout, r.stderr)


def check_nested_class():
    source = """final class Storage {
    private final class Access {
        var users = 0
        func enter() { self.users = users + 1 }
    }
    func read() -> Int {
        let access = Access()
        access.enter()
        return access.users
    }
}
final class Other {
    final class Access { let users = 7 }
}
let item = Other.Access()
print(Storage().read(), item.users)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 7\n", (r.stdout, r.stderr)


def check_recursive_access():
    if sys.platform != "darwin":
        return
    source = """import Foundation
final class Storage {
    final class Access {
        let lock = NSRecursiveLock()
        var users = 0
    }
}
let a = Storage.Access()
let b: NSRecursiveLock = a.lock
b.lock()
let acquired = a.lock.try()
if acquired { b.unlock() }
let count = b.withLock { a.users + 1 }
b.unlock()
print(acquired, count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 1\n", (r.stdout, r.stderr)


def check_rethrow_factory():
    if sys.platform != "darwin":
        return
    source = """enum Storage {
    static func run<T>(at key: String, _ body: () throws -> T) rethrows -> T {
        return try body()
    }
}
func value() -> String { "plain" }
func success() throws -> String { "ok" }
func failure() throws -> String { throw CancellationError() }
print(Storage.run(at: "a", value))
print(try! Storage.run(at: "b", success))
let miss = try? Storage.run(at: "c", failure)
print(miss == nil, Storage.run(at: "d", value))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "plain\nok\ntrue plain\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("try! Storage.run", "Storage.run"))
    assert r.returncode != 0 and "requires try" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", source.replace("return try body()", "throw CancellationError()"))
    assert r.returncode != 0 and "cannot throw independently" in r.stderr, r.stderr

def check_range_window():
    source = """struct Window: Equatable {
    let range: Range<Int>
    let totalCount: Int
    var hasEarlier: Bool { range.lowerBound > 0 }
    var hasLater: Bool { range.upperBound < totalCount }
}
let w = Window(range: 2..<5, totalCount: 6)
let full: ClosedRange<Int> = 2...5
print(w.hasEarlier, w.hasLater, w.range.contains(5), full.contains(5))
print(w == Window(range: 2..<4, totalCount: 6), full.upperBound, full == (2...5))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true false true\nfalse 5 true\n", (r.stdout, r.stderr)


def check_protocol_getters():
    source = """protocol Label { var title: String { get } }
struct Row: Label, Identifiable {
    let name: String
    var id: String { name }
    var title: String { name + "!" }
}
enum Status: Label { case ready; var title: String { "ok" } }
final class Header: Label { var title: String { "head" } }
func show(_ label: any Label) { print(label.title) }
func key<T: Identifiable>(_ row: T) -> T.ID { row.id }
let row = Row(name: "entry")
show(row)
show(Status.ready)
show(Header())
print(key(row))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "entry!\nok\nhead\nentry\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("{ get }", "{ get set }"))
    assert r.returncode != 0 and "read-only" in r.stderr, r.stderr

def check_localized_error():
    if sys.platform != "darwin":
        return
    source = """import Foundation
enum Failure: LocalizedError {
    case offline
    var errorDescription: String? { "offline" }
}
struct Detail: LocalizedError { let failureReason: String? }
func show(_ e: any LocalizedError) {
    print(e.errorDescription ?? "-", e.failureReason ?? "-", e.helpAnchor == nil)
}
show(Failure.offline)
show(Detail(failureReason: "reason"))
print(Failure.offline.recoverySuggestion == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "offline - true\n- reason true\ntrue\n", (r.stdout, r.stderr)


def check_value_self():
    source = """struct Policy {
    static let blocked: Set<String> = ["bill", "cap"]
    let code: String
    var limited: Bool { Self.blocked.contains(code) }
}
enum Status {
    case ok
    static let name = "ok"
    var label: String { Self.name }
}
print(Policy(code: "cap").limited, Status.ok.label)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true ok\n", (r.stdout, r.stderr)


def check_string_join():
    source = """func render(_ a: [String], _ sep: String) -> String { a.joined(separator: sep) }
print(render([], "-").count, render(["one"], "-"))
let words = ["abc", "", "é", "d"]
print(render(words, "•"), words.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 one\nabc••é•d abcéd\n", (r.stdout, r.stderr)


def check_wide_string():
    source = """func echo(_ text: String?) -> String? { text }
let word = "abcdefghijklmnopqrstuvwxyz0123456789"
var text = word + word
let keep = echo(text)
text = "short"
print(text, (keep ?? "").uppercased().count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "short 72\n", (r.stdout, r.stderr)


def check_enum_all_cases():
    cases = ", ".join(f"v{i}" for i in range(64))
    source = f"enum E: String, CaseIterable {{ case {cases} }}"
    r = compiler("--lang=swift", "-e", source + "; print(E.allCases.count, E.allCases[63].rawValue)")
    assert r.returncode == 0 and r.stdout == "64 v63\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", f"enum E {{ case {cases}, extra }}")
    assert r.returncode != 0 and "too many enum cases" in r.stderr, r.stderr
    source = """enum Status: String, CaseIterable {
    case start = "go", end = "stop"
    static var size: Int { allCases.count }
}
enum Color: CaseIterable { case blue, red }
print(Status.size, Color.allCases.count)
for item in Status.allCases { print(item.rawValue) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 2\ngo\nstop\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "enum Bad: CaseIterable { case a(Int) }")
    assert r.returncode != 0 and "cannot synthesize CaseIterable" in r.stderr, r.stderr

def check_actor_extension():
    source = r"""extension Counter {
    func add(_ n: Int) -> Int { self.count = self.count + n; return self.count }
}
actor Counter { var count: Int = 0 }
extension Counter {
    var doubled: Int { self.count * 2 }
    static func step() -> Int { 3 }
}
let left = Counter()
let right = Counter()
print(await left.add(Counter.step()))
print(await right.add(7))
print(await left.doubled)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\n7\n6\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "actor Bad {}; extension Bad { var data: Int = 1 }")
    assert r.returncode != 0 and "stored properties" in r.stderr, r.stderr

def check_class_release():
    source = r"""final class Pin {
    let id: Int
    init(_ id: Int) { self.id = id }
    deinit { print("drop", id) }
}
func borrow(_ pin: Pin) { print(pin.id) }
func test() {
    var p: Pin? = Pin(4)
    if let skipped = p, skipped.id == 0 { print(999) }
    if let copy = p {
        p = nil
        borrow(copy)
    }
    borrow(Pin(6))
    var i = 0
    while i < 3 {
        let q = Pin(i)
        borrow(q)
        if i == 1 { break }
        i = i + 1
    }
    print("done")
}
test()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\ndrop 4\n6\ndrop 6\n0\ndrop 0\n1\ndrop 1\ndone\n", (r.stdout, r.stderr)


def check_class_deinit():
    source = r"""final class Pin {
    let id: Int
    init(_ id: Int) { self.id = id }
    deinit { print("drop", id) }
}
struct Page { let pin: Pin }
func make(_ id: Int) -> Page {
    let p = Pin(id)
    return Page(pin: p)
}
func run(_ early: Bool) {
    var a = make(1)
    let b = a
    a = make(2)
    print(b.pin.id, a.pin.id)
    if early { return }
    a = b
    print("end")
}
run(true)
run(false)
print("done")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 2\ndrop 1\ndrop 2\n1 2\ndrop 2\nend\ndrop 1\ndone\n", (r.stdout, r.stderr)
    for body, error in (("deinit {} deinit {}", "duplicate deinit"),
                        ("deinit { return 1 }", "deinit cannot return a value")):
        r = compiler("--lang=swift", "-e", "class X { " + body + " }")
        assert r.returncode != 0 and error in r.stderr, r.stderr

def check_class_field_release():
    source = r"""final class Holder {
    var page: Page
    init(_ p: Page) { self.page = p }
}
struct Page {
    let pin: Pin
    init(_ id: Int) { self.pin = Pin(id) }
}
final class Pin {
    let id: Int
    init(_ id: Int) { self.id = id }
    deinit { print("drop", id) }
}
final class Outer {
    let inner: Holder
    init(_ inner: Holder) { self.inner = inner }
    deinit { print("outer", inner.page.pin.id) }
}
func make() -> Outer { Outer(Holder(Page(1))) }
func run() {
    let owner = make()
    print(owner.inner.page.pin.id)
    owner.inner.page = Page(2)
    print("done")
}
run()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\ndrop 1\ndone\nouter 2\ndrop 2\n", (r.stdout, r.stderr)


def check_class_equality():
    source = r"""final class Changes: Equatable {
    let n: Int
    init(_ n: Int) { self.n = n }
    static func == (lhs: Changes, rhs: Changes) -> Bool { lhs.n == rhs.n }
}
struct Snapshot: Equatable { let changes: Changes }
let a = Changes(1)
let b = Changes(1)
let c = Changes(2)
let d: Changes? = b
print(a == b, a === b, a != c, a == d)
print(Snapshot(changes: a) == Snapshot(changes: b))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false true true\ntrue\n", (r.stdout, r.stderr)
    for body, error in (("", "requires static func =="),
                        ("static func == (x: X, y: Int) -> Bool { true }", "two operands")):
        r = compiler("--lang=swift", "-e", "final class X: Equatable { " + body + " }")
        assert r.returncode != 0 and error in r.stderr, r.stderr

def check_negative_defaults():
    source = r"""final class Changes {
    private var count = -1
    let scale = -1.5
    func initial() -> Int { count }
}
struct Settings {
    static let minimum = -9223372036854775808
    var offset: Int = -3
}
actor Counter {
    var count = -2
    func read() -> Int { self.count }
}
func value(_ n: Int = -9223372036854775808) -> Int { n }
print(Changes().initial(), Settings().offset, Changes().scale < 0.0)
let c = Counter()
print(await c.read(), Settings.minimum == value())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-1 -3 true\n-2 true\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "class X { let v: UInt64 = -1 }")
    assert r.returncode != 0 and "negative literal" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", "class X { let v = -9223372036854775809 }")
    assert r.returncode != 0 and "too large" in r.stderr, r.stderr

def check_self_field_default():
    source = r"""struct Manifest {
    static let formatName = "chunks"
    static let current = 3
    var format = Self.formatName
    var version: Int = Self.current
}
print(Manifest().format, Manifest().version)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "chunks 3\n", (r.stdout, r.stderr)


def check_class_array_defaults():
    source = r"""final class Writer {
    var chunks: [Chunk] = []
    let previous: [Chunk]
    init(_ previous: [Chunk] = []) { self.previous = previous }
    func add(_ n: Int) { chunks.append(Chunk(count: n)) }
}
struct Chunk { let count: Int }
let a = Writer()
a.add(5)
let b = Writer(a.chunks)
a.chunks.append(Chunk(count: 6))
print(a.chunks.count, a.previous.count, b.chunks.count, b.previous[0].count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 0 0 5\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", 'class Box { let a: [String] = [] }; let b = Box(); b.a.append("x")')
    assert r.returncode != 0 and "append requires" in r.stderr, r.stderr

def check_data_append():
    source = r"""import Foundation
final class Writer {
    var pending = Data("[".utf8)
    func add(_ data: Data) {
        if pending.count > 1 { pending.append(44) }
        pending.append(data)
    }
}
let w = Writer()
var text = "é"
let bytes = Data(text.utf8)
text = "xx"
w.add(bytes)
let first = w.pending
w.add(Data("ok".utf8))
w.pending.append(93)
var other = Data()
print(first.count, w.pending.count, other.isEmpty)
var sum = 0
for byte in w.pending { sum = sum + Int(byte) }
print(sum)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 7 true\n810\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "import Foundation; var d = Data(); d.append(256)")
    assert r.returncode != 0 and "0...255" in r.stderr, r.stderr

def check_minimum_maximum():
    source = r"""func mark(_ n: Int) -> Int { print(n); return n }
print(min(mark(5), mark(-2), mark(1)), max(-4, 6, 1))
print(min("z", "aa"), max(1, 2.5) > 2.0)
struct Entry: Comparable {
    let n: Int
    let label: String
    static func < (lhs: Entry, rhs: Entry) -> Bool { lhs.n < rhs.n }
    static func == (lhs: Entry, rhs: Entry) -> Bool { lhs.n == rhs.n }
}
let a = Entry(n: 2, label: "first")
let b = Entry(n: 2, label: "last")
print(min(a,b).label, max(a,b).label)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5\n-2\n1\n-2 6\naa true\nfirst last\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "print(min(1))")
    assert r.returncode != 0 and "at least two" in r.stderr, r.stderr

def check_qualified_error():
    source = r"""import Foundation
struct Store {
    struct Error: Swift.Error, LocalizedError, Sendable {
        let errorDescription: String?
        init(_ text: String) { self.errorDescription = text }
    }
}
func status(_ error: any Swift.Error) -> Int { 42 }
let failure = Store.Error("missing")
print(status(failure), failure.errorDescription ?? "")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42 missing\n", (r.stdout, r.stderr)


def check_static_alias():
    source = r"""struct Kind: ExpressibleByStringLiteral {
    let name: String
    init(stringLiteral value: String) { self.name = value }
    static let legacy = primary
    static let primary: Kind = "open"
    static let another = legacy
}
print(Kind.legacy.name, Kind.another.name)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "open open\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "struct X { static let a = b; static let b = a }")
    assert r.returncode != 0 and "cyclic static" in r.stderr, r.stderr

def check_class_nested_record():
    source = r"""final class Store {
    enum Mode: String { case local, remote }
    struct Rule: Sendable {
        let n: Int
        var doubled: Int { n * 2 }
    }
    func make(_ n: Int) -> Rule { Rule(n: n) }
}
let item: Store.Rule = Store().make(3)
print(item.doubled, Store.Rule(n: 4).doubled, Store.Mode.local.rawValue)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "6 8 local\n", (r.stdout, r.stderr)


def check_uuid_field():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
final class Item {
    let id = UUID()
    let nonce = UUID().uuidString.replacingOccurrences(of: "-", with: "")
}
func make() -> Item { Item() }
let a = make()
let before = a.nonce
let b = make()
print(a.id != b.id, a.nonce != b.nonce, before == a.nonce, a.nonce.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true true 32\n", (r.stdout, r.stderr)


def check_class_overload():
    source = r"""final class Store {
    func lookup(_ n: Int) -> Int { lookup(key: n) }
    func lookup(key n: Int) -> Int { n + 2 }
    func lookup(_ value: String) -> Int { value.count }
    func lookup(_ flag: Bool = false, number: Int) -> Int { flag ? 1 : number }
}
let s = Store()
print(s.lookup(3), s.lookup(key: 6), s.lookup("a"), s.lookup(number: 7))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5 8 1 7\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "class X {func f(_ x: Int) {} func f(_ y: Int) {}}")
    assert r.returncode != 0 and "duplicate method" in r.stderr, r.stderr

def check_class_inout():
    source = r"""func step(_ n: inout Int) { n = n + 1 }
final class Counter {
    func add(_ text: String, count: inout Int) -> String {
        step(&count)
        count = count + text.count
        return text
    }
    func add(_ text: String) -> Int {
        var n = 1
        let result = add(text, count: &n)
        return n + result.count
    }
}
var n = 2
let c = Counter()
print(c.add("abc", count: &n))
print(n, c.add("abc"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "abc\n6 8\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "func f(_ a: inout Int, _ b: inout Int) {} var n = 0; f(&n, &n)")
    assert r.returncode != 0 and "overlapping inout" in r.stderr, r.stderr

def check_actor_string_fields():
    source = r"""actor Stream {
    private var text = ">"
    var pending: String
    init(_ initial: String) { self.pending = initial }
    func add(_ value: String) -> String {
        text += value
        self.pending = text
        return pending
    }
    func clear() -> String { text = ""; return text }
}
let a = Stream("a")
let b = Stream("b")
let first = await a.add("hi")
let next = await a.add("!")
print(first, next, await b.add("ok"))
print(await a.clear().count, first)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == ">hi >hi! >ok\n0 >hi\n", (r.stdout, r.stderr)


def check_record_field_calls():
    source = r"""struct Placeholder {
    let descriptor = Descriptor(id: "unavailable", displayName: "No OCR")
    let reason: String
    init(reason: String) { self.reason = reason }
}
struct Descriptor {
    let id: String
    let displayName: String
    init(id: String, displayName: String) {
        self.id = id
        self.displayName = displayName
    }
}
let p = Placeholder(reason: "offline")
print(p.descriptor.displayName, p.reason)
struct Wrap { var item = Box(5) }
final class Box {
    let n: Int
    init(_ n: Int) { self.n = n }
    deinit { print(n) }
}
func run() { let a = Wrap(); let b = Wrap(); print(a.item === b.item) }
run()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "No OCR offline\nfalse\n5\n5\n", (r.stdout, r.stderr)


def check_string_index():
    source = r"""struct Hit {
    let line: Range<String.Index>
    let anchor: String.Index
}
var text = "aé🚀b"
let second = text.index(after: text.startIndex)
let last = text.index(before: text.endIndex)
let hit = Hit(line: second..<last, anchor: text.index(before: last))
let slice = text[hit.line]
print(String(slice), String(text[hit.anchor]), hit.line.contains(second))
print(hit.line.lowerBound < hit.line.upperBound, String(text[second...last]))
text = "changed"
print(String(slice))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "é🚀 🚀 true\ntrue é🚀b\né🚀\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", 'let s = "a"; let a = ["a"]; print(a[s.startIndex])')
    assert r.returncode != 0 and "requires an Int" in r.stderr, r.stderr

def check_default_predicate():
    source = r"""struct Store {
    func accepted(valid: @escaping @Sendable () -> Bool = { true }) -> Bool { valid() }
}
final class Test {
    func accepts(_ valid: () -> Bool = { false }) -> Bool { valid() }
}
print(Store().accepted(), Test().accepts())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false\n", (r.stdout, r.stderr)


def check_class_implicit_release():
    source = r"""class Pin {
    var n: Int
    init(_ n: Int) { self.n = n }
    deinit { print(n) }
}
class Box {
    var pin: Pin
    init() { self.pin = Pin(1) }
    func update() { pin = Pin(2); print(9) }
}
func run() { let b = Box(); b.update(); print(0) }
run()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n9\n0\n2\n", (r.stdout, r.stderr)


def check_class_enum_release():
    source = r"""final class Pin {
    let n: Int
    init(_ n: Int) { self.n = n }
    deinit { print(n) }
}
enum Entry { case number(Int), held(Pin), pair(Int, Pin) }
func make(_ n: Int) -> Entry { return Entry.pair(42, Pin(n)) }
func run() {
    var a = Entry.held(Pin(1))
    let copy = a
    a = make(2)
    print(9)
    a = Entry.number(123)
    print(8)
    switch copy { case .held(let p): print(p.n); default: print(0) }
    switch a { case .number(let n): print(n); default: print(0) }
}
run()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "9\n2\n8\n1\n123\n1\n", (r.stdout, r.stderr)


def check_managed_escape():
    source = r"""protocol P { func f() -> Int }
final class Pin: P {
    func f() -> Int { return 1 }
    deinit { print(1) }
}
struct Page { let pin: Pin }
"""
    for statement in (
        'let dict = ["key": Page(pin: Pin())]',
        "let p: Any = Pin()",
        "let p: P = Pin()",
    ):
        r = compiler("--lang=swift", "-e", source + statement)
        assert r.returncode != 0 and "managed references" in r.stderr, r.stderr

def check_scalar_slice():
    source = r"""struct Cursor {
    var input: ArraySlice<Unicode.Scalar>
    mutating func take() -> Unicode.Scalar? { return input.popFirst() }
}
var text = "é🚀a"
var cursor = Cursor(input: Array(text.unicodeScalars)[...])
text = "x"
let copy = cursor.input
print(copy.count, cursor.take()!, cursor.input.count)
cursor.input = cursor.input.dropFirst()
let a: Unicode.Scalar = "a"
print(cursor.take()! == a, copy.first!, cursor.input.isEmpty)
print(cursor.take() == nil, cursor.input.dropFirst().isEmpty)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 é 2\ntrue é true\ntrue true\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", 'let s = Array("abc".unicodeScalars)[...]; print(s.popFirst()!)')
    assert r.returncode != 0 and "mutable scalar slice" in r.stderr, r.stderr

def check_byte_integer():
    source = r"""func next(_ x: UInt8) -> UInt8 { return x + 1 }
let byte: UInt8 = 254
let value = next(byte)
print(value, value == UInt8.max, Int(value), UInt32(value))
print(UInt8.min, UInt8(Int(byte)), UInt8(200) > 127)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "255 true 255 255\n0 254 true\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "let b: UInt8 = 256; print(b)")
    assert r.returncode != 0 and "0...255" in r.stderr, r.stderr

def check_data_bytes():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func read(_ chunk: Data, _ index: Int) -> UInt8 {
    return chunk[chunk.startIndex + index]
}
var chunk = Data("é".utf8)
let old = chunk
chunk.append(read(old, 0))
chunk.append(UInt8.max)
print(old.count, chunk.endIndex, read(chunk, 1), chunk[2], chunk[3])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 4 169 195 255\n", (r.stdout, r.stderr)


def check_implicit_struct_init():
    source = r"""struct Parser {
    let input: ArraySlice<Unicode.Scalar>
    init(_ text: String) { input = Array(text.unicodeScalars)[...] }
}
let p = Parser("aé")
print(p.input.count, p.input.first!)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 a\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "struct T { var n: Int; init(n: Int) { n = n } }")
    assert r.returncode != 0 and "shadows field" in r.stderr, r.stderr

def check_mutating_getter():
    source = r"""struct Counter {
    var n: Int
    var next: Int {
        mutating get {
            n = n + 1
            return n
        }
    }
}
var c = Counter(n: 4)
print(c.next, c.next, c.n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5 6 6\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("var c =", "let c ="))
    assert r.returncode != 0 and "mutable receiver" in r.stderr, r.stderr

def check_scalar_value():
    source = r"""var input = Array("Aé€🚀".unicodeScalars)[...]
while let c = input.popFirst() {
    let code: UInt32 = c.value
    print(code)
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "65\n233\n8364\n128640\n", (r.stdout, r.stderr)


def check_scalar_whitespace():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
var input = Array("\t\n\u{200B}\u{2028}\u{3000}🚀".unicodeScalars)[...]
while let c = input.popFirst() {
    print(CharacterSet.whitespaces.contains(c), CharacterSet.newlines.contains(c),
          CharacterSet.whitespacesAndNewlines.contains(c))
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false true\nfalse true true\ntrue false true\nfalse true true\ntrue false true\nfalse false false\n", (r.stdout, r.stderr)


def check_async_stream():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func read() async throws {
    let body = AsyncThrowingStream<Data, Error>.makeStream()
    let writer = body.continuation
    writer.yield(Data("é".utf8))
    var it = body.stream.makeAsyncIterator()
    let first = try await it.next()
    print(first!.count)
    writer.yield(Data("abc".utf8))
    body.continuation.yield(Data("x".utf8))
    writer.finish()
    writer.yield(Data("ignored".utf8))
    while let value = try await it.next() { print(value.count) }
    print(try await it.next() == nil)
    let failed = AsyncThrowingStream<Int, Error>.makeStream()
    failed.continuation.yield(7)
    failed.continuation.finish(throwing: CancellationError())
    failed.continuation.finish()
    var errors = failed.stream.makeAsyncIterator()
    let last = try await errors.next()
    print(last!)
    let end = try? await errors.next()
    print(end == nil)
    let pair = AsyncStream<String>.makeStream()
    var text = "old"
    pair.continuation.yield(text)
    text = "changed"
    pair.continuation.finish()
    var strings = pair.stream.makeAsyncIterator()
    let saved = await strings.next()
    print(saved!)
}
try await read()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n3\n1\ntrue\n7\ntrue\nold\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("await strings.next()", "strings.next()"))
    assert r.returncode != 0 and "requires await" in r.stderr, r.stderr

def check_class_capacity():
    source = "".join(f"class C{i} {{ var n = {i} }}\n" for i in range(64))
    r = compiler("--lang=swift", "-e", source + "print(C0().n, C63().n)")
    assert r.returncode == 0 and r.stdout == "0 63\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "class Extra {}")
    assert r.returncode != 0 and "too many classes" in r.stderr, r.stderr

def check_protocol_capacity():
    source = "".join(f"protocol P{i} {{}}\n" for i in range(63))
    source += "protocol Last: P62 { func answer() -> Int }\n"
    r = compiler("--lang=swift", "-e", source +
                 "struct T: Last { func answer() -> Int { return 42 } } let t: Last = T(); print(t.answer())")
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "protocol Extra {}")
    assert r.returncode != 0 and "too many protocols" in r.stderr, r.stderr

def check_response():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func read() async throws {
    let pair = AsyncThrowingStream<URLResponse, Error>.makeStream()
    var mime = "text/plain"
    let response = URLResponse(url: URL(fileURLWithPath: "/tmp/file"), mimeType: mime, expectedContentLength: 23, textEncodingName: "utf-8")
    pair.continuation.yield(response)
    pair.continuation.finish()
    mime = "new"
    var it = pair.stream.makeAsyncIterator()
    let item = try await it.next()
    let r = item!
    print(r.url!.path, r.mimeType!, r.expectedContentLength, r.textEncodingName!)
    print(response === r)
    let empty = URLResponse(url: URL(fileURLWithPath: "/tmp/file"), mimeType: nil, expectedContentLength: -1, textEncodingName: nil)
    print(empty.mimeType!, empty.textEncodingName == nil, empty.expectedContentLength)
}
try await read()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "/tmp/file text/plain 23 utf-8\ntrue\napplication/octet-stream true -1\n", (r.stdout, r.stderr)


def check_ports():
    source = r"""enum Discovery {
    static let defaultPorts = [11434, 8000, 8001, 8002]
    static let signed = [-1, 0, 1]
    static func first(_ ports: [Int] = defaultPorts) -> Int { return ports[0] }
}
var ports = Discovery.defaultPorts
ports[0] = 9000
print(ports[0], Discovery.first(), Discovery.defaultPorts.count, Discovery.signed[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "9000 11434 4 -1\n", (r.stdout, r.stderr)


def check_value_nested_class():
    source = r"""enum Mode {
    case idle
    private final class State { var n = 7 }
    static func value() -> Int { return State().n }
}
struct Entry {
    final class State { var n = 12 }
}
let item = Entry.State()
print(Mode.value(), item.n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7 12\n", (r.stdout, r.stderr)


def check_stdlib_constraints():
    source = r"""func size<S: StringProtocol>(_ s: S) -> Int { return String(s).count }
func twice<T: FixedWidthInteger>(_ x: T) -> T { return x + x }
let text = "é🚀b"
print(size(text), size(text[text.startIndex..<text.index(before: text.endIndex)]))
print(twice(3), twice(UInt8(7)), twice(UInt32(9)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 2\n6 14 18\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "print(twice(true))")
    assert r.returncode != 0 and "FixedWidthInteger" in r.stderr, r.stderr

def check_metatype():
    source = r"""func zero<T: FixedWidthInteger>(_ type: T.Type) -> T { return 0 }
func pick<T>(_ value: T, as type: T.Type) -> T { return value }
let kind: UInt8.Type = UInt8.self
print(zero(kind), zero(Int.self), pick("yes", as: String.self))
func kindOf<T>(_ x: T) -> T.Type { return T.self }
print(zero(kindOf(3)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 0 yes\n0\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "print(pick(7, as: String.self))")
    assert r.returncode != 0 and "conflicting inferred types" in r.stderr, r.stderr

def check_generic_optional():
    source = r"""func maybe<T>(_ x: T, _ keep: Bool) -> T? {
    if keep { return x }
    return nil
}
func fallback<T>(_ x: T?, _ other: T) -> T { return x ?? other }
let a = maybe("hello", true)
let b = maybe(9, false)
print(fallback(a, "x"), fallback(b, 5))
print(maybe(10, true)!, fallback(nil, 7))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "hello 5\n10 7\n", (r.stdout, r.stderr)


def check_integer_double_defaults():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Configuration {
    static let timeout: TimeInterval = 180
    var offset: Double = -10
}
class TaskDefaults { var seconds: Double = 60 }
func test(_ n: Double = -2, _ delay: TimeInterval = 0.5) -> Bool {
    return n == -2.0 && delay == 0.5
}
print(Configuration.timeout == 180.0, Configuration().offset == -10.0, TaskDefaults().seconds == 60.0, test())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true true true\n", (r.stdout, r.stderr)


def check_enum_set():
    source = r"""enum Section: String, CaseIterable, Hashable { case files, notes, images }
var sections: Set<Section> = []
sections.insert(.files)
print(sections.insert(.files).inserted, sections.contains(.notes))
sections.insert(.images)
let all = Set(Section.allCases)
print(all.count, sections.count, sections.remove(.files) == .files)
enum Key: Hashable { case id(Int), missing }
var keys: Set<Key> = [.id(3), .missing, .id(3)]
print(keys.count, keys.contains(.id(3)), keys.contains(.id(4)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false false\n3 2 true\n2 true false\n", (r.stdout, r.stderr)


def check_late_static_field():
    source = r"""struct Owner {
    static let source = Payload(n: 42)
    let implicit = Self.source
    let explicit: Payload = Self.source
}
struct Payload { let n: Int }
let value = Owner()
print(value.implicit.n, value.explicit.n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42 42\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("explicit: Payload", "explicit: Int"))
    assert r.returncode != 0 and "field initializer type mismatch" in r.stderr, r.stderr

def check_multi_callback():
    if sys.platform != "darwin":
        return
    source = r"""func count(_ a: String?, _ b: String?, _ keep: Bool) async throws -> Int? {
    if !keep { return nil }
    return (a ?? "").count + (b ?? "").count
}
struct Resolver {
    let resolve: @Sendable (String?, String?, Bool) async throws -> Int?
    func run() async throws -> Int? { return try await resolve("abc", nil, true) }
}
let r = Resolver(resolve: count)
let result = try await r.run()
print(result!)
print(try await r.resolve(nil, "hi", false) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\ntrue\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace('resolve("abc", nil, true)', 'resolve("abc", true)'))
    assert r.returncode != 0, r.stdout

def check_distant_dates():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Usage {
    var lastUsedAt = Date.distantPast
    let until: Date = Date.distantFuture
}
let usage = Usage()
print(usage.lastUsedAt.timeIntervalSinceReferenceDate == -63114076800.0)
print(usage.until.timeIntervalSinceReferenceDate == 63113904000.0)
print(Date.distantPast < Date.distantFuture)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue\n", (r.stdout, r.stderr)


def check_dynamic_member():
    source = r"""struct Totals {
    let count: Int
    var doubled: Int { count * 2 }
}
@dynamicMemberLookup
struct Report {
    let sums: Totals
    let count: Int
    subscript<T>(dynamicMember key: KeyPath<Totals, T>) -> T {
        sums[keyPath: key]
    }
}
@dynamicMemberLookup
struct Ledger {
    var sums: Totals { Totals(count: 3) }
    subscript<Value>(dynamicMember path: KeyPath<Totals, Value>) -> Value {
        return sums[keyPath: path]
    }
}
let r = Report(sums: Totals(count: 4), count: 10)
print(r.count, r.doubled, Ledger().count, Ledger().doubled)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "10 8 3 6\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("let sums: Totals", "let sums: Int"))
    assert r.returncode != 0 and "KeyPath root" in r.stderr, r.stderr

def check_actor_delegation():
    source = r"""actor Counter {
    let n: Int
    init(double x: Int) { self.init(value: x * 2) }
    init(value: Int = 1) { self.n = value }
    init(offset: Int) { self.init(value: offset + 10) }
    func read() -> Int { return n }
}
let x = 123
let a = Counter(double: 4)
let b = Counter()
let c = Counter(offset: 5)
print(await a.read(), await b.read(), await c.read(), x)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "8 1 15 123\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "actor A { init(x: Int) { self.init(x: x) } }")
    assert r.returncode != 0 and "designated initializer" in r.stderr, r.stderr

def check_explicit_cases():
    source = r"""struct Metric: Hashable, CaseIterable {
    let name: String
    static let speed = Metric(name: "speed")
    static let time = Metric(name: "time")
    static let allCases = [time, speed]
}
for metric in Metric.allCases { print(metric.name) }
print(Metric.allCases.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "time\nspeed\n2\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "struct Bad: CaseIterable { static let allCases = [1] }")
    assert r.returncode != 0 and "requires static allCases" in r.stderr, r.stderr

def check_mixed_actor():
    source = r"""actor Runtime {
    func run<T: Sendable>(_ value: T) -> Int { return 1 }
    func run(_ value: Int) -> Int { return value + 1 }
    func count(_ value: Int) -> Int { return value }
    func count<T: Sendable>(other value: T) -> Int { return 2 }
}
let r = Runtime()
print(await r.run("a"), await r.run(7), await r.run("b"))
print(await r.count(3), await r.count(other: true), await r.count(5))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 8 1\n3 2 5\n", (r.stdout, r.stderr)


def check_qualified_default():
    source = r"""struct Kind: ExpressibleByStringLiteral {
    let name: String
    init(stringLiteral text: String) { self.name = text }
    static let hello: Kind = "hello"
}
struct Factory { let kind = Kind.hello }
struct Options {
    let kind: Kind
    init(kind: Kind = Kind.hello) { self.kind = kind }
}
print(Factory().kind.name, Options().kind.name)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "hello hello\n", (r.stdout, r.stderr)


def check_value_self():
    source = r"""enum Mode: String {
    case automatic, manual
    var resolved: Self {
        guard self == .automatic else { return self }
        return .manual
    }
}
struct Number {
    let n: Int
    func changed(_ other: Self) -> Self { return other }
}
print(Mode.automatic.resolved.rawValue, Mode.manual.resolved.rawValue)
print(Number(n: 1).changed(Number(n: 2)).n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "manual manual\n2\n", (r.stdout, r.stderr)


def check_process_test():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func make() -> Process {
    let child = Process()
    child.executableURL = URL(fileURLWithPath: "/usr/bin/printf")
    child.arguments = ["%s%s\n", "hello ", "world"]
    return child
}
func exercise() throws {
    let child = make()
    let alias = child
    try alias.run()
    child.waitUntilExit()
    print(alias === child, child.isRunning, Int(child.terminationStatus))
}
try exercise()
func missing() throws -> Bool {
    let bad = Process()
    bad.executableURL = URL(fileURLWithPath: "/dev/null/not-an-executable")
    try bad.run()
    return true
}
let result = try? missing()
print(result == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "hello world\ntrue false 0\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_pipe_test():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func test() throws {
    let child = Process()
    let input = Pipe()
    let output = Pipe()
    child.executableURL = URL(fileURLWithPath: "/bin/cat")
    child.standardInput = input
    child.standardOutput = output
    child.standardError = FileHandle.standardError
    try child.run()
    try input.fileHandleForWriting.write(contentsOf: Data("ab🚀".utf8))
    try input.fileHandleForWriting.close()
    let bytes = output.fileHandleForReading.availableData
    child.waitUntilExit()
    print(bytes.count, bytes[0], bytes[5], child.terminationStatus)
    print(output.fileHandleForReading.availableData.isEmpty)
    try output.fileHandleForReading.close()
}
try test()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "6 97 128 0\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_request_test():
    source = r"""import Foundation
func copy(_ request: URLRequest) -> URLRequest { request }
let request = copy(URLRequest(url: URL(fileURLWithPath: "/tmp/example.txt")))
print(request.url!.scheme ?? "")
print(request.url!.path)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "file\n/tmp/example.txt\n", (r.stdout, r.stderr)


def check_chain_test():
    source = r"""import Foundation
func inspect(_ request: URLRequest?) {
    print(request?.url?.scheme?.lowercased() ?? "missing")
}
struct Box {
    let name: String?
    func read() -> String? {
        print("read")
        return name
    }
}
func check(_ box: Box?) {
    let name: String? = box?.read()
    print(name ?? "empty")
}
inspect(nil)
inspect(URLRequest(url: URL(fileURLWithPath: "/tmp/example")))
check(nil)
check(Box(name: nil))
check(Box(name: "present"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "missing\nfile\nempty\nread\nempty\nread\npresent\n", (r.stdout, r.stderr)


def check_url_protocol():
    source = r"""import Foundation
final class LocalProtocol: URLProtocol {
    override class func canInit(with request: URLRequest) -> Bool {
        ["http", "https"].contains(request.url?.scheme?.lowercased() ?? "")
    }
    override class func canonicalRequest(for request: URLRequest) -> URLRequest { request }
    override func startLoading() {}
    override func stopLoading() {}
}
let request = URLRequest(url: URL(fileURLWithPath: "/tmp/example"))
print(LocalProtocol.canInit(with: request))
print(LocalProtocol.canonicalRequest(for: request).url?.path ?? "")
print(["http", "file"].contains(request.url?.scheme ?? ""))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false\n/tmp/example\ntrue\n", (r.stdout, r.stderr)
    invalid = source.replace("with request:", "from request:")
    r = compiler("--lang=swift", "-e", invalid)
    assert r.returncode != 0 and "with" in r.stderr, r.stderr

def check_optional_field():
    source = r"""final class Holder {
    var count: Int?
    var name: String?
}
let item = Holder()
print(item.count ?? 42, item.name ?? "missing")
item.count = 8
print(item.count ?? 42)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42 missing\n8\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "final class Holder { let count: Int? }")
    assert r.returncode != 0 and "explicit init" in r.stderr, r.stderr

def check_keyed_signature():
    source = r"""enum Keys: String, CodingKey { case name }
func keep<K: CodingKey>(_ container: KeyedDecodingContainer<K>) -> KeyedDecodingContainer<K> {
    return container
}
func forward(_ container: KeyedDecodingContainer<Keys>) -> KeyedDecodingContainer<Keys> {
    return keep(container)
}
print(Keys.name.stringValue)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "name\n", (r.stdout, r.stderr)
    invalid = source.replace("<Keys>", "<String>")
    r = compiler("--lang=swift", "-e", invalid)
    assert r.returncode != 0 and "requires a CodingKey" in r.stderr, r.stderr

def check_async_default():
    if sys.platform != "darwin":
        return
    source = r"""struct Job {
    let count: Int
    let report: @Sendable (Int, Int) async -> Void
    init(count: Int, report: @escaping @Sendable (Int, Int) async -> Void = { _, _ in }) {
        self.count = count
        self.report = report
    }
}
let job = Job(count: 4)
await job.report(1, 2)
print(job.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\n", (r.stdout, r.stderr)
    invalid = source.replace("_, _ in", "_ in")
    r = compiler("--lang=swift", "-e", invalid)
    assert r.returncode != 0, r.stdout

def check_class_children():
    source = r"""final class Parent {
    let child = Child()
    let state = State()
}
final class Child {
    var count = 0
}
struct State {
    var initial = 2
}
let first = Parent()
let second = Parent()
print(first.child === second.child, first.state.initial)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false 2\n", (r.stdout, r.stderr)


def check_class_actor():
    if sys.platform != "darwin":
        return
    source = r"""final class Owner {
    let counter = Counter()
}
actor Counter {
    var count = 0
    func next() -> Int {
        count += 1
        return count
    }
}
let first = Owner()
let second = Owner()
print(await first.counter.next())
print(await second.counter.next())
print(await first.counter.next())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n1\n2\n", (r.stdout, r.stderr)


def check_scoped_alias():
    source = r"""enum Scope {
    typealias Handler = @Sendable (Int) async throws -> Int
    @TaskLocal static var execute: Handler?
}
struct Entry {
    typealias ID = Int
    let value: ID
}
print(Scope.execute == nil, Entry(value: 5).value)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 5\n", (r.stdout, r.stderr)


def check_case_names():
    source = r"""enum Priority: String, CaseIterable {
    case automatic
    case high = "HIGH"
    case low
    static let names = allCases.map(\.rawValue)
}
print(Priority.names.joined(separator: ","))
print(Priority.allCases.map(\.rawValue)[1], Priority.allCases.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "automatic,HIGH,low\nHIGH 3\n", (r.stdout, r.stderr)


def check_enum_methods():
    source = r"""enum Effort: String {
    case high
    func fields(model: String, provider: String = "") -> String {
        fields(family: 1, model: model)
    }
    func fields(family: Int, model: String) -> String { model }
    func fields(family: String, model: String) -> String { family }
}
let level = Effort.high
print(level.fields(model: "first"))
print(level.fields(family: "second", model: "third"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "first\nsecond\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("family: Int", "family: String"))
    assert r.returncode != 0 and "duplicate method" in r.stderr, r.stderr

def check_filesetter():
    source = r"""public struct Settings {
    public fileprivate(set) var enabled = true
}
public final class Count {
    public fileprivate(set) var value = 0
}
var settings = Settings()
let counter = Count()
settings.enabled = false
counter.value = 5
print(settings.enabled, counter.value)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false 5\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        first, second = Path(tmp) / "Fields.swift", Path(tmp) / "Use.swift"
        decl, use = source.split("settings.enabled = false")
        first.write_text(decl)
        for statement in ["settings.enabled = false", "counter.value = 5"]:
            second.write_text(statement)
            r = compiler(first, second)
            assert r.returncode != 0 and "private" in r.stderr, r.stderr

def check_implicit_generic():
    source = r"""struct Store {
    func copy<T>(_ value: T) -> T { value }
}
print(Store().copy(42))
print(Store().copy("saved"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\nsaved\n", (r.stdout, r.stderr)


def check_effects_generic():
    source = r"""struct Store {
    func change<Result>(_ value: Result) async throws -> Result { value }
}
let item = Store()
print(try await item.change(42))
print(try await item.change("saved"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\nsaved\n", (r.stdout, r.stderr)


def check_static_enum():
    source = r"""enum Value: Equatable {
    case object([String: Value])
    case string(String)
    case null
}
enum Defaults {
    static let missing: Value = .null
    static let property: Value = .object([
        "type": .string("string"),
        "description": .string("hello"),
        "missing": .null,
    ])
}
print(Defaults.property == Value.object(["type": .string("string"), "description": .string("hello"), "missing": .null]))
print(Defaults.missing == Value.null, Defaults.property == Value.object([:]))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue false\n", (r.stdout, r.stderr)


def check_protocol_arity():
    source = r"""protocol Mode {
    func mode() -> Int
    func mode(for value: Int) -> Int
}
extension Mode {
    func mode() -> Int { return 2 }
    func mode(for value: Int) -> Int { return mode() + value }
}
struct Default: Mode { let id: Int }
struct Custom: Mode {
    let id: Int
    func mode(for value: Int) -> Int { return value + 1 }
    func mode() -> Int { return 8 }
}
func check(_ value: any Mode) {
    print(value.mode(), value.mode(for: 4))
}
check(Default(id: 1))
check(Custom(id: 2))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 6\n8 5\n", (r.stdout, r.stderr)
    invalid = "protocol P { func f() -> Int; func f() -> Int }"
    r = compiler("--lang=swift", "-e", invalid)
    assert r.returncode != 0 and "duplicate protocol method" in r.stderr, r.stderr

def check_static_math():
    source = r"""struct Constants {
    static let bytes = 64 * 1024 * 1024
    static let offset = 2 + 3 * (8 - 1) / 2
    static let remainder = -13 % 4
}
print(Constants.bytes, Constants.offset, Constants.remainder)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "67108864 12 -1\n", (r.stdout, r.stderr)
    for expr, error in [("9223372036854775807 + 1", "overflow"), ("1 / 0", "division by zero")]:
        r = compiler("--lang=swift", "-e", source.replace("64 * 1024 * 1024", expr))
        assert r.returncode != 0 and error in r.stderr, r.stderr

def check_dict_arrays():
    source = r"""var row = ["word": 2]
var rows: [[String: Int]] = []
rows.append(row)
row["word"] = 9
rows.append(row)
print(rows[0]["word"] ?? 0, rows[1]["word"] ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 9\n", (r.stdout, r.stderr)


def check_locale_test():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Voice {
    var language: String = Locale.current.identifier
}
let voice = Voice()
print(voice.language.isEmpty, voice.language == Locale.current.identifier)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_nested_keys():
    source = r"""struct Voice {
    static let settingNames = CodingKeys.allCases.map(\.rawValue)
    private enum CodingKeys: String, CodingKey, CaseIterable {
        case language, mode
    }
}
print(Voice.settingNames.joined(separator: ","))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "language,mode\n", (r.stdout, r.stderr)


def check_static_concat():
    source = r'''enum Prompt {
    static let first = """
        one
        """
    static let full = first + "\n\n" + """
        two
        """
    static let other = "prefix " + first
}
print(Prompt.full)
print(Prompt.other)
'''
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "one\n\ntwo\nprefix one\n", (r.stdout, r.stderr)


def check_isolated_protocol():
    source = r"""@MainActor protocol Speaker: AnyObject {
    func speak() -> Int
    func twice() -> Int
}
extension Speaker {
    func twice() -> Int { return speak() + speak() }
}
final class Test: Speaker {
    func speak() -> Int { return 7 }
}
let item: any Speaker = Test()
print(item.twice())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "14\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "func invalid(_ s: any Speaker) -> Int { return s.speak() }")
    assert r.returncode != 0 and "main actor isolation" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", source.replace("final class Test", "struct Test"))
    assert r.returncode != 0 and "requires a class" in r.stderr, r.stderr

def check_isolated_requirement():
    source = r"""protocol Factory {
    func normal() -> Int
    @MainActor func value() -> Int
}
extension Factory {
    @MainActor func value() -> Int { return normal() }
}
struct Example: Factory {
    let count: Int
    func normal() -> Int { return count }
}
func read(_ f: any Factory) -> Int { return f.normal() }
let factory: any Factory = Example(count: 9)
print(read(factory), factory.value())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "9 9\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("return f.normal()", "return f.value()"))
    assert r.returncode != 0 and "main actor isolation" in r.stderr, r.stderr

def check_refined_generic():
    source = r"""struct Item: Paged { let count: Int }
typealias Storage = Store<Item>
protocol Stored {}
protocol Identified: Stored {}
protocol Paged: Identified {}
struct Store<T: Stored> { let value: T }
let store: Storage = Store<Item>(value: Item(count: 12))
print(store.value.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "12\n", (r.stdout, r.stderr)


def check_c_callback_import():
    if sys.platform != "darwin":
        return
    with tempfile.TemporaryDirectory() as tmp:
        include = Path(tmp) / "Events" / "include"
        include.mkdir(parents=True)
        header = include / "events.h"
        header.write_text("""#include <stdint.h>
typedef void (*Event)(void *context, int event,
    const void *bytes, uint32_t count, uint32_t error);
""")
        source = """import Events
struct Hooks {
    static let event: Event = { context, event, bytes, count, error in
        if let context { print("context") }
        if let bytes { print("bytes") }
        print(event, count, error)
    }
}
Hooks.event(nil, -2, nil, 13, 27)
Hooks.event(UnsafeMutableRawPointer(bitPattern: 1), -2147483648, UnsafeRawPointer(bitPattern: 2), 4294967295, 0)
"""
        expected = "-2 13 27\ncontext\nbytes\n-2147483648 4294967295 0\n"
        args = ["-I", tmp, "--lang=swift", "-e", source]
        r = compiler(*args)
        assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
        exe = Path(tmp) / "callback"
        r = compiler("-o", exe, *args)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
        r = compiler(*args[:-1], source.replace("UnsafeMutableRawPointer", "UnsafeRawPointer"))
        assert r.returncode != 0, r.stdout
        header.write_text("typedef void (*Event)(double);")
        r = compiler(*args)
        assert r.returncode != 0 and "unsupported Swift module" in r.stderr, r.stderr


def check_c_enum_import():
    with tempfile.TemporaryDirectory() as tmp:
        include = Path(tmp) / "Events" / "include"
        include.mkdir(parents=True)
        header = include / "events.h"
        header.write_text("""#ifndef EVENTS_H
#define EVENTS_H
// enum { IGNORED };
enum { FIRST = 1, SECOND, END = 0x10, NEXT };
#ifdef OTHER
enum { OTHER_EVENT };
#endif
#endif
""")
        source = "import Events\nimport Events\nprint(FIRST, SECOND, NEXT)"
        r = compiler("-I", tmp, "--lang=swift", "-e", source)
        assert r.returncode == 0 and r.stdout == "1 2 17\n", (r.stdout, r.stderr)
        for hidden in ["OTHER_EVENT", "IGNORED"]:
            r = compiler("-I", tmp, "--lang=swift", "-e", source.replace("FIRST", hidden))
            assert r.returncode != 0, r.stdout
        header.write_text("enum { FIRST = 1 << 2 };")
        r = compiler("-I", tmp, "--lang=swift", "-e", source)
        assert r.returncode != 0 and "unsupported C enum expression" in r.stderr, r.stderr


def check_queue_test():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
final class Worker {
    let queue = DispatchQueue(label: "example.é")
}
let first = Worker()
let second = Worker()
let alias = first.queue
print(alias.label, first.queue === alias, first.queue === second.queue)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "example.é true false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_opaque_test():
    source = r"""final class Handle {
    var native: OpaquePointer?
}
let item = Handle()
print(item.native == nil)
item.native = OpaquePointer(bitPattern: 7)
print(item.native! == OpaquePointer(bitPattern: 7)!, item.native != OpaquePointer(bitPattern: 8))
item.native = OpaquePointer(bitPattern: 0)
print(item.native == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue true\ntrue\n", (r.stdout, r.stderr)


def check_timer_test():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
final class Request {
    var deadline: DispatchSourceTimer?
}
let item = Request()
let queue = DispatchQueue(label: "timer")
let timer = DispatchSource.makeTimerSource(queue: queue)
item.deadline = timer
timer.resume()
print(timer.isCancelled)
item.deadline?.cancel()
item.deadline = nil
print(timer.isCancelled)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_stored_closure():
    source = r"""enum Format {
    static let combine: @Sendable (Int, Int) -> Int = { a, b in a * 10 + b }
    static let answer: @Sendable () -> Int = { 42 }
    static let log: @Sendable (Int) -> Void = { number in print(number) }
}
print(Format.combine(1, 2), Format.answer())
Format.log(5)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "12 42\n5\n", (r.stdout, r.stderr)


def check_large_indirect_record():
    fields = "; ".join(f"var n{i} = {i}" for i in range(50))
    parts = "; ".join(f"var p{i} = Part()" for i in range(14))
    source = f"struct Part {{ {fields} }}\nstruct Wide {{ {parts} }}\n" + """
func read(_ value: Wide) -> Int { value.p13.n49 }
var item = Wide()
let copy = item
item.p13.n49 = 100
print(read(item), read(copy))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "100 49\n", (r.stdout, r.stderr)


def check_wide_receiver():
    fields = "; ".join(f"var n{i} = {i}" for i in range(42))
    source = "struct Part { " + fields + " }" + r"""
protocol Readable { func result(_ offset: Int) -> Int }
struct Wide: Readable {
    var a = Part()
    var b = Part()
    var c = Part()
    var e = Part()
    var d = Part()
    func result(_ offset: Int) -> Int { a.n0 + d.n41 + offset }
    mutating func change(_ n: Int) { d.n41 = n }
}
var wide = Wide()
let copy = wide
wide.change(88)
let reader: any Readable = wide
print(wide.result(2), copy.result(1), reader.result(3))
struct Store<T> {
    let count: Int
    func echo(_ value: T, plus: Int = 0) -> T { return value }
}
protocol Inspector { func inspect(_ value: Wide, _ extra: Int) -> Int }
struct Reader: Inspector {
    let offset: Int
    func inspect(_ value: Wide, _ extra: Int) -> Int { value.result(extra + offset) }
}
let result = Store<Wide>(count: 1).echo(wide, plus: 3)
print(Reader(offset: 2).inspect(result, 3))
let inspector: any Inspector = Reader(offset: 4)
print(inspector.inspect(copy, 5))
func delta(_ a: Wide, _ b: Wide, _ extra: Int) -> Int { a.d.n41 - b.d.n41 + extra }
print(delta(wide, copy, 2))
protocol Catalog {
    func inspect(_ record: Wide) -> Int
    func inspect(_ record: Wide, extra: Int) -> Int
}
extension Catalog {
    func inspect(_ record: Wide, extra: Int) -> Int { inspect(record) + extra }
}
struct CatalogImpl: Catalog {
    func inspect(_ record: Wide) -> Int { record.d.n41 }
}
let catalog: any Catalog = CatalogImpl()
print(catalog.inspect(wide, extra: 7))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "90 42 91\n93\n50\n49\n95\n", (r.stdout, r.stderr)


def check_generic_nil():
    source = r"""struct Store {
    func load<T>(_ value: T, onFailure: ((Int) -> Void)? = nil) throws -> T {
        onFailure?(3)
        return value
    }
}
func report(_ n: Int) { print(n) }
let store = Store()
print(try store.load(42))
print(try store.load(9, onFailure: report))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n3\n9\n", (r.stdout, r.stderr)


def check_generic_array_result():
    source = r"""func first<T>(_ items: [T]) -> T { items[0] }
struct Store {
    func load<T>(_ value: T, onFailure: ((Int) -> Void)? = nil) throws -> [T] {
        return [value]
    }
}
let store = Store()
print(first([1, 2]), first(["key", "other"]))
print(first(try store.load(4)), first(try store.load("done")))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 key\n4 done\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "func first<T>(_ xs: [T]) -> T { xs[0] }\nprint(first(3))")
    assert r.returncode != 0, r.stdout

def check_protocol_array():
    source = r"""protocol Tool { func run() -> Int }
struct First: Tool {
    let count: Int
    func run() -> Int { count }
}
struct Second: Tool {
    let count: Int
    func run() -> Int { count + 1 }
}
func makeTools() async throws -> [any Tool] {
    var tools: [any Tool] = [First(count: 2), Second(count: 5)]
    tools.append(First(count: 9))
    return tools
}
let tools = try await makeTools()
print(tools.count, tools[0].run(), tools[1].run(), tools[2].run())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 2 6 9\n", (r.stdout, r.stderr)


def check_float():
    source = r"""func embeddings() async throws -> [[Float]] {
    let v: [[Float]] = [[1.5, 2], [3.25, -0.5]]
    return v
}
let matrix = try await embeddings()
let x: Float = 16777216
print(x + 1 == x, Double(x) + 1 > Double(x))
let first = matrix[0]
let second = matrix[1]
print(Double(first[0] * second[0]) == 4.875, second[1] < 0, Float(2) == first[1])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\ntrue true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_ext():
    source = r"""extension String {
    fileprivate var nonempty: String? { isEmpty ? nil : self }
}
print("".nonempty ?? "fallback", "value".nonempty ?? "fallback")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "fallback value\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        first, second = Path(tmp) / "First.swift", Path(tmp) / "main.swift"
        first.write_text(source.split("print")[0] + 'func read() -> String { "first".nonempty ?? "" }')
        second.write_text('print("".nonempty ?? "other")')
        r = compiler(first, second)
        assert r.returncode != 0 and "no member" in r.stderr, r.stderr
        second.write_text('extension String { fileprivate var nonempty: String? { "second" } }\nprint(read(), "".nonempty ?? "")')
        r = compiler(first, second)
        assert r.returncode == 0 and r.stdout == "first second\n", (r.stdout, r.stderr)

def check_uuid_ext():
    source = r"""import Foundation
extension UUID {
    static func choose(_ first: UUID, other: UUID) -> UUID { first }
}
let item = UUID()
print(UUID.choose(item, other: UUID()) == item)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)


def check_struct_ext():
    source = r"""extension Settings {
    public var selected: String { name ?? "default" }
    var active: Bool { get { selected != "default" } }
}
struct Settings { let name: String? }
print(Settings(name: nil).selected, Settings(name: "swift").active)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "default true\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("var active", "var name"))
    assert r.returncode != 0 and "duplicate member" in r.stderr, r.stderr

def check_swift_result():
    source = r"""struct Problem: Error { let text: String }
struct Job {
    var outcome: Result<String, any Error>?
}
let value: Result<String, any Error> = .success("done")
let job = Job(outcome: value)
switch job.outcome! {
case .success(let text): print(text)
case .failure: print("unexpected")
}
let other: Result<Int, Problem> = .failure(Problem(text: "failed"))
switch other {
case .success(let number): print(number)
case .failure(let issue): print(issue.text)
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "done\nfailed\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "let bad: Result<Int, String> = .success(1)")
    assert r.returncode != 0 and "must conform to Error" in r.stderr, r.stderr

def check_protocol_static():
    source = r"""protocol Timed { var time: Int { get } }
extension Timed {
    static func precedes(_ lhs: Self, _ rhs: Self) -> Bool { lhs.time > rhs.time }
    static func records(of items: [Self]) -> [Self] { items }
    static func ordered(_ a: Self, _ b: Self) -> Bool { Self.precedes(a,b) }
}
protocol Refined: Timed {}
struct Chat: Refined { let time: Int }
struct Other: Timed { let id: String; let time: Int }
let a = Chat(time: 1)
let b = Chat(time: 4)
print(Chat.precedes(a,b), Chat.precedes(b,a))
let items = Other.records(of: [Other(id: "x", time: 6), Other(id: "y", time: 7)])
print(Other.ordered(items[1],items[0]), items[0].id)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false true\ntrue x\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_guard_continue():
    source = r"""func count(_ values: [Int]) -> Int {
    var byID: [Int: Int] = [:]
    var total = 0
    for value in values {
        guard let old = byID[value] else {
            let first = value + 1
            byID[value] = first
            continue
        }
        total += old
    }
    return total
}
print(count([1, 2, 1, 3, 2]))
var sum = 0
for i in 1...4 {
    switch i {
    case 2: continue
    default: sum += i
    }
}
var n = 0
while n < 4 {
    n += 1
    if n == 3 { continue }
    sum += n
}
print(sum)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5\n15\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("continue", "print(first)", 1))
    assert r.returncode != 0 and "guard else must exit" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", "let x = 1; x += 2")
    assert r.returncode != 0 and "immutable" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", "continue")
    assert r.returncode != 0 and "outside a loop" in r.stderr, r.stderr
    cleanup = """
final class Item {
    let n: Int
    init(_ n: Int) { self.n = n }
    deinit { print(n) }
}
for i in 1...3 {
    let item = Item(i)
    if i == 2 { continue }
    print(item.n)
}
"""
    r = compiler("--lang=swift", "-e", cleanup)
    assert r.returncode == 0 and r.stdout == "1\n1\n2\n3\n3\n", (r.stdout, r.stderr)

def check_array_map():
    source = r"""let ids = [2, 4, 1, 2]
let names: [Int: String] = [1: "one", 2: "two"]
let matches = ids.compactMap { names[$0] }
print(matches.joined(separator: ","))
let nums = ids.map { id in id + 2 }
print(nums.count, nums[0], nums[3])
let values: [Int] = []
print(values.compactMap { names[$0] }.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "two,one,two\n4 4 4\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_protocol_helper():
    source = r"""protocol Provider { func complete(_ x: Int, extra: Int) async throws -> Int }
extension Provider {
    func complete(_ x: Int) async throws -> Int { try await complete(x, extra: 4) }
    func name() -> String { "default" }
}
struct Local: Provider {
    func complete(_ x: Int, extra: Int) async throws -> Int { x + extra }
    func name() -> String { "local" }
}
let item = Local()
let provider: any Provider = item
print(try await provider.complete(5))
print(provider.name(), item.name())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "9\ndefault local\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_protocol_trailing():
    if sys.platform != "darwin":
        return
    source = r"""typealias Handler = @Sendable (Int) async -> Void
protocol Provider {
    func complete(_ x: Int, emit: @escaping Handler) async throws -> Int
}
extension Provider {
    func complete(_ x: Int) async throws -> Int {
        try await complete(x) { _ in }
    }
}
struct Local: Provider {
    func complete(_ x: Int, emit: @escaping Handler) async throws -> Int {
        await emit(x)
        return x + 1
    }
}
let item: any Provider = Local()
print(try await item.complete(6))
print(try await item.complete(7) { _ in })
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n8\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_coding_info():
    source = r"""import Foundation
extension CodingUserInfoKey {
    public static let directory = CodingUserInfoKey(rawValue: "chat.storage")!
}
var source = "chat.storage"
let key = CodingUserInfoKey(rawValue: source)!
source += "other"
print(key.rawValue, key == CodingUserInfoKey.directory)
var lookup: [CodingUserInfoKey: Int] = [:]
lookup[key] = 7
print(lookup[CodingUserInfoKey.directory] ?? 0, CodingUserInfoKey(rawValue: "") != nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "chat.storage true\n7 true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_value_inout():
    source = r"""struct Record { let text: String }
struct Store {
    static func merge<T>(_ items: [T], into destination: inout [T]) {
        for item in items { destination.append(item) }
    }
}
let incoming = [Record(text: "b"), Record(text: "c")]
var result = [Record(text: "a")]
let copy = result
Store.merge(incoming, into: &result)
print(result.count, copy.count, result[0].text, result[2].text)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 1 a c\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("var result", "let result"))
    assert r.returncode != 0 and "mutable" in r.stderr, r.stderr

def check_keypath():
    source = r"""struct Record {
    let name: String
    let id: String
}
struct Store {
    static func read<Value, ID: Hashable>(_ items: [Value], id: KeyPath<Value, ID>) -> ID {
        items[0][keyPath: id]
    }
}
let items = [Record(name: "alpha", id: "key")]
print(Store.read(items, id: \Record.id), Store.read(items, id: \Record.name))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "key alpha\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_protocol_getter():
    source = r"""protocol Tool {
    var requiresInternet: Bool { get }
    var name: String { get }
}
extension Tool {
    var requiresInternet: Bool { true }
    var name: String { "remote" }
}
struct Remote: Tool {}
struct Local: Tool {
    var requiresInternet: Bool { false }
    let name: String
}
let remote = Remote()
let local = Local(name: "offline")
let a: any Tool = remote
let b: any Tool = local
print(remote.requiresInternet, a.requiresInternet, a.name)
print(local.requiresInternet, b.requiresInternet, b.name)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true remote\nfalse false offline\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_session_shared():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func shared(_ session: URLSession) -> Bool { session === URLSession.shared }
let session = URLSession.shared
print(shared(session), session === URLSession.shared)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_builtin_extension():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
extension URLSession {
    func matches(other session: URLSession) async throws -> Bool { self === session }
}
extension String {
    func matches(other text: String) -> Bool { self == text }
}
let session = URLSession.shared
print(try await session.matches(other: URLSession.shared), "a".matches(other: "b"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_class_conformance():
    source = r"""extension Source: @unchecked Sendable, Readable {}
protocol Readable { func read() -> Int }
final class Source {
    func read() -> Int { 42 }
}
func accept<T: Sendable>(_ value: T) -> Bool { true }
let source = Source()
let reader: any Readable = source
print(accept(source), reader.read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 42\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("Sendable, Readable", "Sendable, Readable, Readable"))
    assert r.returncode != 0 and "duplicate conformance" in r.stderr, r.stderr

def check_int32():
    source = r"""final class Lock {
    let descriptor: Int32
    init(_ fd: Int32) { self.descriptor = fd }
}
let lock = Lock(-1)
let n = Int32(-49)
print(lock.descriptor, n < 0, Int(n / 2), -n, n % 3)
print(Int32.min, Int32.max, Int32(UInt32(10)) + 3)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-1 true -24 49 -1\n-2147483648 2147483647 13\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for invalid in ("-2147483649", "2147483648"):
        r = compiler("--lang=swift", "-e", "let v: Int32 = " + invalid)
        assert r.returncode != 0 and "out of range" in r.stderr, r.stderr

def check_session_task():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
final class Lifetime {
    let task: URLSessionTask
    init(_ task: URLSessionTask) { self.task = task }
    deinit { task.cancel() }
}
let url = URL(fileURLWithPath: "/tmp/example")
let one = URLSession.shared.dataTask(with: URLRequest(url: url))
let two = URLSession.shared.dataTask(with: url)
let owner = Lifetime(one)
print(owner.task.taskIdentifier == one.taskIdentifier, one.taskIdentifier != two.taskIdentifier)
two.cancel()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_closure_loop():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let lock = NSLock()
for i in 1...3 {
    lock.withLock {
        for j in 1...2 {
            if j == 1 { continue }
            print(j)
        }
    }
    if i == 2 { continue }
    print(i)
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n1\n2\n2\n3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_continuation_array():
    if sys.platform != "darwin":
        return
    source = r"""var waiters: [CheckedContinuation<Void, Never>] = []
await withCheckedContinuation { reply in
    waiters.append(reply)
    let resumed = waiters
    waiters = []
    for waiter in resumed { waiter.resume() }
}
print(waiters.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_optional_url():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
actor Store {
    let url: URL?
    init(url: URL? = nil) { self.url = url }
    func path() -> String { url?.path ?? "none" }
}
let empty = Store()
let local = Store(url: URL(fileURLWithPath: "/tmp/example"))
print(await empty.path(), await local.path())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "none /tmp/example\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_isolated_class():
    source = r"""actor Store {
    private let counter = Counter()
    func next() -> Int { counter.next() }
}
final class Counter {
    var count = 0
    func next() -> Int { count += 1; return count }
}
let left = Store()
let right = Store()
print(await left.next(), await left.next(), await right.next())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 2 1\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("var count = 0", "var count = 0; deinit { print(count) }"))
    assert r.returncode == 0 and r.stdout == "1 2 1\n2\n1\n", (r.stdout, r.stderr)

def check_actor_sendable_class():
    source = r"""final class Config: @unchecked Sendable {
    let n: Int
    init(_ n: Int) { self.n = n }
    deinit { print("released") }
}
actor Reader {
    let config: Config
    init(_ config: Config) { self.config = config }
    func read() -> Int { config.n }
}
let reader = Reader(Config(42))
print(await reader.read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\nreleased\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace(": @unchecked Sendable", ""))
    assert r.returncode != 0 and "must conform to Sendable" in r.stderr, r.stderr

def check_optional_protocol():
    source = r"""protocol Persistence: Sendable { func count() -> Int }
struct Memory: Persistence {
    let n: Int
    func count() -> Int { n }
}
actor Store {
    let persistence: (any Persistence)?
    init(persistence: (any Persistence)? = nil) { self.persistence = persistence }
    func count() -> Int { persistence?.count() ?? 0 }
}
let left = Store()
let right = Store(persistence: Memory(n: 9))
print(await left.count(), await right.count())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 9\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("Persistence: Sendable", "Persistence"))
    assert r.returncode != 0 and "must inherit Sendable" in r.stderr, r.stderr

def check_marker():
    source = r"""protocol Plugin: Sendable { func code() -> Int }
protocol Factory: Plugin {}
struct Local: Factory { func code() -> Int { 42 } }
struct Registered<Value: Sendable>: Sendable { let value: Value }
let factory: any Factory = Local()
let registered = Registered<any Factory>(value: factory)
print(registered.value.code())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("Plugin: Sendable", "Plugin"))
    assert r.returncode != 0 and "does not conform" in r.stderr, r.stderr

def check_decodable():
    source = r"""import Foundation
struct Item: Decodable { let id: String }
struct List: Decodable { var items: [Item] }
func accept<T: Decodable>(_ input: T) -> Bool { true }
let list = List(items: [Item(id: "example")])
print(accept(list), list.items[0].id)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true example\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("Item: Decodable", "Item"))
    assert r.returncode != 0 and "cannot synthesize Decodable" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", source + "let data = try JSONEncoder().encode(list)")
    assert r.returncode != 0 and "JSONEncoder requires" in r.stderr, r.stderr

def check_mutating_async():
    source = r"""struct Cursor {
    var position: Int
    mutating func next() async throws -> Int? {
        position += 1
        if position == 2 { throw CancellationError() }
        if position > 3 { return nil }
        return position
    }
}
func run() async {
    var cursor = Cursor(position: 0)
    for _ in 0..<4 {
        let n = try? await cursor.next()
        print(n ?? -1, cursor.position)
    }
}
await run()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 1\n-1 2\n3 3\n-1 4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for call, error in [("try? cursor.next()", "requires await"), ("await cursor.next()", "requires try")]:
        r = compiler("--lang=swift", "-e", source.replace("try? await cursor.next()", call))
        assert r.returncode != 0 and error in r.stderr, r.stderr

def check_async_sequence():
    source = r"""struct Numbers: AsyncSequence {
    typealias Element = Int
    let start: Int
    func makeAsyncIterator() -> Cursor { Cursor(position: start) }
}
struct Cursor: AsyncIteratorProtocol {
    var position: Int
    mutating func next() async throws -> Int? {
        position += 1
        if position > 2 { return nil }
        return position
    }
}
func run() async {
    let source = Numbers(start: 0)
    var it = source.makeAsyncIterator()
    while let n = try? await it.next() { print(n) }
}
await run()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for old, new, error in [
        ("Numbers: AsyncSequence", "Numbers<T>: AsyncSequence", "requires a concrete struct"),
        ("Element = Int", "Element = String", "inconsistent Element"),
        ("Cursor: AsyncIteratorProtocol", "Cursor", "returning an AsyncIteratorProtocol"),
        ("func next()", "func step()", "requires next()"),
        ("throws -> Int?", "throws -> Int", "return an optional"),
        ("func makeAsyncIterator()", "mutating func makeAsyncIterator()", "nonmutating"),
    ]:
        r = compiler("--lang=swift", "-e", source.replace(old, new))
        assert r.returncode != 0 and error in r.stderr, r.stderr

def check_ns_subclass():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
final class Item: NSObject {
    let code: Int
    init(_ n: Int) { self.code = n }
    deinit { print("released", code) }
}
final class Box: NSObject {
    let item: Item
    init(_ item: Item) { self.item = item }
}
func check() {
    let a = Item(17)
    let b = Item(23)
    let box = Box(a)
    print(a.isEqual(box.item), a.isEqual(b), a.hash == box.item.hash)
    print(box.item.code, b.code)
}
check()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false true\n17 23\nreleased 23\nreleased 17\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_protocol_ownership():
    source = r"""protocol Readable: AnyObject { func read() -> Int }
protocol Source: Readable {}
final class Pin: Source {
    let n: Int
    init(_ n: Int) { self.n = n }
    func read() -> Int { return n }
    deinit { print("released", n) }
}
final class Other: Source {
    func read() -> Int { return 11 }
    deinit { print("other") }
}
final class Holder {
    let value: any Readable
    init(_ value: any Source) { self.value = value }
}
func make() -> any Source { return Pin(7) }
func run() {
    var value: (any Readable)? = Other()
    if let current = value { print(current.read()) }
    value = nil
    let owner = Holder(make())
    print(owner.value.read())
}
run()
print("done")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "11\nother\n7\nreleased 7\ndone\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_session_delegate():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
final class Listener: NSObject, URLSessionDataDelegate, @unchecked Sendable {
    deinit { print("released") }
}
final class Observer: NSObject, URLSessionTaskDelegate, @unchecked Sendable {}
func observe(_ base: any URLSessionDelegate) { print("observed") }
func run() {
    let item = Listener()
    let data: any URLSessionDataDelegate = item
    let task: any URLSessionTaskDelegate = data
    observe(task)
    let other = Observer()
    print(other.conforms(to: URLSessionDataDelegate.self))
    print(item.conforms(to: URLSessionDelegate.self), item.conforms(to: URLSessionDataDelegate.self))
}
run()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "observed\nfalse\ntrue true\nreleased\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source.replace("Listener: NSObject,", "Listener:"))
    assert r.returncode != 0 and "requires an NSObject subclass" in r.stderr, r.stderr

def check_inherited_id():
    source = r"""protocol PinnableMessage: Identifiable {
    var isPinned: Bool { get set }
}
protocol NamedMessage: PinnableMessage { var title: String { get } }
struct Message: NamedMessage {
    let id: String
    var isPinned: Bool
    let title: String
}
struct Numbered: PinnableMessage {
    let id: Int
    var isPinned: Bool
}
func show<T: PinnableMessage>(_ item: T) { print(item.id, item.isPinned) }
show(Message(id: "abc", isPinned: true, title: "title"))
show(Numbered(id: 12, isPinned: false))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "abc true\n12 false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", "protocol Row: Identifiable {}; struct Plain { let x: Int }; struct Wrong: Row { let id: Plain }")
    assert r.returncode != 0 and "Hashable ID" in r.stderr, r.stderr

def check_date_defaults():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Record {
    let created: Date
    func forked(title: String? = nil, at date: Date = Date()) -> Bool { date > created }
}
func makeID(_ id: UUID = UUID()) -> UUID { id }
let epoch = Date(timeIntervalSince1970: 0)
let record = Record(created: epoch)
print(record.forked(), record.forked(at: epoch))
let id = makeID()
print(id == makeID(id), id == makeID())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false\ntrue false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_wide_pair():
    source = r"""struct Leaf {
    var a = 1
    var b = 2
    var c = 3
    var d = 4
}
struct Block {
    var a = Leaf()
    var b = Leaf()
    var c = Leaf()
    var d = Leaf()
}
struct Wide {
    var a = Block()
    var b = Block()
    var c = Block()
    var d = Block()
    var e = Block()
    var f = Block()
    var g = Block()
}
struct Pair {
    let n: Int
    init(_ a: Wide, _ b: Wide) { self.n = a.a.a.a + b.g.d.d }
}
struct Record {
    let n: Int
    init(_ left: Int, _ wide: Wide, _ right: Int) {
        self.n = left + wide.a.a.a + wide.g.d.d + right
    }
}
var wide = Wide()
wide.g.d.d = 11
print(Pair(wide, wide).n)
print(Record(2, wide, 3).n, wide.g.d.d)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "12\n17 11\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    larger = source.replace("var g = Block()", "var g = Block()\n    var h = Block()")
    r = compiler("--lang=swift", "-e", larger)
    assert r.returncode == 0 and r.stdout == "12\n17 11\n", (r.stdout, r.stderr)

def check_custom_decoder():
    source = r"""import Foundation
struct Number: Decodable {
    let n: Int
    init(from decoder: Decoder) throws {
        let container = try decoder.singleValueContainer()
        n = try container.decode(Int.self)
    }
}
func read(_ input: String) -> Int {
    let value = try? JSONDecoder().decode(Number.self, from: Data(input.utf8))
    return value?.n ?? -1
}
print(read("42"), read("false"), read("12x"))
struct Flag: Decodable {
    let enabled: Bool
    init(from decoder: any Decoder) throws {
        self.enabled = try decoder.singleValueContainer().decode(Bool.self)
    }
}
let flag = try? JSONDecoder().decode(Flag.self, from: Data("true".utf8))
print(flag?.enabled ?? false)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42 -1 -1\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source.replace("try container.decode", "container.decode"))
    assert r.returncode != 0 and "requires try" in r.stderr, r.stderr

def check_collection_defaults():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct History {
    var count: Int
    mutating func start(keeping keptIDs: Set<UUID> = [], titles: [String: String] = [:]) {
        count = keptIDs.count + titles.count
    }
}
var history = History(count: 0)
history.start()
print(history.count)
let id = UUID()
let keep: Set<UUID> = [id]
history.start(keeping: keep, titles: ["a": "test"])
print(history.count)
history.start()
print(history.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n2\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_process_environment():
    if sys.platform != "darwin":
        return
    source = """import Foundation
func read(environment: [String: String] = ProcessInfo.processInfo.environment) -> String {
    environment["CFABRIC_TEST"] ?? "missing"
}
let snapshot = ProcessInfo.processInfo.environment
print(read(), read(environment: [:]), snapshot["CFABRIC_ALT"] ?? "missing")
print(snapshot["CFABRIC_EMPTY"] == "")
"""
    env = {"CFABRIC_TEST": "café=tea", "CFABRIC_ALT": "other", "CFABRIC_EMPTY": ""}
    expected = "café=tea missing other\ntrue\n"
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "environment"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], env=env, text=True, timeout=10) == expected
        r = subprocess.run([str(CFABRIC), "--lang=swift", "-e", source], env=env,
                           capture_output=True, text=True, timeout=30)
        assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)


def check_failable_init():
    source = r"""struct Brief {
    let task: String
    init(task: String) { self.task = task }
    init?(arguments: [String: String]) {
        let task = arguments["task"] ?? ""
        guard !task.isEmpty else { return nil }
        self.init(task: task)
    }
}
print(Brief(arguments: [:])?.task ?? "empty")
print(Brief(arguments: ["task": "go"])?.task ?? "empty")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "empty\ngo\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enum_collection():
    source = r"""enum Value {
    case empty
    case object([String: Value])
    case array([Value])
}
struct Entry {
    let value: Value
    init(value: Value = .object([:])) { self.value = value }
    init(items: Value = .array([]), tag: Int) { self.value = items }
}
func inspect(_ value: Value) {
    switch value {
    case .empty: print("empty")
    case .object(let values): print("dict", values.count)
    case .array(let values): print("array", values.count)
    }
}
inspect(Entry().value)
inspect(Entry(tag: 1).value)
inspect(Entry(value: .empty).value)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "dict 0\narray 0\nempty\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for invalid in [".object([])", ".array([:])"]:
        r = compiler("--lang=swift", "-e", source.replace(".object([:])", invalid))
        assert r.returncode != 0, r.stdout

def check_uuid_default():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Message {
    let id: String
    init(id: String = UUID().uuidString) { self.id = id }
}
struct Reminder {
    let id: String
    init(id: String = UUID().uuidString.lowercased()) { self.id = id }
}
func make() -> Message { Message() }
let first = make()
let second = make()
let reminder = Reminder()
print(first.id.count, first.id != second.id, first.id == first.id.uppercased())
print(reminder.id.count, reminder.id == reminder.id.lowercased(), Message(id: "fixed").id)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "36 true true\n36 true fixed\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_context_init():
    source = r"""struct Options {
    let stream: Bool
    init(stream: Bool = true) { self.stream = stream }
}
struct Request {
    let options: Options
    init(options: Options = .init()) { self.options = options }
}
struct Wrapper { let request: Request }
let a = Request()
let b = Request(options: .init(stream: false))
let c = Wrapper(request: .init())
print(a.options.stream, b.options.stream, c.request.options.stream)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_member_default():
    source = r"""struct Limits {
    static let turns = 7
    static let tools = 4
    let model: Int
    let calls: Int
    init(model: Int = turns, calls: Int = Limits.tools) {
        self.model = model
        self.calls = calls
    }
}
let turns = 99
print(Limits().model, Limits(model: 3).model, Limits().calls, turns)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7 3 4 99\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_method_init_default():
    source = r"""struct Usage {
    let count: Int
    init(count: Int = 2) { self.count = count }
}
struct Policy {
    let cap: Int
    func remaining(usage: Usage = .init()) -> Int { cap - usage.count }
}
func used(_ usage: Usage = .init()) -> Int { usage.count }
let policy = Policy(cap: 9)
print(policy.remaining(), policy.remaining(usage: Usage(count: 4)), used())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7 5 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_shared_default():
    if sys.platform != "darwin":
        return
    source = r"""actor Host {
    static let shared = Host()
    var count: Int
    init() { self.count = 0 }
    func increment() -> Int { count += 1; return count }
}
struct Commands {
    let host: Host
    init(host: Host = .shared) { self.host = host }
    static func resolve(host: Host = .shared) -> Host { host }
}
let a = Commands()
let b = Commands()
let c = Commands(host: Host())
print(await a.host.increment(), await b.host.increment(), await c.host.increment())
let d = Commands.resolve()
let e = Commands.resolve(host: c.host)
print(await d.increment(), await e.increment())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 2 1\n3 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_getter_callback():
    source = r"""struct Listing {
    let item: ProcessInfo
    func line(describe: (ProcessInfo) -> String = \.summaryLine) -> String {
        describe(item)
    }
}
struct ProcessInfo {
    let title: String
    var summaryLine: String { title + "!" }
}
func alternate(_ item: ProcessInfo) -> String { item.title }
let l = Listing(item: ProcessInfo(title: "running"))
print(l.line(), l.line(describe: alternate))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "running! running\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source.replace('String { title + "!" }', 'Int { 3 }'))
    assert r.returncode != 0 and "does not match callback type" in r.stderr, r.stderr

def check_method_inout():
    source = r"""struct Listing {
    let title: String
    func append(into output: inout [String]) { output.append(title) }
    func twice(into output: inout [String]) {
        append(into: &output)
        append(into: &output)
    }
}
final class Test {
    func replace(_ values: inout [Int]) { values = [5, 6, 7] }
}
var lines: [String] = ["first"]
let old = lines
Listing(title: "next").twice(into: &lines)
print(old.count, lines.count, lines[2])
var values = [0]
Test().replace(&values)
print(values.count, values[2])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 3 next\n3 7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_outer_default():
    source = r"""enum Tools {
    static let start = "run"
    static let count = 10
    struct Args {
        static let count = 2
        let name: String
        let n: Int
        init(name: String = start, n: Int = count) {
            self.name = name
            self.n = n
        }
    }
}
let item = Tools.Args()
print(item.name, item.n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "run 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_numeric_default():
    source = r"""enum Limits {
    static let minimum = 5
    static let enabled = true
}
struct Budget {
    var count: Int
    mutating func add(_ n: Int = Limits.minimum, enabled: Bool = Limits.enabled) {
        if enabled { count += n }
    }
}
var budget = Budget(count: 2)
budget.add()
budget.add(1, enabled: false)
print(budget.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_named_default():
    source = r"""struct Request { let count: Int }
struct Tracker {
    var used: Int
    mutating func record(_ r: Request, estimate: (Request) -> Int = Costs.tokens) {
        used += estimate(r)
    }
}
enum Costs { static func tokens(_ r: Request) -> Int { r.count + 1 } }
func exact(_ r: Request) -> Int { r.count }
var tracker = Tracker(used: 0)
tracker.record(Request(count: 4))
tracker.record(Request(count: 4), estimate: exact)
print(tracker.used)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "9\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source.replace("tokens(_ r: Request) -> Int { r.count + 1 }", "tokens(_ r: Int) -> Int { r + 1 }"))
    assert r.returncode != 0 and "does not match callback type" in r.stderr, r.stderr

def check_overload_init():
    source = r"""struct Parsed { let name: String }
struct Call { let name: String }
struct Key {
    let name: String
    init(name: String) { self.name = name }
    init(_ value: Parsed) { self.init(name: value.name + " parsed") }
    init(_ value: Call) { self.init(name: value.name + " call") }
}
func make() -> Call { print("once"); return Call(name: "second") }
print(Key(Parsed(name: "first")).name)
print(Key(make()).name)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "first parsed\nonce\nsecond call\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source.replace("Key(make())", "Key(4)"))
    assert r.returncode != 0 and "no matching initializer" in r.stderr, r.stderr

def check_int_set():
    source = r"""let indexes = [3, 5, 3, -1]
let unique = Set(indexes)
var values: Set<Int> = [2, 2, 4]
let saved = values
print(unique.count, unique.contains(-1), values.count)
print(values.insert(3).inserted, values.insert(3).inserted)
print(values.union(unique).count, saved.contains(3))
print(values.remove(3) ?? 0, values.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 true 2\ntrue false\n5 false\n3 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dict_callback():
    if sys.platform != "darwin":
        return
    source = r"""func change(_ values: inout [String: String]) throws {
    values["new"] = "two"
}
func update(_ edit: (inout [String: String]) throws -> Void) throws -> Int {
    var values = ["old": "one"]
    let saved = values
    try edit(&values)
    print(saved.count, values["new"] ?? "missing")
    return values.count
}
let count = try? update(change)
print(count ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 two\n2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enum_payload():
    source = r"""enum Display {
    case all
    case lines(Int)
    case enabled(Bool)
    case scale(Double)
}
struct Options {
    let tools: Display
    let flag: Display
    let size: Display
    init(tools: Display = .lines(-2), flag: Display = .enabled(true), size: Display = .scale(1.5)) {
        self.tools = tools
        self.flag = flag
        self.size = size
    }
}
let item = Options()
func show(_ value: Display) {
    switch value {
    case .lines(let n): print(n)
    case .enabled(let b): print(b)
    case .scale(let d): print(d == 1.5)
    case .all: print("all")
    }
}
show(item.tools)
show(item.flag)
show(item.size)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-2\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_tuple():
    source = r"""func pair(_ name: String) -> (provider: Int, model: String) {
    (provider: 7, model: name + "!")
}
let first = pair("old")
let next = pair("new")
print(first.provider, first.model, next.model)
let plain = ("a", 1)
print(plain.0, plain.1)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7 old! new!\na 1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_data_default():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Document {
    let data: Data
    let extra: Data
    init(data: Data = Data("é{}".utf8), extra: Data = Data()) {
        self.data = data
        self.extra = extra
    }
}
let item = Document()
print(item.data.count, item.extra.count, Document(data: Data("x".utf8)).data.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 0 1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_foundation_regex():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Rule {
    let expression: NSRegularExpression
    init(pattern: String) throws {
        expression = try NSRegularExpression(pattern: pattern, options: [.caseInsensitive])
    }
}
func inspect(_ pattern: String) {
    guard let rule = try? Rule(pattern: pattern) else { print("invalid"); return }
    print(rule.expression.pattern, rule.expression.numberOfCaptureGroups)
}
inspect("(a)(b)")
inspect("[")
inspect(NSRegularExpression.escapedPattern(for: "a.b"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "(a)(b) 2\ninvalid\na\\.b 0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_outer_alias():
    if sys.platform != "darwin":
        return
    source = r"""actor Store {
    typealias Validation = @Sendable () -> Bool
    struct Snapshot {
        let valid: Validation
    }
    struct Nested {
        typealias Validation = Int
        let valid: Validation
    }
}
func accept() -> Bool { true }
let item = Store.Snapshot(valid: accept)
print(item.valid(), Store.Nested(valid: 42).valid)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_stored_data():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Iterator {
    var chunk = Data()
    mutating func add(_ byte: UInt8) { chunk.append(byte) }
}
var first = Iterator()
let second = Iterator()
first.add(65)
print(first.chunk.count, second.chunk.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source.replace("mutating func", "func"))
    assert r.returncode != 0 and "mutable storage" in r.stderr, r.stderr

def check_file_manager():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Archive {
    let manager: FileManager
    init(fileManager: FileManager = .default) throws { self.manager = fileManager }
    func exists(_ path: String, fileManager: FileManager = .default) -> Bool {
        fileManager.fileExists(atPath: path)
    }
}
let manager = FileManager.default
let archive = try! Archive()
print(manager === archive.manager)
print(archive.exists(manager.currentDirectoryPath))
print(archive.exists("/dev/null/nonexistent", fileManager: .default))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\nfalse\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_context_static():
    source = r"""struct Coding {
    let count: Int
    static let `default` = Coding(count: 12)
}
struct Record {
    let value: Int
    func encoded(coding: Coding = .default) -> Int { value + coding.count }
}
let item = Record(value: 3)
print(item.encoded(), item.encoded(coding: Coding(count: 4)), item.encoded())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "15 7 15\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source.replace("= .default", "= .missing"))
    assert r.returncode != 0 and "static constant" in r.stderr, r.stderr

def check_qualified_array_default():
    source = r"""struct Report {
    struct Metric {
        let rank: Int
        static let first = Metric(rank: 4)
        static let second = Metric(rank: 2)
        static let displayCases = [first, second]
    }
    func runs(metrics: [Metric] = Metric.displayCases) -> Int { metrics[0].rank }
}
let report = Report()
print(report.runs(), report.runs(metrics: [Report.Metric.second]))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_closure_default():
    if sys.platform != "darwin":
        return
    source = r"""struct Report {
    enum Style { case heading }
    func line(_ value: String, paint: (String, Style) -> String = { text, _ in text }) -> String {
        paint(value, .heading)
    }
}
func alternate(_ text: String, _ style: Report.Style) -> String { text + "!" }
let report = Report()
print(report.line("plain"), report.line("styled", paint: alternate))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "plain styled!\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_custom_hash():
    source = r"""struct Metric: Hashable {
    let id: String
    let compute: (Int) -> Int
    static func == (lhs: Metric, rhs: Metric) -> Bool { lhs.id == rhs.id }
    func hash(into hasher: inout Hasher) { hasher.combine(id) }
}
func scale(_ x: Int) -> Int { x + x }
func fixed(_ x: Int) -> Int { 42 }
func digest(_ item: Metric) -> Int {
    var hasher = Hasher()
    item.hash(into: &hasher)
    return hasher.finalize()
}
let a = Metric(id: "speed", compute: scale)
let b = Metric(id: "speed", compute: fixed)
let c = Metric(id: "time", compute: fixed)
print(digest(a) == digest(b), digest(a) != digest(c))
print(Set([a, b, c]).count, a == b)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\n2 true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for invalid in [source.replace("hash(into", "hash(using"), source.replace("inout Hasher", "Hasher")]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "cannot synthesize Hashable" in r.stderr, r.stderr

def check_substring_drop():
    source = r"""func trim(_ s: Substring, _ n: Int) -> String {
    String(s.dropLast(n))
}
let text = "é🐶abc"
print(trim(text.dropFirst(), 2))
print(String(text.dropFirst(2).dropLast()))
print(String(text.dropLast(0)))
print(String(text.dropFirst(9)) == "", trim(text.dropFirst(0), 30) == "", String("".dropLast()) == "")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "🐶a\nab\né🐶abc\ntrue true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enum_literal():
    source = r"""enum Value {
    case object([String: Value])
    case string(String)
}
struct Tool {
    let schema: Value
    init(schema: Value = .object(["type": .string("object")])) {
        self.schema = schema
    }
}
func inspect(_ tool: Tool) {
    switch tool.schema {
    case .object(let dict):
        guard let item = dict["type"] else { return }
        switch item {
        case .string(let s): print(s)
        default: break
        }
    default: break
    }
}
inspect(Tool())
inspect(Tool(schema: .object(["type": .string("custom")])))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "object\ncustom\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_constrained():
    source = r"""struct Store<T> { let value: T }
let first = Store<Int>(value: 7)
extension Store where T == Int {
    func load(onFailure: ((Int) -> Void)? = nil, offset: Int = 3) throws -> Int {
        return value + offset
    }
}
print(try! first.load())
print(try! Store<Int>(value: 9).load(offset: 5))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "10\n14\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_template_inout():
    source = r"""struct Workspace { var changes: Int }
struct Store<T> {
    let count: T
    func reset(_ n: inout Int) { n = 0 }
}
extension Store where T == Int {
    func commit(_ workspace: inout Workspace) throws {
        workspace.changes = count
    }
}
let store = Store<Int>(count: 19)
var workspace = Workspace(changes: 3)
try! store.commit(&workspace)
var number = 4
store.reset(&number)
print(workspace.changes, number)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "19 0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_opt_ext():
    source = r"""extension Optional where Wrapped == Int {
    func merging(_ other: Int?) -> Int? {
        guard let other else { return self }
        guard let current = self else { return other }
        return sum(current, other)
    }
    private func sum(_ lhs: Int, _ rhs: Int) -> Int { lhs + rhs }
}
extension Optional where Wrapped == Bool {
    func merging(_ other: Bool) -> Bool { self ?? other }
}
let a: Int? = 5
let b: Int? = nil
let c: Bool? = nil
print(a.merging(7) ?? -1, a.merging(b) ?? -1, b.merging(a) ?? -1, c.merging(true))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "12 5 5 true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source + "print(a.sum(2, 4))")
    assert r.returncode != 0 and "private extension method" in r.stderr, r.stderr


def check_array_protocol_extension():
    source = r"""protocol Tagged: Identifiable { var flag: Bool { get set } }
extension Array where Element: Tagged {
    var enabled: [Element] { filter(\.flag) }
    mutating func enable(_ id: Element.ID) -> Bool {
        guard let i = firstIndex(where: { $0.id == id }) else { return false }
        self[i].flag = true
        return true
    }
}
struct Row: Tagged { let id: Int; var flag: Bool }
var items = [Row(id: 1, flag: false)]
print(items.enable(1))
print(items.enabled.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n1\n", (r.stdout, r.stderr)
    for invalid in [source.replace("var items", "let items"), source.replace("Row: Tagged", "Row")]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0, invalid


def check_array_ext():
    source = r"""struct Part { let id: Int }
extension Array where Element == Part {
    fileprivate func total(plus extra: Int) -> Int {
        var result = extra
        for part in self { result += part.id }
        return result
    }
}
let parts = [Part(id: 5), Part(id: 9)]
print(parts.total(plus: 2))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "16\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
        first, second = Path(tmp) / "First.swift", Path(tmp) / "main.swift"
        first.write_text(source.split("print")[0])
        second.write_text("print(parts.total(plus: 2))")
        r = compiler(first, second)
        assert r.returncode != 0 and "total" in r.stderr, r.stderr
        second.write_text("extension Array where Element == Part { fileprivate func total(plus extra: Int) -> Int { extra } }\nprint(parts.total(plus: 2))")
        r = compiler(first, second)
        assert r.returncode == 0 and r.stdout == "2\n", (r.stdout, r.stderr)

def check_inout_param():
    source = r"""struct Chat { var id: Int }
struct Store<T> {
    let saved: T
    func restore(to chat: inout T) throws { chat = saved }
}
var chat = Chat(id: 1)
let store = Store<Chat>(saved: Chat(id: 19))
try! store.restore(to: &chat)
var number = 0
try! Store<Int>(saved: 5).restore(to: &number)
var text = "old"
try! Store<String>(saved: "new").restore(to: &text)
print(chat.id, number, text)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "19 5 new\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source + 'let other = Store<Bool>(saved: true)')
    assert r.returncode != 0 and "unsupported specialized inout" in r.stderr, r.stderr


def check_element_write():
    source = r"""struct Row { let id: Int; var flag: Bool }
var items = [Row(id: 1, flag: false), Row(id: 2, flag: false)]
let original = items
items[1].flag = true
print(items[0].flag, items[1].flag, original[1].flag, items[1].id)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false true false 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for invalid, error in [
        (source.replace("var items", "let items"), "mutable array"),
        (source.replace("var flag", "let flag"), "writable array element field"),
    ]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_predicate():
    source = r"""struct Row { let id: String; var flag: Bool }
let items = [Row(id: "a", flag: false), Row(id: "b", flag: true), Row(id: "a", flag: true)]
let selected = items.filter(\.flag)
print(selected.count, selected[0].id, selected[1].id)
let key = "a"
print(items.firstIndex(where: { $0.id == key }) ?? -1)
print(items.firstIndex(where: { $0.id == "c" }) ?? -1)
let none = items.filter { row in row.id == "c" }
print(none.count, none.firstIndex(where: { $0.flag }) ?? -1)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 b a\n0\n-1\n0 -1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_array_overload():
    source = r"""struct Totals { let count: Int; let extra: Int? }
extension Array where Element == Totals {
    func read(_ key: KeyPath<Totals, Int>) -> Int { self[0][keyPath: key] }
    func read(_ key: KeyPath<Totals, Int?>) -> Int { self[0][keyPath: key] ?? -1 }
}
let rows = [Totals(count: 4, extra: nil)]
print(rows.read(\Totals.count), rows.read(\Totals.extra))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 -1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source.replace("KeyPath<Totals, Int?>", "KeyPath<Totals, Int>"))
    assert r.returncode != 0 and "duplicate extension method" in r.stderr, r.stderr


def check_fold():
    source = r"""let values = [1, 2, 3]
print(values.reduce(10) { $0 - $1 })
print(values.reduce(true) { $0 && $1 > 0 })
let fractions = [0.25, 0.75]
print(fractions.reduce(0.0) { $0 + $1 } == 1.0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_home():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Home {
    static func resolve(environment: [String: String] = ProcessInfo.processInfo.environment,
                        homeDirectory: URL = URL(fileURLWithPath: NSHomeDirectory(), isDirectory: true)) -> URL {
        homeDirectory
    }
}
func root(_ url: URL = URL(fileURLWithPath: "/tmp", isDirectory: true)) -> URL { url }
let home = Home.resolve()
print(home.path == NSHomeDirectory(), home.hasDirectoryPath, home.path.hasPrefix("/"))
print(Home.resolve(homeDirectory: root()).path)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true true\n/tmp\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_variadic():
    source = r"""enum Stats {
    static func count(_ values: Int?...) -> Int { values.compactMap { $0 }.count }
    static func pairs(_ items: (String, Int)...) -> Int { items.count }
}
func sum(_ start: Int, adding values: Int...) -> Int {
    values.reduce(start) { $0 + $1 }
}
print(Stats.count(), Stats.count(2, nil, 1))
print(Stats.pairs(("a", 1), ("b", 2)))
print(sum(7), sum(1, adding: 2, 3))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 2\n2\n7 6\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for invalid in ["sum(7, 1)", "sum(7, adding: 1, adding: 2)", "Stats.count(true)"]:
        r = compiler("--lang=swift", "-e", source + "print(" + invalid + ")")
        assert r.returncode != 0, invalid


def check_enum_arg():
    source = r"""enum Strategy: String { case parallel, balanced }
enum Mode { case value(Int); case idle }
struct Tools {
    static func strategy(_ mode: Strategy = .balanced) -> String { mode.rawValue }
}
func idle(_ mode: Mode = Mode.idle) -> Bool {
    switch mode {
    case .idle: return true
    default: return false
    }
}
print(Tools.strategy(), Tools.strategy(Strategy.parallel), idle(), idle(Mode.value(3)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "balanced parallel true false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    r = compiler("--lang=swift", "-e", source.replace("Mode = Mode.idle", "Mode = .value"))
    assert r.returncode != 0 and "requires a payload" in r.stderr, r.stderr


def check_named_callback():
    if sys.platform != "darwin":
        return
    source = r"""func call(_ value: Int, announce: @escaping @Sendable (_ id: Int, _ flag: Bool) async -> Void = { _, _ in }) async {
    await announce(value, true)
}
func show(_ number: Int, _ enabled: Bool) async { print(number, enabled) }
await call(1)
await call(9, announce: show)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "9 true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_extrema():
    source = r"""let a = [-1, 4, -7, 2]
let empty: [Int] = []
print(a.min() ?? 0, a.max() ?? 0)
print(empty.min() == nil, empty.max() == nil, [5].max() ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-7 4\ntrue true 5\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_isolated_param():
    if sys.platform != "darwin":
        return
    source = r"""actor Counter {
    var count = 0
    func add(_ n: Int) -> Int { count += n; return count }
    func read() -> Int { count }
}
struct Actions {
    static func add(_ n: Int, to counter: isolated Counter) -> Int {
        let old = counter.read()
        let updated = counter.add(n)
        counter.count = updated + 1
        return old
    }
}
let a = Counter()
let b = Counter()
print(await Actions.add(3, to: a), await Actions.add(4, to: a), await Actions.add(5, to: b))
print(await a.read(), await b.read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 4 0\n9 6\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for invalid, error in [
        (source.replace("await Actions.add", "Actions.add"), "top-level await"),
        (source.replace("isolated Counter", "isolated Int"), "requires an actor"),
        (source.replace("_ n: Int, to", "_ n: isolated Counter, to"), "one isolated actor"),
        (source.replace("to counter: isolated Counter", "to counter: isolated Counter, other: Counter")
               .replace("counter.read()", "other.read()"), "calling an actor method"),
    ]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_value_slice():
    source = r"""struct Message { var id: Int }
func turn(_ items: [Message], _ start: Int) -> ArraySlice<Message> {
    if items.isEmpty { return items[...] }
    return items[start...]
}
var items = [Message(id: 1), Message(id: 2), Message(id: 3)]
let tail = turn(items, 1)
items[1].id = 4
print(tail.startIndex, tail.endIndex, tail.count, tail[1].id, items[1].id)
var total = 0
for item in tail { total += item.id }
print(total, tail[1..<2].count, tail[2...2][2].id)
print(turn(items, 3).isEmpty)
let empty: [Message] = []
print(turn(empty, 0).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 3 2 2 4\n5 1 3\ntrue\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_calendar_day():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func same(_ a: Date, _ b: Date, calendar: Calendar = .current) -> Bool {
    calendar.isDate(a, inSameDayAs: b)
}
let a = Date(timeIntervalSince1970: 1700000000)
let b = a.addingTimeInterval(172800)
print(same(a, a), same(a, b, calendar: Calendar.current))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_calendar_math():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let cal = Calendar.current
let d = Date(timeIntervalSince1970: 1700000000.25)
let earlier = cal.date(byAdding: .weekOfYear, value: -1, to: d)!
let later = cal.date(byAdding: .day, value: 7, to: earlier)!
print(d == later, earlier < d, cal.component(.year, from: d) == cal.component(.year, from: earlier))
print(cal.date(byAdding: .second, value: 30, to: d)!.timeIntervalSince(d) == 30)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true true\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_calendar_week():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let now = Date(timeIntervalSince1970: 1700000000)
let week = Calendar.current.dateInterval(of: .weekOfYear, for: now)!
print(week.contains(now), week.contains(week.start), week.contains(week.end))
print(week.duration > 0, week.contains(week.end.addingTimeInterval(1)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true true\ntrue false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_date_format():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func formatter(_ format: String) -> DateFormatter {
    let f = DateFormatter()
    f.calendar = Calendar.current
    f.dateFormat = format
    return f
}
let d = Date(timeIntervalSince1970: 1700000000)
let f = formatter("'fixed'")
print(f.string(from: d))
f.dateFormat = "'changed'"
print(f.string(from: d))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "fixed\nchanged\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_calendar_locale():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let f = DateFormatter()
f.timeZone = Calendar.current.timeZone
f.locale = Locale(identifier: "en_US_POSIX")
f.dateFormat = "yyyy"
print(f.string(from: Date(timeIntervalSince1970: 1700000000)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2023\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_iso_style():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let d = Date(timeIntervalSince1970: 1700000000.125)
let style = Date.ISO8601FormatStyle(includingFractionalSeconds: true)
let text = style.format(d)
print(text, Date.ISO8601FormatStyle().format(d))
let roundtrip = try! style.parse(text)
let bad = try? style.parse("invalid")
print(roundtrip == d, bad == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2023-11-14T22:13:20.125Z 2023-11-14T22:13:20Z\ntrue true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_custom_date():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Coding {
    static func encodeDate(_ date: Date, to encoder: Encoder) throws {
        var container = encoder.singleValueContainer()
        try container.encode(Date.ISO8601FormatStyle(includingFractionalSeconds: true).format(date))
    }
}
let encoder = JSONEncoder()
encoder.dateEncodingStrategy = .custom(Coding.encodeDate)
let value = Date(timeIntervalSince1970: 1700000000.125)
let data = try! encoder.encode(value)
FileHandle.standardOutput.write(data)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "\"2023-11-14T22:13:20.125Z\"", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_signed64():
    source = r"""func allocated(_ blocks: Int64, _ extra: Int) -> Int64? {
    var bytes: Int64 = 0
    bytes += blocks * 512
    return bytes + Int64(extra)
}
print(allocated(10000000, -1)!)
print(Int64.min, Int64.max)
print(Int(Int64("-42")!))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5119999999\n-9223372036854775808 9223372036854775807\n-42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_duration_units():
    source = r"""func adjusted(_ timeout: Duration) -> Duration {
    return timeout - .milliseconds(50)
}
let delay: Duration = .seconds(1)
print(adjusted(delay) == .microseconds(950000))
print(Duration.nanoseconds(-1) < .seconds(0))
print(delay + .seconds(1) == .milliseconds(2000))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_clock_deadline():
    if sys.platform != "darwin":
        return
    source = r"""func next(_ start: ContinuousClock.Instant, timeout: Duration = .seconds(60)) -> ContinuousClock.Instant {
    let deadline = start.advanced(by: timeout)
    return min(deadline, start.advanced(by: .milliseconds(100)))
}
let start = ContinuousClock().now
print(next(start) == start + .milliseconds(100))
print(next(start, timeout: Duration.milliseconds(5)) == start + .milliseconds(5))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_static_string_default():
    source = r"""enum Policy {
    static let message = "ok"
    static func text(_ s: String = Policy.message) -> String { return s }
}
print(Policy.text(), Policy.text("explicit"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "ok explicit\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_sendable():
    source = r"""func missing(_ onFound: (@MainActor @Sendable (Int) -> Void)? = nil) -> Bool {
    return onFound == nil
}
func reversed(_ action: (@Sendable @MainActor () -> Void)? = nil) -> Bool {
    return action == nil
}
print(missing(), reversed())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_uint32_ranges():
    source = r"""func bounds(_ low: UInt32, _ high: UInt32) -> ClosedRange<UInt32> {
    return low...high
}
let values = bounds(4294967294, 4294967295)
print(values.contains(4294967295), values.contains(1))
for element in values {
    let n: UInt32 = element
    print(Int(n))
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false\n4294967294\n4294967295\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_session_defaults():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func shared(_ first: URLSession = .shared, _ second: URLSession = URLSession.shared) -> Bool {
    first === second
}
print(shared(), shared(URLSession.shared))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_member_default():
    source = r"""enum Quote {
    static let width = 40
    static let marker = ">"
    static func show(_ count: Int = width, _ prefix: String = marker) {
        print(prefix, count)
    }
}
let width = 7
Quote.show()
Quote.show(width, "!")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "> 40\n! 7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_span_array():
    source = r"""func spans(_ text: String) -> [Range<String.Index>] {
    var result: [Range<String.Index>] = []
    let middle = text.index(after: text.startIndex)
    result.append(text.startIndex..<middle)
    result.append(middle..<text.endIndex)
    return result
}
let text = "猫tail"
let parts = spans(text)
print(parts.count)
for part in parts { print(String(text[part])) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n猫\ntail\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_index_writeback():
    source = r"""func step(_ text: String, from index: inout String.Index) {
    index = text.index(after: index)
}
let text = "猫ab"
var cursor = text.startIndex
step(text, from: &cursor)
print(text[cursor])
step(text, from: &cursor)
print(text[cursor])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a\nb\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_writeback():
    source = r"""func append(_ segment: Substring, visible: inout String, count: inout Int) {
    visible += segment
    count += 1
}
var visible = "猫"
var count = 0
let text = "ab"
let part = text[text.startIndex..<text.endIndex]
let old = visible
append(part, visible: &visible, count: &count)
print(visible, count, old)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "猫ab 1 猫\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_form_index():
    source = r"""func advance(_ text: String, from cursor: inout String.Index) {
    text.formIndex(after: &cursor)
}
let text = "猫ab"
var cursor = text.startIndex
advance(text, from: &cursor)
print(text[cursor])
text.formIndex(before: &cursor)
print(text[cursor])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a\n猫\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_accumulation():
    source = r"""func accumulate(_ lhs: inout Int?, _ rhs: Int?) {
    if let rhs { lhs = (lhs ?? 0) + rhs }
}
var total: Int? = nil
accumulate(&total, nil)
print(total == nil)
accumulate(&total, 10)
accumulate(&total, nil)
accumulate(&total, 4)
print(total!)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n14\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_http_status():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func redirect(_ response: HTTPURLResponse) -> Bool {
    [301, 302, 303, 307, 308].contains(response.statusCode)
}
let url = URL(fileURLWithPath: "/tmp/example")
let response = HTTPURLResponse(url: url, statusCode: 307, httpVersion: "HTTP/1.1", headerFields: nil)!
print(response.statusCode, redirect(response))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "307 true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_http_headers():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let url = URL(fileURLWithPath: "/tmp/example")
let response = HTTPURLResponse(url: url, statusCode: 302, httpVersion: nil,
    headerFields: ["Location": "/next", "X-Test": "ok"])!
print(response.value(forHTTPHeaderField: "location") ?? "-")
print(response.value(forHTTPHeaderField: "X-Test") ?? "-")
print(response.value(forHTTPHeaderField: "Missing") == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "/next\nok\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_set_writeback():
    source = r"""func mark(_ name: String, used: inout Set<String>) -> Bool {
    if used.contains(name) { return false }
    used.insert(name)
    return true
}
var used = Set<String>()
print(mark("a", used: &used))
let previous = used
print(mark("b", used: &used))
print(mark("a", used: &used))
print(used.count, previous.count, previous.contains("b"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\nfalse\n2 1 false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_int_bound_defaults():
    source = r"""func clip(_ text: String, maxLength: Int = .max, low: Int = Int.min) -> Bool {
    text.count <= maxLength && low == Int.min
}
print(clip("hello"), clip("hello", maxLength: 3))
print(Int.max)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false\n9223372036854775807\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_url_error():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func failure(_ code: URLError.Code) -> URLError { URLError(code) }
let code: URLError.Code = .timedOut
print(failure(code).code == .timedOut, URLError(.badURL).code.rawValue)
print(URLError.Code.cancelled.rawValue)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true -1000\n-999\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_data_reply():
    source = r"""import Foundation
struct Packet: Sendable { let bytes: Data }
actor Relay {
    func echo(_ packet: Packet) -> Packet { packet }
}
let relay = Relay()
var bytes = Data("abc".utf8)
let first = await relay.echo(Packet(bytes: bytes))
bytes.append(Data("d".utf8))
let second = await relay.echo(Packet(bytes: bytes))
print(first.bytes.count, second.bytes.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_fp_reply():
    source = r"""struct Timing: Sendable { let seconds: Double; let weight: Float }
actor Recorder {
    func matches(_ x: Double) -> Int { if x == 1.5 { return 7 }; return 0 }
    func record(_ timing: Timing) async throws -> Timing { timing }
}
let recorder = Recorder()
let result = try! await recorder.record(Timing(seconds: -2.25, weight: 0.125))
print(await recorder.matches(1.5))
print(result.seconds == -2.25, result.weight == 0.125)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\ntrue true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_dict_reply():
    source = r"""struct Metadata: Sendable { let info: [String: String] }
actor Recorder {
    func record(_ item: Metadata) async throws -> Metadata { item }
}
let recorder = Recorder()
var dict = ["key": "first"]
let first = try! await recorder.record(Metadata(info: dict))
dict["key"] = "second"
let second = try! await recorder.record(Metadata(info: dict))
print(first.info["key"] ?? "-", second.info["key"] ?? "-")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "first second\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enum_arg_literal():
    source = r"""enum Value {
    case object([String: Value])
    case number(Int)
}
func count(_ value: Value = .object([:])) -> Int {
    switch value {
    case .object(let dict): return dict.count
    case .number(let n): return n
    }
}
func value(_ input: Value = Value.number(7)) -> Int { count(input) }
print(count(), value(), count(.number(3)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 7 3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_array_reply():
    source = r"""struct Tool: Sendable { let name: String }
actor Catalog {
    func definitions(_ name: String) throws -> [Tool] {
        [Tool(name: name)]
    }
}
let catalog = Catalog()
let first = try! await catalog.definitions("first")
let second = try! await catalog.definitions("second")
print(first[0].name, second[0].name)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "first second\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_wide_actor_reply():
    source = r"""struct Row: Sendable {
    let n0: Int
    let n1: Int
    let n2: Int
    let n3: Int
    let n4: Int
    let n5: Int
    let n6: Int
    let n7: Int
    let n8: Int
    let n9: Int
    let n10: Int
    let n11: Int
    let n12: Int
}
struct Reply: Sendable {
    let r0: Row
    let r1: Row
    let r2: Row
    let r3: Row
    let r4: Row
    let r5: Row
    let r6: Row
    let r7: Row
    let r8: Row
    let r9: Row
}
actor Runtime {
    func run() async throws -> Reply {
        let row = Row(n0: 0, n1: 1, n2: 2, n3: 3, n4: 4, n5: 5, n6: 6, n7: 7, n8: 8, n9: 9, n10: 10, n11: 11, n12: 12)
        return Reply(r0: row, r1: row, r2: row, r3: row, r4: row, r5: row, r6: row, r7: row, r8: row, r9: row)
    }
}
let runtime = Runtime()
let result = try! await runtime.run()
print(result.r0.n0, result.r9.n12)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 12\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_writeback():
    source = r"""struct State: Sendable { var count: Int; var flag: Bool }
actor Runner {
    func advance(_ state: inout State, _ n: inout Int) async throws -> Int {
        state.count += 2
        n += 1
        if state.flag { throw CancellationError() }
        state.flag = true
        return state.count
    }
}
let runner = Runner()
if true {
var state = State(count: 0, flag: false)
var n = 0
let first = try! await runner.advance(&state, &n)
print(first, state.count, state.flag, n)
let other = try? await runner.advance(&state, &n)
print(other == nil, state.count, n)
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 2 true 1\ntrue 4 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_protocol_args():
    source = r"""protocol Provider: Sendable { func code() -> Int }
struct Local: Provider { let n: Int; func code() -> Int { n } }
actor Runner {
    func call(_ provider: any Provider) -> Int { provider.code() }
}
let runner = Runner()
let provider: any Provider = Local(n: 30)
print(await runner.call(provider))
print(await runner.call(Local(n: 42)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "30\n42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_value_results():
    source = r"""struct Route: Sendable { let name: String }
enum Outcome: Sendable { case text(String) }
actor Catalog {
    func find(_ hit: Bool) async throws -> Route? {
        if hit { return Route(name: "local") }
        return nil
    }
    func modes() -> [String: Int] { ["main": 3] }
    func names() -> Set<String> { ["one", "two"] }
    func result() -> Outcome { .text("ok") }
}
let catalog = Catalog()
let found = try! await catalog.find(true)
let absent = try! await catalog.find(false)
let modes = await catalog.modes()
let names = await catalog.names()
print(found!.name, absent == nil, modes["main"] ?? 0, names.count)
switch await catalog.result() { case .text(let s): print(s) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "local true 3 2\nok\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_handle_reply():
    source = r"""final class Config: @unchecked Sendable {
    let n: Int
    init(_ n: Int) { self.n = n }
    deinit { print("released") }
}
struct Settings: Sendable { let config: Config }
actor Box {
    func echo(_ settings: Settings) -> Settings { settings }
    func owner(_ box: Box?) -> Box? { box }
    func count() -> Int { 42 }
}
let box = Box()
if true {
    let value = await box.echo(Settings(config: Config(7)))
    print(value.config.n)
}
let owner = await box.owner(box)
let other = owner!
print(await other.count())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\nreleased\n42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_generic_actor_effects():
    source = r"""actor Relay {
    func echo<T: Sendable>(_ value: T) async throws -> T { value }
}
let relay = Relay()
let flag = try! await relay.echo(true)
let message = try! await relay.echo("okay")
print(flag, message)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true okay\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_window():
    source = r"""struct Window: Sendable { let range: Range<Int> }
actor Transcript {
    func page(_ range: Range<Int>) async throws -> Window? { Window(range: range) }
}
let transcript = Transcript()
let page = try! await transcript.page(3..<9)
print(page!.range.lowerBound, page!.range.upperBound)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 9\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_async_handles():
    if sys.platform != "darwin":
        return
    source = r"""actor Events {
    func events() -> AsyncStream<Int> {
        let pair = AsyncStream<Int>.makeStream()
        pair.continuation.yield(7)
        pair.continuation.finish()
        return pair.stream
    }
    func echo(_ handle: Task<Int, Never>) -> Task<Int, Never>? { handle }
}
let source = Events()
let events = await source.events()
if true {
var iter = events.makeAsyncIterator()
let value = await iter.next()
print(value!)
}
let task = Task { 42 }
let result = await source.echo(task)
print(await result!.value)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_enum_default():
    source = r"""enum State { case running; case idle }
actor Supervisor {
    func running(_ state: State? = .running) -> Bool { state != nil }
}
let manager = Supervisor()
print(await manager.running())
print(await manager.running(nil))
func check(_ state: State? = State.idle) -> Bool { state != nil }
print(check())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_generic_actor_writeback():
    source = r"""actor Registry {
    func record<T: Sendable>(_ value: T, into items: inout [String: Int]) throws {
        items["key"] = 7
    }
}
let registry = Registry()
if true {
    var items: [String: Int] = [:]
    try! await registry.record("item", into: &items)
    print(items["key"] ?? 0)
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_generic_dictionary():
    source = r"""actor Registry {
    struct Entry<T: Sendable>: Sendable { let value: T }
    func record<T: Sendable>(_ entry: T, into items: inout [String: Entry<T>]) throws {
        items["key"] = Entry(value: entry)
    }
}
let registry = Registry()
if true {
    var items: [String: Registry.Entry<Int>] = [:]
    try! await registry.record(42, into: &items)
    print(items["key"]!.value)
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_postings():
    source = r"""struct Index: Sendable { let entries: [String: [Int]] }
actor Store {
    func snapshot(_ index: Index) -> Index { index }
}
var numbers = [2, 4]
var map: [String: [Int]] = [:]
map["first"] = numbers
numbers[0] = 9
let store = Store()
let result = await store.snapshot(Index(entries: map))
let saved = result.entries["first"]!
print(saved[0], saved.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_throwing_class():
    source = r"""final class Reader {
    let n: Int
    init(_ n: Int) throws {
        if n < 0 { throw CancellationError() }
        self.n = n
    }
}
func make(_ n: Int) throws -> Reader { try Reader(n) }
let missing = try? make(-1)
let ok = try! make(9)
print(missing == nil, ok.n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 9\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_throwing_cleanup():
    source = r"""final class Child {
    deinit { print("child") }
}
final class Owner {
    let child: Child
    let n: Int
    init(_ n: Int) throws {
        self.child = Child()
        if n < 0 { throw CancellationError() }
        self.n = n
        if n == 0 { throw CancellationError() }
    }
    deinit { print("owner") }
}
let early = try? Owner(-1)
print(early == nil)
let late = try? Owner(0)
print(late == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "child\ntrue\nowner\nchild\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_session_disposition():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func disposition(_ d: URLSession.ResponseDisposition) -> Int { d.rawValue }
func choice(_ c: URLSession.AuthChallengeDisposition) -> Int { c.rawValue }
print(disposition(.allow), disposition(.cancel))
print(choice(.performDefaultHandling), choice(.rejectProtectionSpace))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 0\n1 3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_session_callback_types():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func empty(_ challenge: URLAuthenticationChallenge?, _ credential: URLCredential?,
           _ client: (any URLProtocolClient)?) -> Bool {
    challenge == nil && credential == nil && client == nil
}
func authenticate(_ challenge: URLAuthenticationChallenge,
    completionHandler: @escaping @Sendable (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
    completionHandler(.performDefaultHandling, nil)
}
print(empty(nil, nil, nil))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_wide_class_init():
    source = r"""struct Row: Sendable {
    let n0: Int
    let n1: Int
    let n2: Int
    let n3: Int
    let n4: Int
    let n5: Int
    let n6: Int
    let n7: Int
    let n8: Int
    let n9: Int
    let n10: Int
    let n11: Int
    let n12: Int
}
struct Reply: Sendable {
    let r0: Row
    let r1: Row
    let r2: Row
    let r3: Row
    let r4: Row
    let r5: Row
    let r6: Row
    let r7: Row
    let r8: Row
    let r9: Row
}
final class Box {
    let stored: Reply?
    init(_ x: Reply? = nil) { self.stored = x }
}
let row = Row(n0: 0, n1: 1, n2: 2, n3: 3, n4: 4, n5: 5, n6: 6, n7: 7, n8: 8, n9: 9, n10: 10, n11: 11, n12: 12)
let reply = Reply(r0: row, r1: row, r2: row, r3: row, r4: row, r5: row, r6: row, r7: row, r8: row, r9: row)
print(Box().stored == nil, Box(reply).stored!.r9.n12)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 12\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_guarded_encoder():
    source = r"""import Foundation
enum Failure: Error { case partial }
struct Page: Encodable {
    let cursor: Int?
    let rows: [Int]
    enum CodingKeys: String, CodingKey { case rows }
    func encode(to encoder: Encoder) throws {
        guard cursor == nil else { throw Failure.partial }
        var c = encoder.container(keyedBy: CodingKeys.self)
        if !rows.isEmpty { try c.encode(rows, forKey: .rows) }
    }
}
let failed = try? JSONEncoder().encode(Page(cursor: 1, rows: [3]))
let empty = try! JSONEncoder().encode(Page(cursor: nil, rows: []))
let full = try! JSONEncoder().encode(Page(cursor: nil, rows: [3]))
print(failed == nil, empty.count, full.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 2 12\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_custom_decoder_keys():
    source = r"""import Foundation
struct Record: Codable {
    let value: Int
    let transient: Int
    enum CodingKeys: String, CodingKey { case value }
    init(from decoder: Decoder) throws {
        let c = try decoder.singleValueContainer()
        value = try c.decode(Int.self)
        transient = 5
    }
}
let item = try! JSONDecoder().decode(Record.self, from: Data("4".utf8))
let data = try! JSONEncoder().encode(item)
print(item.value, item.transient, data.count)
struct Summary: Decodable {
    let count: Int
    enum CodingKeys: String, CodingKey { case items }
    init(from decoder: Decoder) throws { count = 2 }
}
let summary = try! JSONDecoder().decode(Summary.self, from: Data("4".utf8))
print(summary.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 5 11\n2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_fixed_integers():
    source = r"""import Foundation
struct Record: Codable, Equatable { let pid: Int32? }
let record = Record(pid: Int32(-123))
let data = try! JSONEncoder().encode(record)
let high = try! JSONEncoder().encode(UInt32(4294967295))
let byte = try! JSONEncoder().encode(UInt8(255))
print(data.count, high.count, byte.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "12 10 3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_data():
    source = r"""import Foundation
struct Record: Codable, Equatable { let blob: Data? }
let a = Record(blob: Data("test".utf8))
let b = Record(blob: Data("test".utf8))
let encoded = try! JSONEncoder().encode(a)
print(a == b, encoded == Data("{\"blob\":\"dGVzdA==\"}".utf8))
print(Data("ab".utf8).base64EncodedString(), Data("abc".utf8).base64EncodedString(), Data().base64EncodedString().isEmpty)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\nYWI= YWJj true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_file_url():
    source = r"""import Foundation
struct Link: Codable { let endpoint: URL }
let url = URL(fileURLWithPath: "/tmp/中 #?%", isDirectory: true)
let data = try! JSONEncoder().encode(Link(endpoint: url))
let text = try! JSONEncoder().encode(url.absoluteString)
print(url.absoluteString, URL(fileURLWithPath: "/").absoluteString)
print(data.count == text.count + 13)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "file:///tmp/%E4%B8%AD%20%23%3F%25/ file:///\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_conditional_bool():
    source = r"""import Foundation
struct State: Encodable {
    let a: Bool
    let b: Bool
    enum CodingKeys: String, CodingKey { case a, b }
    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        if a { try c.encode(true, forKey: .a) }
        if b { try c.encode(b, forKey: .b) }
    }
}
let empty = try! JSONEncoder().encode(State(a: false, b: false))
let second = try! JSONEncoder().encode(State(a: false, b: true))
let both = try! JSONEncoder().encode(State(a: true, b: true))
print(empty.count, second.count, both.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 10 19\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_single_field():
    source = r"""import Foundation
struct ID: Encodable {
    let label: String
    let value: Int
    func encode(to encoder: Encoder) throws {
        var container = encoder.singleValueContainer()
        try container.encode(value)
    }
}
let data = try! JSONEncoder().encode(ID(label: "test", value: 42))
print(data == Data("42".utf8))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_optional_method():
    source = r"""import Foundation
struct Source {
    let n: Int
    func load() throws -> Int {
        if n < 0 { throw CancellationError() }
        return n
    }
}
struct Entry: Encodable {
    let source: Source?
    let value: Int
    enum CodingKeys: String, CodingKey { case value }
    func encode(to encoder: Encoder) throws {
        var c = encoder.container(keyedBy: CodingKeys.self)
        try c.encode(source?.load() ?? value, forKey: .value)
    }
}
let a = try! JSONEncoder().encode(Entry(source: nil, value: 1))
let b = try! JSONEncoder().encode(Entry(source: Source(n: 22), value: 1))
let c = try? JSONEncoder().encode(Entry(source: Source(n: -1), value: 1))
print(a.count, b.count, c == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "11 12 true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_getter():
    source = r"""import Foundation
struct Code: Encodable {
    let n: Int
    var stored: Int { n + 2 }
    func encode(to encoder: Encoder) throws {
        var container = encoder.singleValueContainer()
        try container.encode(stored)
    }
}
let data = try! JSONEncoder().encode(Code(n: 40))
print(data == Data("42".utf8))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_raw_failable():
    source = r"""struct Key: RawRepresentable {
    let rawValue: Int
    init?(rawValue: Int) {
        guard rawValue > 0 else { return nil }
        self.rawValue = rawValue
    }
}
print(Key(rawValue: 0) == nil, Key(rawValue: 3)!.rawValue)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_float_array():
    source = r"""import Foundation
struct Chunk: Codable { let embedding: [Float]? }
let values: [Float] = [1.5, 2, -0.5]
let data = try! JSONEncoder().encode(Chunk(embedding: values))
print(data == Data("{\"embedding\":[1.5,2,-0.5]}".utf8))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_constant_key():
    source = r"""import Foundation
struct Index: Encodable {
    let name: String?
    enum CodingKeys: String, CodingKey { case name, version }
    func encode(to encoder: Encoder) throws {
        var container = encoder.container(keyedBy: CodingKeys.self)
        try container.encode(1, forKey: .version)
        try container.encodeIfPresent(name, forKey: .name)
    }
}
let data = try! JSONEncoder().encode(Index(name: nil))
print(data == Data("{\"version\":1}".utf8))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_enum_payload():
    source = r"""import Foundation
enum Source: Codable {
    case empty
    case bytes(Data)
    case item(Int?, name: String)
}
let empty = try! JSONEncoder().encode(Source.empty)
let bytes = try! JSONEncoder().encode(Source.bytes(Data("ab".utf8)))
let named = try! JSONEncoder().encode(Source.item(nil, name: "x"))
let both = try! JSONEncoder().encode(Source.item(5, name: "x"))
print(empty == Data("{\"empty\":{}}".utf8))
print(bytes == Data("{\"bytes\":{\"_0\":\"YWI=\"}}".utf8))
print(named == Data("{\"item\":{\"name\":\"x\"}}".utf8), both.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue 28\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_enum_witness():
    source = r"""import Foundation
enum Mode: Codable {
    case automatic
    case lines(Int)
    func encode(to encoder: Encoder) throws {
        var c = encoder.singleValueContainer()
        switch self {
        case .automatic: try c.encode("auto")
        case .lines(let n): try c.encode(max(1, n))
        }
    }
}
enum Outer: Encodable {
    case off
    func encode(to encoder: Encoder) throws {
        switch self {
        case .off: try Mode.automatic.encode(to: encoder)
        }
    }
}
let data = try! JSONEncoder().encode(Mode.lines(0))
let text = try! JSONEncoder().encode(Outer.off)
print(data == Data("1".utf8), text.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 6\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enum_failable():
    source = r"""enum Count {
    case some(Int)
    init(validating n: Int) throws {
        guard n > 0 else { throw CancellationError() }
        self = .some(n)
    }
    init?(setting: Int) {
        guard setting > 0 else { return nil }
        self = .some(setting)
    }
}
let item = Count(setting: 3)!
switch item { case .some(let n): print(n) }
print(Count(setting: 0) == nil)
let failed = try? Count(validating: 0)
let ok = try? Count(validating: 1)
print(failed == nil, ok != nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\ntrue\ntrue true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_deadline_wait():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
final class Waiter: @unchecked Sendable {
    var pending: CheckedContinuation<Void, any Error>?
    var ready: Bool = false
    var cancelled: Int = 0
    func suspend() async throws {
        try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { (c: CheckedContinuation<Void, any Error>) in
                if self.ready { c.resume() } else { self.pending = c }
            }
        } onCancel: {
            self.cancelled += 1
            self.pending!.resume(throwing: CancellationError())
        }
    }
    func race(_ deadline: ContinuousClock.Instant) async throws {
        try await withThrowingTaskGroup(of: Void.self) { group in
            group.addTask { try await self.suspend() }
            group.addTask { try await ContinuousClock().sleep(until: deadline) }
            defer { group.cancelAll() }
            _ = try await group.next()
        }
    }
}
let w = Waiter()
try! await w.race(ContinuousClock.now.advanced(by: .milliseconds(20)))
print(w.cancelled, Task.isCancelled)
w.ready = true
try! await w.race(ContinuousClock.now.advanced(by: .seconds(2)))
try! Task.checkCancellation()
print(w.cancelled)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 false\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_unique_reference():
    source = r"""final class Storage { var n: Int = 0 }
var storage = Storage()
print(isKnownUniquelyReferenced(&storage))
var alias: Storage? = storage
print(isKnownUniquelyReferenced(&storage), isKnownUniquelyReferenced(&alias))
alias = nil
print(isKnownUniquelyReferenced(&storage), isKnownUniquelyReferenced(&alias))
struct Owner {
    var box: Storage
    var value: Int {
        didSet {
            if !isKnownUniquelyReferenced(&box) { box = Storage() }
            box.n = value
        }
    }
}
var first = Owner(box: Storage(), value: 0)
let second = first
first.value = 7
print(first.box.n, second.box.n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse false\ntrue false\n7 0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_keyed_decode():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Row: Decodable {
    let n: Int
    let label: String?
    let ok: Bool
    enum CodingKeys: String, CodingKey { case n = "value", label, ok }
    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        n = try c.decode(Int.self, forKey: .n)
        label = try c.decodeIfPresent(String.self, forKey: .label)
        ok = try c.decode(Bool.self, forKey: .ok)
    }
}
func read(_ input: String) -> Row? {
    return try? JSONDecoder().decode(Row.self, from: Data(input.utf8))
}
let row = read("{\"value\":42,\"ok\":true}")!
print(row.n, row.ok, row.label == nil)
print(read("{\"value\":false,\"ok\":true}") == nil, read("[]") == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42 true true\ntrue true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_decoded_sets():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Tools: Decodable { let ids: Set<String>? }
struct Summary: Decodable { let tools: [Tools] }
let data = Data("{\"tools\":[{\"ids\":[\"a\",\"b\",\"a\"]},{}]}".utf8)
let summary = try! JSONDecoder().decode(Summary.self, from: data)
print(summary.tools.count, summary.tools[0].ids!.count, summary.tools[1].ids == nil)
let bad = try? JSONDecoder().decode(Tools.self, from: Data("{\"ids\":[42]}".utf8))
print(bad == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 2 true\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_unkeyed():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Row: Decodable {
    let count: Int
    let first: Int
    let last: Bool
    enum CodingKeys: String, CodingKey { case items }
    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        var items = try c.nestedUnkeyedContainer(forKey: .items)
        count = items.count ?? 0
        first = try items.decode(Int.self)
        last = items.isAtEnd
    }
}
let row = try! JSONDecoder().decode(Row.self, from: Data("{\"items\":[42]}".utf8))
print(row.count, row.first, row.last)
let empty = try? JSONDecoder().decode(Row.self, from: Data("{\"items\":[]}".utf8))
print(empty == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 42 true\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_uuid():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Row: Decodable { let id: UUID }
let data = Data("{\"id\":\"ada46fbe-dead-4985-8e42-000000000001\"}".utf8)
let row = try! JSONDecoder().decode(Row.self, from: data)
let id = UUID(uuidString: "ADA46FBE-DEAD-4985-8E42-000000000001")!
let invalid = try? JSONDecoder().decode(Row.self, from: Data("{\"id\":\"invalid\"}".utf8))
print(row.id == id, invalid == nil, UUID(uuidString: "bad") == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_initializer_reads():
    source = r"""struct Row {
    let a: Int
    let b: Int
    let c: Int
    init(_ n: Int) {
        a = n
        b = a + 1
        c = self.b + a
    }
}
print(Row(5).c)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "11\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_nested_custom():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Tag: Decodable {
    let n: Int
    init(from d: Decoder) throws {
        let c = try d.singleValueContainer()
        n = try c.decode(Int.self) + 1
    }
}
struct Root: Decodable { let tags: [Tag] }
let data = Data("{\"tags\":[1,2]}".utf8)
let root = try! JSONDecoder().decode(Root.self, from: data)
print(root.tags[0].n, root.tags[1].n)
let bad = try? JSONDecoder().decode(Root.self, from: Data("{\"tags\":[1,false]}".utf8))
print(bad == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 3\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_enum_decode():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
enum Kind: String, Codable { case one = "first", two }
enum Part: Codable, Equatable { case empty, text(String), pair(Int, kind: Kind) }
let original: [Part] = [.empty, .text("hi"), .pair(42, kind: .one)]
let data = try! JSONEncoder().encode(original)
let copy = try! JSONDecoder().decode([Part].self, from: data)
let bad = try? JSONDecoder().decode(Part.self, from: Data("{\"wrong\":{}}".utf8))
print(copy == original, bad == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_decoded_numbers():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Row: Decodable {
    let at: Date
    let x: Float
    let pid: Int32
}
let row = try! JSONDecoder().decode(Row.self, from: Data("{\"at\":1.25,\"x\":2.5,\"pid\":-7}".utf8))
let bad = try? JSONDecoder().decode(UInt8.self, from: Data("256".utf8))
print(row.at.timeIntervalSinceReferenceDate == 1.25, row.x == 2.5, row.pid == -7, bad == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_managed_arrays():
    source = r"""final class Pin {
    let n: Int
    init(_ n: Int) { self.n = n }
    deinit { print(n) }
}
struct Page { let pin: Pin }
func pages() -> [Page] { return [Page(pin: Pin(1))] }
func run() {
    var a = pages()
    let b = a
    a.append(Page(pin: Pin(2)))
    print(a.count, b.count)
    a = []
    print(b[0].pin.n + 9)
}
run()
print(99)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 1\n2\n10\n1\n99\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_managed_array():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
final class Pin {
    let n: Int
    init(_ n: Int) { self.n = n }
    deinit { print(n) }
}
struct Page: Decodable {
    let pin: Pin
    init(from d: Decoder) throws {
        let c = try d.singleValueContainer()
        pin = Pin(try c.decode(Int.self))
    }
}
func run() {
    let pages = try! JSONDecoder().decode([Page].self, from: Data("[1,2]".utf8))
    print(pages.count + 8)
    let bad = try? JSONDecoder().decode([Page].self, from: Data("[3,false]".utf8))
    print(bad == nil)
}
run()
print(99)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "10\n3\ntrue\n1\n2\n99\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_initializer_branches():
    source = r"""struct Row {
    let n: Int
    let label: String
    init(_ value: Int?) {
        if let saved = value {
            n = saved
            label = "yes"
        } else {
            n = 0
            label = "no"
        }
    }
}
let a = Row(4)
let b = Row(nil)
print(a.n, a.label, b.n, b.label)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 yes 0 no\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_context_call_init():
    source = r"""struct Run { let n: Int }
struct Other { let n: Int }
struct Handler {
    static func send(run: Run) -> Int { run.n }
    static func send(other: Other) -> Int { other.n }
    func read(_ run: Run) -> Int { run.n }
}
print(Handler.send(run: .init(n: 3)), Handler.send(other: .init(n: 4)), Handler().read(.init(n: 5)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 4 5\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_initializer_append():
    source = r"""struct Item { let n: Int }
struct Batch {
    var items: [Item]
    init(_ input: [Item]) {
        items = []
        for child in input {
            items += [child]
        }
    }
}
let a = Batch([Item(n: 2), Item(n: 3)])
var b = a.items + a.items
b += a.items
print(a.items.count, b.count, b[5].n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 6 3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_local_observer_copy():
    source = r"""struct Header {
    var values: [String] {
        didSet { count = values.count }
    }
    var count: Int
    func cleared() -> Header {
        var copy = self
        copy.values = []
        return copy
    }
}
let h = Header(values: ["a"], count: 1)
print(h.cleared().count, h.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_object():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let data = Data("{\"items\":[1,true,null,\"hello\"]}".utf8)
let obj = try! JSONSerialization.jsonObject(with: data) as! [String: Any]
let items = obj["items"]! as! [Any]
print(items.count, items[0] as! Int, items[1] as! Bool, items[2] is NSNull, items[3] as! String)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 1 true true hello\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_sets():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Row: Codable { let names: Set<String> }
let a = Row(names: Set(["one", "two", "one"]))
let data = try! JSONEncoder().encode(a)
let b = try! JSONDecoder().decode(Row.self, from: data)
print(b.names == a.names, b.names.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_recursive_json_struct():
    source = r"""import Foundation
struct Tree: Codable {
    let name: String
    let children: [Tree]
}
let leaf = Tree(name: "a", children: [])
let tree = Tree(name: "b", children: [leaf, leaf])
print(try JSONEncoder().encode(tree).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "79\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enum_comparison_context():
    source = r"""enum Role { case system, user }
enum Other { case system }
let roles = [Role.user, Role.system]
print(roles.filter { $0 != .system }.count)
print(roles[1] == .system)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_json_writing():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let data = Data("{\"z\":[1,true,null,2.5,\"ok\"]}".utf8)
var obj = try! JSONSerialization.jsonObject(with: data) as! [String: Any]
obj["a"] = 3
let result = try! JSONSerialization.data(withJSONObject: obj, options: [.sortedKeys])
print(result.count)
print(result == Data("{\"a\":3,\"z\":[1,true,null,2.5,\"ok\"]}".utf8))
let fragment = try! JSONSerialization.data(withJSONObject: true, options: .fragmentsAllowed)
print(fragment == Data("true".utf8))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "34\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_array_windows():
    source = r"""let s = ["a","b","c","d"].dropFirst().dropLast()
print(s.startIndex, s.endIndex, s.count)
for x in s.suffix(1) { print(x) }
print(s.dropFirst(99).isEmpty)
for n in [2,3,4].prefix(2) { print(n) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 3 2\nc\ntrue\n2\n3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_transform():
    source = r"""func plus(_ x: Int) -> Int { print(x); return x + 1 }
let a: Int? = nil
let b: Int? = 3
print(a.map { plus($0) } ?? 9)
print(b.map { n in plus(n) } ?? 0)
print(b.flatMap { _ in a } ?? 7)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "9\n3\n4\n7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_contains_where():
    source = r"""func matches(_ x: Int) -> Bool { print(x); return x == 2 }
print([1,2,3].contains { matches($0) })
print(["a", "b"].contains(where: { $0 == "c" }))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n2\ntrue\nfalse\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_collection_clear():
    source = r"""struct Box {
    var values: [String]
    mutating func clear() { values.removeAll(keepingCapacity: true) }
}
var box = Box(values: ["a"])
let old = box.values
box.clear()
print(old.count, box.values.count)
var nums: Set<Int> = [2,3]
nums.removeAll()
print(nums.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 0\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_field_initializer():
    source = r"""struct Child { let x: Int }
struct Parent { var child: Child? }
var p = Parent(child: nil)
p.child = .init(x: 7)
print(p.child!.x)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_assignment():
    source = r"""struct Goal { var status: Int }
struct Chat { var goal: Goal? }
func update() -> Int { print(42); return 5 }
var chat = Chat(goal: nil)
chat.goal?.status = update()
chat.goal = Goal(status: 1)
chat.goal?.status += update()
print(chat.goal!.status)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n6\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_whitespace_split():
    source = r"""let s = "  a\t bé　 c\n".split(whereSeparator: \.isWhitespace).joined(separator: " ")
print(s)
print(String(s.prefix(4)), String(s.suffix(3)))
print("    ".split(whereSeparator: \.isWhitespace).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a bé c\na bé é c\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_ternary_array_context():
    source = r"""struct Message {
  let text: String
  static func system(_ text: String) -> Message { Message(text: text) }
}
func history(_ s: String) -> [Message] {
  return s.isEmpty ? [] : [.system(s)]
}
print(history("").count)
print(history("hello")[0].text)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\nhello\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_managed_transform():
    source = r"""final class Ref {
    let n: Int
    init(_ n: Int) { self.n = n }
    deinit { print(n) }
}
struct Entry { let ref: Ref; let id: Int }
func run() {
    var entries = [Entry(ref: Ref(7), id: 4)]
    print(entries.contains { $0.id == 4 })
    let ids = entries.map(\.id)
    print(ids[0])
    let kept = entries.filter { $0.id == 4 }
    entries.removeAll()
    print(kept[0].ref.n)
    print(9)
}
run()
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n4\n7\n9\n7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_typed_first():
    source = r"""struct Row { let id: Int; let text: String }
let rows = [Row(id: 1, text: "a"), Row(id: 2, text: "b")]
print(rows.first!.text, rows.last!.text)
print(rows.first { $0.id == 2 }!.text)
print(rows.first(where: { $0.id == 3 })?.text ?? "empty")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a b\nb\nempty\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_stable_sorted():
    source = r"""struct Row {
 let n: Int
 let name: String
 static func before(_ a: Row, _ b: Row) -> Bool { a.n < b.n }
 static func order(_ list: [Row]) -> [Row] { list.sorted(by: Self.before) }
}
let rows = [Row(n: 2, name: "a"), Row(n: 1, name: "b"), Row(n: 2, name: "c")]
for row in Row.order(rows) { print(row.name) }
print(rows[0].name, Row.order([]).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "b\na\nc\na 0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_computed_keypath():
    source = r"""struct Row {
 let n: Int
 var enabled: Bool { n > 1 }
 var code: Int { n + 4 }
}
let rows = [Row(n: 1), Row(n: 2)]
print(rows.filter(\.enabled).map(\.code)[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "6\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_projected_mutations():
    source = r"""struct Box {
 var items: [String]
 var ids: Set<Int>
 mutating func update() {
   items[0] = "b"
   items.append("c")
   ids.insert(2)
   ids.remove(1)
 }
}
var box = Box(items: ["a"], ids: [1])
let old = box
box.update()
print(box.items.joined(), box.ids.contains(2), old.items[0], old.ids.contains(1))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "bc true a true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_typed_remove():
    source = r"""var values = ["one", "two", "three"]
let snapshot = values
print(values.remove(at: 1), values.joined())
print(values.remove(at: 0), values.remove(at: 0), values.count)
print(snapshot.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "two onethree\none three 0\nonetwothree\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_element_mutation():
    source = r"""struct Row {
 var id: Int
 mutating func add(_ n: Int) -> Int { id += n; return id }
}
var rows = [Row(id: 1), Row(id: 3)]
let saved = rows
print(rows[1].add(4))
print(rows[1].id, saved[1].id)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n7 3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_transform_block():
    source = r"""struct Row { var n: Int }
let rows = [Row(n: 1), Row(n: 2)]
let changed = rows.map { row in
    var copy = row
    copy.n += 3
    if copy.n == 5 { copy.n = 8 }
    return copy
}
print(changed[0].n, changed[1].n, rows[1].n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 8 2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dictionary_transform():
    source = r"""let names = ["a": "x", "b": "y"]
let kept = names.filter { $0.key != "b" }
print(kept.count, kept["a"]!, names.count)
print(kept.map { item in item.value }[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 x 2\nx\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dictionary_loop():
    source = r"""let scores = ["x": 1, "y": 2]
for (key, value) in scores where value > 1 { print(key, value) }
for var n in 1...3 where n != 2 { n += 4; print(n) }
let names = ["one", "two"]
for var name in names { name += "!"; print(name) }
print(names[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "y 2\n5\n7\none!\ntwo!\none\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_if_expression():
    source = r"""func choose(_ n: Int?) -> Int {
    let x = if let n, n > 0 { n + 4 } else if n == nil { 1 } else { 2 }
    return x
}
print(choose(nil), choose(-1), choose(3))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 2 7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_try_expression():
    source = r"""func check() throws -> Bool { print(3); return true }
func result(_ enabled: Bool) throws -> Bool { return try enabled && check() }
print(try! result(false))
print(try! result(true))
func inverted() throws -> Bool { return try !check() }
print(try! inverted())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false\n3\ntrue\n3\nfalse\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_file_paths():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
print(NSString(string: "/abc").isAbsolutePath, NSString(string: "abc").isAbsolutePath)
print(NSString(string: "~/folder").expandingTildeInPath.hasPrefix("/"))
let url = URL(fileURLWithPath: "/one/two/../three", isDirectory: true).standardizedFileURL
print(url.path, url.hasDirectoryPath)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false\ntrue\n/one/three true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_directory_flag():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
var flag: ObjCBool = false
let files = FileManager.default
print(files.fileExists(atPath: "/", isDirectory: &flag), flag.boolValue)
print(files.fileExists(atPath: "/bin/sh", isDirectory: &flag), flag.boolValue)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\ntrue false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_alias_constructor():
    source = r"""struct Box<T> { let value: T }
typealias IntBox = Box<Int>
let box = IntBox(value: 42)
print(box.value)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_alias_init():
    source = r"""struct Box<T> {
 let value: T
 let n: Int
 init(_ value: T, plus: Int = 3) { self.value = value; self.n = plus + 1 }
}
typealias IntBox = Box<Int>
let box = IntBox(8)
print(box.value, box.n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "8 4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_local_mutation():
    source = r"""struct Counter {
 var n: Int
 mutating func add() { n += 1 }
 func next() -> Int {
    var copy = self
    copy.add()
    return copy.n
 }
}
let c = Counter(n: 4)
print(c.next(), c.n)
let maybe: Counter? = c
if var counter = maybe { counter.add(); print(counter.n) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5 4\n5\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_memberwise():
    source = r"""struct Row { var x: String?; var y: Int?; let id: Int }
let row = Row(id: 5)
print(row.x == nil, row.y == nil, row.id)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true 5\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_lock_guard():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
final class Counter {
    let lock = NSLock()
    var n: Int = 0
    func add(_ x: Int?) {
        lock.withLock {
            guard var value = x, value > 0 else { return }
            value += 1
            n += value
        }
        print(n)
    }
}
let counter = Counter()
counter.add(nil)
counter.add(0)
counter.add(3)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n0\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_truncate_int():
    source = r"""func millis(_ n: Double) -> Int { Int(n * 1000) }
print(millis(1.2345), Int(-2.75), Int(Float(8.9)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1234 -2 8\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enumerated():
    source = r"""let names = ["a","b","c"]
for (i, name) in names.enumerated() where i > 0 { print(i, name) }
for pair in [3,4].enumerated() { print(pair.offset, pair.element) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 b\n2 c\n0 3\n1 4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_sort_closure():
    source = r"""struct Row { let id: String; let key: Int? }
let rows = ["a": Row(id: "a", key: nil), "b": Row(id: "b", key: 1), "c": Row(id: "c", key: 1)]
let order = ["b": 2, "c": 1]
let result = rows.values.sorted {
 if $0.key != $1.key { return ($0.key ?? .max) < ($1.key ?? .max) }
 return (order[$0.id] ?? .max) < (order[$1.id] ?? .max)
}
for row in result { print(row.id) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "c\nb\na\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_values_predicate():
    source = r"""let names = ["alpha": "a", "beta": "b"]
print(names.values.first { $0 == "b" } ?? "empty")
print(names.values.filter { $0 == "a" }[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "b\na\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_array_indices():
    source = r"""let names = ["a","b","c"]
for i in names.indices where names[i] != "a" { print(i) }
let slice = names.dropFirst(2)
for i in slice.indices { print(i, slice[i]) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n2\n2 c\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_deferred_let():
    source = r"""func choose(_ n: Int) -> String {
    let name: String
    if n == 1 { name = "first" }
    else if n == 2 { name = "second" }
    else { return "other" }
    return name
}
print(choose(1), choose(2), choose(3))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "first second other\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for src, message in [("let x: Int; if true { x = 1 }; print(x)", "used before initialization"),
                         ("let x: Int; x = 4; x = 5", "may only be initialized once")]:
        bad = compiler("--lang=swift", "-e", src)
        assert bad.returncode != 0 and message in bad.stderr, bad.stderr

def check_compact_keypath():
    source = r"""struct Row { let text: String? }
let rows = [Row(text: "x"), Row(text: nil), Row(text: "y")]
print(rows.compactMap(\.text).joined())
enum Kind {
 case a, b
 var text: String? { self == .a ? "a" : nil }
}
print([Kind.a,Kind.b].compactMap(\.text).joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "xy\na\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_remove_ends():
    source = r"""var a = ["x","y","z"]
print(a.removeFirst(), a.removeLast(), a[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "x z y\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_exact_integer():
    source = r"""func fits(_ n: Int?) -> Bool { n.flatMap(Int32.init(exactly:)) != nil }
print(fits(nil), fits(2147483647), fits(2147483648), fits(-2147483648), fits(-2147483649))
print(UInt8(exactly: 256) == nil, UInt32(exactly: -1) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false true false true false\ntrue true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_compact_guard():
    source = r"""enum Part { case text(String), other }
let parts = [Part.text("a"), Part.other, Part.text("b")]
let result = parts.compactMap { part -> String? in
    guard case .text(let s) = part else { return nil }
    return s
}
print(result.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "ab\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_switch_expression():
    source = r"""enum Item { case number(Int), empty }
func label(_ item: Item) -> String {
    let name = switch item {
    case .number(let x) where x > 0: "positive"
    case .number(let x): String(x)
    default: "empty"
    }
    return name
}
print(label(.number(2)), label(.number(-4)), label(.empty))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "positive -4 empty\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_substring_binary():
    source = r"""let s = "hello"
print(s.prefix(2) + "..." + s.suffix(2))
print(s.prefix(2) == "he", "lo" == s.suffix(2))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "he...lo\ntrue true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_rebase_slice():
    source = r"""let s = ["a","b","c"]
let t = Array(s.dropFirst())
print(t.startIndex, t[0], t.count)
print(Array(s[3...]).isEmpty)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0 b 2\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_reverse_search():
    source = r"""func match(_ n: Int) -> Bool { print(n); return n == 1 }
let a = [1,2,1,3]
print(a.lastIndex(where: { match($0) }) ?? -1)
let empty: [String] = []
print(empty.lastIndex { $0 == "" } == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\n1\n2\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_reversed_range():
    source = r"""for i in (0..<3).reversed() { print(i) }
for i in (2...3).reversed() { print(i) }
for i in (1..<1).reversed() { print(99) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n1\n0\n3\n2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_range_search():
    source = r"""let a = ["a","b","a"]
print(a.indices.last(where: { a[$0] == "a" }) ?? -1)
print((4..<9).first { $0 > 5 } ?? -1)
print((4..<4).last { $0 > 1 } == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n6\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enumerated_map():
    source = r"""let s = ["a","b","c","d"]
let kept = s[..<3].enumerated().compactMap { i, item in i != 1 ? item : nil }
print(kept.joined())
let items = s.dropFirst().enumerated().map { i, item in String(i) + item }
print(items.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "ac\n0b1c2d\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_array_snapshot():
    source = r"""var a = ["a","b"]
let b = Array(a)
a[0] = "c"
print(a.joined(), b.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "cb ab\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_all_satisfy():
    source = r"""enum Part { case text(String), other }
func good(_ parts: [Part]) -> Bool {
  parts.allSatisfy({ part in
    guard case .text(let s) = part else { return false }
    return !s.isEmpty
  })
}
print(good([]), good([.text("x")]), good([.text("x"), .other]), good([.text("")]))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true false false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_mutable_case():
    source = r"""enum Box { case count(Int) }
let box = Box.count(3)
if case .count(var n) = box { n += 2; print(n) }
switch box { case .count(var n): n += 1; print(n) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_nested_returns():
    source = r"""enum Part { case text(String), other }
let rows = [Part.text("a"), Part.other]
let result = rows.map { part in
    guard case .text(let s) = part else { return "other" }
    let inside = rows.map { item in
        switch item {
        case .text(let t): return s + t
        default: return "!"
        }
    }
    return inside.joined()
}
print(result.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "aa!other\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_discard_result():
    source = r"""func next(_ n: inout Int) -> Int { n += 1; return n }
var n = 3
_ = next(&n)
print(n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_subscript():
    source = r"""func key() -> String { print(3); return "x" }
let nothing: [String: Int]? = nil
let values: [String: Int]? = ["x": 4]
print(nothing?[key()] ?? 0)
print(values?[key()] ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n3\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_transform_if():
    source = r"""let s = [1,2,3].map { n in
  if n == 1 { return "one" }
  if n == 2 { return "two" }
  return "three"
}
print(s.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "onetwothree\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_separator_split():
    source = r"""let s = "\na\n\nb\n"
print(s.split(separator: "\n", omittingEmptySubsequences: false).count)
print(s.split(separator: "\n").joined())
print("a:b:c".split(separator: ":", maxSplits: 1).joined(separator: "|"))
print("a::".split(separator: ":", omittingEmptySubsequences: false).joined(separator: "|"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5\nab\na|b:c\na||\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dictionary_pairs():
    source = r"""let pairs = [1,2,3].map { ("a", $0) }
let a = Dictionary(pairs, uniquingKeysWith: { first, _ in first })
let b = Dictionary(pairs, uniquingKeysWith: { _, last in last })
let c = Dictionary(uniqueKeysWithValues: [("a", 9), ("b", 8)])
print(a["a"]!, b["a"]!, b.count, c["b"]!)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 3 1 8\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_local_function():
    source = r"""func run(_ x: Int) -> Int {
    func add(_ n: Int) -> Int { x + n }
    let x = add(4)
    func twice() -> Int { return add(x) }
    return twice()
}
print(run(3))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "10\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_last_where():
    source = r"""let s = ["a","b","c"]
print(s.last(where: { $0 != "c" }) ?? "")
print(s.last { $0 == "x" } == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "b\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_typed_insert():
    source = r"""var a: [String] = []
a.insert("x", at: 0)
a.insert("z", at: a.count)
let b = a
a.insert("y", at: 1)
print(a.joined(), b.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "xyz xz\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_contextual_cases():
    source = r"""enum A { case compact(Int) }
enum B { case compact(Int) }
func count(_ edits: [A]) -> Int { edits.count }
func check(_ edit: B) -> Int { 4 }
print(count([.compact(1)]), check(.compact(2)))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_overload_context():
    source = r"""enum Role { case tool }
enum Other { case tool }
struct Message {
 let role: Role
 let n: Int
 init(role: Role, text: Int) { self.role = role; n = text }
 init(role: Role, text: String) { self.role = role; n = text.count }
}
print(Message(role: .tool, text: "ok").n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_reduce_names():
    source = r"""let s = ["a","bc"]
print(s.reduce(1) { total, part in total + part.count })
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_case_bindings():
    source = r"""enum Part { case text(String), tagged(Int, String) }
let parts = [Part.text("a"), Part.tagged(2, "bc")]
let n = parts.reduce(0) { total, part in
    switch part {
    case .text(let s), .tagged(_, let s): total + s.count
    }
}
print(n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_escaping_initializer():
    source = r"""struct Tool {
    let run: (Int) -> Int
    init(_ seed: Int, run: @escaping (Int) -> Int) { self.run = run }
    func call(_ value: Int) -> Int { run(value) }
}
func make(_ seed: Int) -> Tool {
    Tool(seed) { x in seed + x }
}
let a = make(20)
let b = make(30)
print(a.call(1))
print(b.call(2))
print(a.call(3))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "21\n32\n23\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_protocol_array_map():
    source = r"""protocol Item { func value() -> Int }
struct Number: Item {
    let n: Int
    func value() -> Int { n }
}
func make(_ values: [Int]) -> [any Item] {
    values.map { n in Number(n: n) }
}
let numbers = make([3,5,7])
print(numbers[0].value())
print(numbers[2].value())
print(make([]).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\n7\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_async_function():
    source = r"""actor Counter {
    func increment(_ value: Int) -> Int { value + 1 }
}
func run(_ counter: Counter) async -> Int {
    await counter.increment(41)
}
let c = Counter()
print(await run(c))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_parameter():
    source = r"""actor Counter {
    func increment(_ value: Int) -> Int { value + 1 }
}
func run(_ counter: Counter) async -> Int {
    await counter.increment(41)
}
print(10)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "10\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_switch():
    source = r"""struct Names {
    static let start = "start"
    static func parse(_ s: String) -> Int {
        switch s {
        case start, "begin": return 1
        case "end": return 2
        default: return 0
        }
    }
}
print(Names.parse("start"))
print(Names.parse("begin"))
print(Names.parse("end"))
print(Names.parse("ending"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n1\n2\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_caught_error():
    source = r"""import Foundation
enum Problem: LocalizedError {
    case bad(String)
    var errorDescription: String? {
        switch self {
        case .bad(let reason): return reason
        }
    }
}
func check(_ n: Int) throws -> Int {
    if n < 0 { throw Problem.bad("negative") }
    return n
}
func relay(_ n: Int) throws -> Int { try check(n) }
func report(_ n: Int) -> String {
    let a: Int
    do { a = try relay(n) }
    catch { return error.localizedDescription }
    return String(a)
}
print(report(5))
print(report(-1))
print((try? check(-1)) == nil)
print(Problem.bad("test").errorDescription ?? "none")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5\nnegative\ntrue\ntest\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_getter_switch():
    source = r"""enum Example {
    case name(String)
    case none
    var description: String? {
        switch self {
        case .name(let text): text
        case .none: nil
        }
    }
}
print(Example.name("ok").description ?? "none")
print(Example.none.description ?? "none")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "ok\nnone\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_static_self_call():
    source = r"""enum Example {
    static let base = 41
    static func add(_ n: Int) -> Int { self.base + n }
    static func run(_ add: Int) -> Int { self.add(add) }
}
print(Example.run(1))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_remove_where():
    source = r"""enum Part { case keep, drop }
struct Row { var parts: [Part] }
var row = Row(parts: [.keep, .drop, .keep])
let before = row
row.parts.removeAll { part in
    switch part {
    case .keep: false
    case .drop: true
    }
}
print(before.parts.count)
print(row.parts.count)
row.parts.removeAll(where: { _ in true })
print(row.parts.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\n2\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_lazy_first():
    source = r"""func visit(_ n: Int) -> Int? {
    print(n)
    return n == 1 ? nil : n
}
let values = [1,2,3,4]
let view = values.lazy.compactMap { n -> Int? in visit(n) }
print(0)
print(view.first(where: { $0 == 3 }) ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n1\n2\n3\n3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_walk():
    source = r"""let s = "aé文z"
let mid = s.index(s.startIndex, offsetBy: 2)
print(s.distance(from: mid, to: s.startIndex))
print(s.distance(from: mid, to: s.endIndex))
print(s.index(mid, offsetBy: 2, limitedBy: s.endIndex) == s.endIndex)
print(s.index(mid, offsetBy: 3, limitedBy: s.endIndex) == nil)
print(s.index(mid, offsetBy: -3, limitedBy: s.startIndex) == nil)
print(s.index(mid, offsetBy: 0, limitedBy: mid) == mid)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-2\n2\ntrue\ntrue\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_foundation_range():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let text = "🍎文École!"
if let match = text.range(of: "éCOLE", options: [.caseInsensitive, .literal]) {
    print(text.distance(from: text.startIndex, to: match.lowerBound))
    print(String(text[match.lowerBound..<match.upperBound]))
}
print(text.range(of: "absent") == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\nÉcole\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_partial():
    source = r"""let s = "a文b"
let i = s.index(after: s.startIndex)
print(String(s[i...]))
print(String(s[..<i]))
print(String(s[...i]))
print(String(s[...]))
print(String(s[s.endIndex...]).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "文b\na\na文\na文b\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_interpolate_slice():
    source = r"""let s = "hello"
let part = s.prefix(2)
print("[\(part)]")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "[he]\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_array_flatmap():
    source = r"""struct Row { let names: [String] }
let rows = [Row(names: []), Row(names: ["ab"]), Row(names: ["cd", "ef"]), Row(names: ["gh"])]
let names = rows.lazy.flatMap(\.names).filter { $0 != "cd" }.map { $0 }
print(names.joined(separator: ","))
let nums = [1,2].flatMap { x in [x, x + 1] }
print(nums[3])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "ab,ef,gh\n3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_range_filter():
    source = r"""let names = ["a","b","c"]
let indexes = names.indices.filter { $0 != 1 }
print(indexes.count)
print(indexes[1])
let offsets = (3..<6).map { $0 + 1 }
print(offsets[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n2\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_trim_charset():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let s = "last: -42é"
print(s.dropFirst(4).trimmingCharacters(in: CharacterSet(charactersIn: " :-é")))
print("   foo ".dropFirst(1).trimmingCharacters(in: .whitespaces))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\nfoo\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_ternary_optional():
    source = r"""func count(_ s: String) -> Int {
    guard let n = s.isEmpty ? 1 : Int(s) else { return -1 }
    return n
}
print(count(""))
print(count("12"))
print(count("no"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n12\n-1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_natural_sort():
    source = r"""let a = [3,-4,2,2]
let b = a.sorted()
print(b[0])
print(b[3])
print(a[0])
print(["z","ab","a"].sorted().joined(separator: ","))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-4\n3\n3\na,ab,z\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_nested_constant():
    source = r"""enum Outer {
    private static let width = 8
    struct Inner {
        static func size() -> Int { width }
        func add(_ width: Int) -> Int { width + 1 }
    }
}
print(Outer.Inner.size())
print(Outer.Inner().add(3))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "8\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_field_init():
    source = r"""struct Row {
    var name: String?
    var count: Int?
    init(_ named: Bool) {
        if named { name = "a" }
    }
}
print(Row(false).name == nil)
print(Row(true).name ?? "missing")
print(Row(true).count == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\na\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_named_transform():
    source = r"""enum Rules {
    static func keep(_ x: Int) -> Bool { x > 2 }
}
func double(_ x: Int) -> Int { x * 2 }
let values = [1,3,4].filter(Rules.keep).map(double)
print(values[0])
print(values[1])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "6\n8\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enum_factory():
    source = r"""enum Value {
    case string(String)
    case object([String:Value])
    static func object(_ pairs: (String, Value)...) -> Value {
        .object(Dictionary(uniqueKeysWithValues: pairs))
    }
}
let header = Value.object(["id": .string("item"), "role": .string("user")])
if case .object(let fields) = header { print(fields.count) }
let one = Value.object(("id", Value.string("x")))
if case .object(let fields) = one { print(fields.count) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_split_predicate():
    source = r"""let s = "xééyéééz"
let target: Character = "é"
let runs = s.split(whereSeparator: { $0 != target }).map(\.count)
print(runs.count)
print(runs.max() ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_repeat_string():
    source = r"""print(String(repeating: "a文", count: 3))
print(String(repeating: "b", count: 0).count)
print(String(repeating: "", count: 100000).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a文a文a文\n0\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_components():
    source = r"""import Foundation
var text = "::é::::a::"
let parts = text.components(separatedBy: "::")
text = "changed"
print(parts.joined(separator: "/"))
print("a".components(separatedBy: "").count)
print("".components(separatedBy: ",").count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "/é//a/\n1\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enumerated_tuple():
    source = r"""let names = ["a","b","a"]
let ids = Dictionary(names.enumerated().map { ($0.element, $0.offset) }, uniquingKeysWith: { first, _ in first })
print(ids["a"] ?? -1)
print(ids["b"] ?? -1)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_prefix_predicate():
    source = r"""print(String("ééxé".prefix { $0 == "é" }))
print(String("abc".prefix { ch in ch != "z" }))
print(String("".prefix { _ in true }).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "éé\nabc\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_join_slice():
    source = r"""let lines = ["skip","one","two","end"]
print(lines[1..<3].joined(separator: ":"))
print(lines[2..<2].joined().count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "one:two\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_deferred_var():
    source = r"""for i in 0..<2 {
    var name: String
    if i == 0 { name = "a" } else { name = "b" }
    name += "!"
    print(name)
}
var missing: String?
print(missing == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a!\nb!\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_compact_returns():
    source = r"""let a = [1,2,3].compactMap { n in
    if n == 2 { return nil }
    return n
}
let b = [1,2,3].compactMap { n in
    if n == 2 { return "two" }
    return nil
}
print(a.count)
print(a[1])
print(b.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n3\ntwo\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_group_counts():
    source = r"""struct Row { let id: Int; let kind: String }
let rows = [Row(id: 1, kind: "x"), Row(id: 2, kind: "y"), Row(id: 3, kind: "x")]
let counts = Dictionary(grouping: rows, by: \.kind).mapValues(\.count)
print(counts.count)
print(counts["x"] ?? 0)
print(counts["y"] ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n2\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_init_subscript():
    source = r"""struct History {
    var counts: [String:Int]
    var names: [String]
    init(_ n: Int) {
        counts = [:]
        counts["a"] = n
        names = ["initial"]
        self.names[0] = "ok"
    }
}
let h = History(4)
print(h.counts["a"] ?? 0)
print(h.names[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\nok\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_lazy_fallback():
    source = r"""func fallback() -> Int {
    print(99)
    return 17
}
let x: Int? = 4
let y: Int? = nil
print(x ?? fallback())
print(y ?? x ?? fallback())
print(y ?? fallback())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\n4\n99\n17\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_contextual_array_chain():
    source = r"""enum Value {
    case array([Value])
    case number(Int)
}
func count(_ fields: [String: Value], _ changed: Bool) -> Int {
    let a = fields["a"] ?? .array(changed ? [fields["x"]].compactMap { $0 } : [])
    if case .array(let items) = a { return items.count }
    return -1
}
print(count(["x": .number(2)], true))
print(count([:], true))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_slice_transform():
    source = r"""let names = ["old","new","last"]
print(names.suffix(2).map { $0 + "!" }.joined())
print(names[1..<2].filter { $0 == "new" }.count)
print(names.suffix(2).firstIndex(where: { $0 == "new" }) ?? -1)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "new!last!\n1\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_utf8_prefix():
    source = r"""let s = "a🍎b"
for i in 0...6 {
    print(String(decoding: s.utf8.prefix(i), as: UTF8.self))
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "\na\na�\na�\na�\na🍎\na🍎b\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_reverse_array():
    source = r"""let cells = ["first","middle","last"]
for word in cells[1...].reversed() { print(word) }
for i in [1,2,3].reversed() {
    if i == 2 { continue }
    print(i)
}
print(Array(cells.reversed()).joined(separator: "/"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "last\nmiddle\n3\n1\nlast/middle/first\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_capitalized():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
print("éCOLE in PROGRESS".capitalized)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "École In Progress\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_initializer():
    source = r"""enum Mode {
    case fast, slow
    init?(name: String) {
        if name == "fast" { self = .fast } else { return nil }
    }
}
func speed(_ name: String?) -> Int {
    switch name.flatMap(Mode.init(name:)) ?? .slow {
    case .fast: return 1
    case .slow: return 2
    }
}
print(speed("fast"))
print(speed("bad"))
print(speed(nil))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n2\n2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_drop_predicate():
    source = r"""let s = "  \ntext\n"
let body = s.drop(while: \.isWhitespace)
print(body.prefix(4).uppercased())
print(String(body.drop { $0 != "t" }.prefix(2)))
print("\r\n a".drop(while: \.isNewline).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "TEXT\nte\n2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_flatmap_set():
    source = r"""func neighbors(_ i: Int) -> Set<Int> { [i, i + 1] }
let all = [2,3].flatMap { neighbors($0) }
print(all.count)
print(Set(all).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\n3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_path_components():
    source = r"""import Foundation
let url = URL(fileURLWithPath: "/tmp/abc/xyz", isDirectory: true)
print(url.pathComponents.count)
print(url.pathComponents.joined(separator: ","))
print(URL(fileURLWithPath: "/", isDirectory: true).pathComponents.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4\n/,tmp,abc,xyz\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_reversed_result():
    source = r"""func reverse(_ s: [String]) -> [String] {
    return s.reversed()
}
print(reverse(["a","b"]).joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "ba\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_file():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let url = URL(fileURLWithPath: "/etc/hosts")
let contents = try? String(contentsOf: url, encoding: .utf8)
print(contents != nil)
let missing = URL(fileURLWithPath: "/dev/null/missing")
let other = try? String(contentsOf: missing, encoding: .utf8)
print(other == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_tuple_transform():
    source = r"""let pairs = [("a",1),("b",2)]
print(pairs.map { title, n in title + String(n) }.joined())
let table = ["key": 12]
print(table.map { key, value in key + String(value) }.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a1b2\nkey12\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_resolve_file():
    if sys.platform != "darwin":
        return
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp) / "target"
        target.mkdir()
        link = Path(tmp) / "alias"
        link.symlink_to(target)
        source = f"""import Foundation
let path = URL(fileURLWithPath: "{link}", isDirectory: true)
let resolved = path.resolvingSymlinksInPath()
print(resolved.lastPathComponent)
print(resolved.hasDirectoryPath)
let destination = try! FileManager.default.destinationOfSymbolicLink(atPath: "{link}")
print(destination == "{target}")
let ordinary = try? FileManager.default.destinationOfSymbolicLink(atPath: "{target}")
print(ordinary == nil)
"""
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode == 0 and r.stdout == "target\ntrue\ntrue\ntrue\n", (r.stdout, r.stderr)
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout


def check_init_mutation():
    source = r"""struct Cache {
    let source: String
    var names: Set<String> = []
    init(_ key: String) {
        source = key
        names.insert(self.source)
    }
}
print(Cache("one").names.contains("one"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_charset_binding():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
var delimiters = ":-"
let punctuation: CharacterSet = CharacterSet(charactersIn: delimiters)
delimiters = "x"
print(":-x-".trimmingCharacters(in: punctuation))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "x\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_contains_character():
    source = r"""let forbidden = "文*"
print("ab文".contains(where: { forbidden.contains($0) }))
print("ok".contains { forbidden.contains($0) })
print("".contains(where: { _ in true }))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse\nfalse\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dict_sort():
    source = r"""let pairs = ["z":1,"b":2,"a":2]
let sorted = pairs.sorted { lhs, rhs in
    let x = lhs.value
    let y = rhs.value
    return x == y ? lhs.key < rhs.key : x < y
}
print(sorted.map { $0.key }.joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "zab\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_components_charset():
    source = r"""import Foundation
let text = "a\r\nb\u{2028}c\n"
print(text.components(separatedBy: .newlines).count)
print(text.components(separatedBy: .newlines).joined(separator: "/"))
print("a b\tc".components(separatedBy: .whitespaces).joined(separator: "-"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5\na//b/c/\na-b-c\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_modification_date():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func modified(_ path: String) -> Date? {
    (try? FileManager.default.attributesOfItem(atPath: path)[.modificationDate] as? Date) ?? nil
}
print(modified("/etc/hosts") != nil)
print(modified("/dev/null/missing") == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_remove_file():
    if sys.platform != "darwin":
        return
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp) / "sample"
        source = f"""import Foundation
let url = URL(fileURLWithPath: "{target}")
try FileManager.default.removeItem(at: url)
print(FileManager.default.fileExists(atPath: url.path))
try? FileManager.default.removeItem(at: url)
"""
        target.write_text("test")
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode == 0 and r.stdout == "false\n", (r.stdout, r.stderr)
        assert not target.exists()
        target.write_text("test")
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
        assert not target.exists()


def check_loop_delegate():
    source = r"""struct Total {
    let n: Int
    init(n: Int) { self.n = n }
    init(_ values: [Int]) {
        var sum = 0
        for n in values { sum += n }
        self.init(n: sum)
    }
}
print(Total([1,2,3]).n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "6\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_localized_compare():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
print("Résumé".localizedCaseInsensitiveContains("SUM"))
print("a".caseInsensitiveCompare("A") == .orderedSame)
print("file2".localizedStandardCompare("file10") == .orderedAscending)
print("Z".localizedCaseInsensitiveCompare("b") == .orderedDescending)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_append_contents():
    source = r"""var values = ["one"]
let old = values
values.append(contentsOf: ["two","three"])
values.append(contentsOf: values)
print(values.joined(separator: ","))
print(old.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "one,two,three,one,two,three\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_accent_range():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let text = "un Café !"
if let hit = text.range(of: "CAFE", options: [.caseInsensitive, .diacriticInsensitive]) {
    print(String(text[hit.lowerBound..<hit.upperBound]))
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "Café\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_localized_date():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let a = Date(timeIntervalSince1970: 0)
let b = Date(timeIntervalSince1970: 3600)
let text = a.formatted(date: .abbreviated, time: .shortened)
print(!text.isEmpty)
print(text != b.formatted(date: .abbreviated, time: .shortened))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_inline_by():
    source = r"""let a = [1,3,2]
for i in a.sorted(by: { $0 > $1 }) { print(i) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\n2\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_nested_json():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
public enum Nested: Codable, Equatable, Sendable {
  case object([String: Nested])
  case array([Nested])
  case string(String)
  case integer(Int)
  case number(Double)
  case bool(Bool)
  case null

  public init(from decoder: Decoder) throws {
    let container = try decoder.singleValueContainer()
    if container.decodeNil() {
      self = .null
    } else if let value = try? container.decode(Bool.self) {
      self = .bool(value)
    } else if let value = try? container.decode(Int.self) {
      self = .integer(value)
    } else if let value = try? container.decode(Double.self) {
      self = .number(value)
    } else if let value = try? container.decode(String.self) {
      self = .string(value)
    } else if let value = try? container.decode([String: Nested].self) {
      self = .object(value)
    } else if let value = try? container.decode([Nested].self) {
      self = .array(value)
    } else {
      throw DecodingError.dataCorruptedError(
        in: container,
        debugDescription: "Unsupported JSON value.")
    }
  }

  public func encode(to encoder: Encoder) throws {
    var container = encoder.singleValueContainer()
    switch self {
    case .object(let value): try container.encode(value)
    case .array(let value): try container.encode(value)
    case .string(let value): try container.encode(value)
    case .integer(let value): try container.encode(value)
    case .number(let value): try container.encode(value)
    case .bool(let value): try container.encode(value)
    case .null: try container.encodeNil()
    }
  }

}

let text = #"[null,true,12,1.5,{"name":"hi"}]"#
if let value = try? JSONDecoder().decode(Nested.self, from: Data(text.utf8)) {
    if let data = try? JSONEncoder().encode(value) {
        print(data == Data(text.utf8))
    }
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_int_exact():
    source = r"""func check(_ d: Double) { print(Int(exactly: d) ?? 99) }
check(8.0)
check(-0.0)
check(-1.25)
check(9223372036854775808.0)
check(-9223372036854775808.0)
print(Int(exactly: 4) ?? 99)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "8\n0\n99\n99\n-9223372036854775808\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_double_string():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
print(String(0.1))
print(String(-2.5))
print(String(42.0))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0.1\n-2.5\n42.0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_parse_double():
    source = r"""print(Double("-1.25e2") == -125.0)
print(Double(" 3") == nil)
print(Double("3x") == nil)
print(Double("") == nil)
print(Double("3\0x") == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_string_case():
    source = r"""func check(_ value: String?) -> Int {
    switch value {
    case "yes", "on": return 1
    case "": return 2
    case nil: return 3
    default: return 4
    }
}
print(check("on"))
print(check(""))
print(check(nil))
print(check("other"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n2\n3\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dict_map_values():
    source = r"""let words = ["a": "hello", "b": "to"]
let lengths = words.mapValues(\.count)
let doubled = lengths.mapValues { $0 * 2 }
print(doubled["a"] ?? 0)
print(doubled["b"] ?? 0)
print(words["a"] ?? "")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "10\n4\nhello\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_encoder_format():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let encoder = JSONEncoder()
encoder.outputFormatting = [.sortedKeys, .withoutEscapingSlashes]
let dict = ["z": "end", "a": "/"]
if let data = try? encoder.encode(dict) {
    print(data == Data(#"{"a":"/","z":"end"}"#.utf8))
}
if let data = try? encoder.encode(3) { print(data.count) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_data_text():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let text = "a\0é"
print(String(data: Data(text.utf8), encoding: .utf8) == text)
print(String(data: Data(), encoding: .utf8) == "")
print(String(data: Data("é".utf8.prefix(1)), encoding: .utf8) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_overload_literal():
    source = r"""enum Part { case text(String) }
enum Other { case text(String) }
struct Message {
    let parts: [Part]
    init(content: [Part]) { parts = content }
    init(content: String) { self.init(content: [.text(content)]) }
}
print(Message(content: "hi").parts.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_element_case():
    source = r"""enum Part { case text(String) }
enum Other { case text(String) }
var parts: [Part] = [.text("old")]
parts[0] = .text("new")
if case .text(let s) = parts[0] { print(s) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "new\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enum_init_switch():
    source = r"""enum Choice {
    case some(Int)
    case none
    init(_ token: String?) {
        if let text = token {
            switch text {
            case "auto", "automatic": self = .some(1)
            default: self = .some(2)
            }
            return
        }
        self = .none
    }
}
if case .some(let n) = Choice("auto") { print(n) }
if case .some(let n) = Choice("x") { print(n) }
if case .none = Choice(nil) { print(3) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n2\n3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_decoder_context():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
enum Choice: Decodable {
    case automatic
    init(from decoder: Decoder) throws {
        let c = try decoder.singleValueContainer()
        let text = try c.decode(String.self)
        switch text {
        case "auto": self = .automatic
        default: throw DecodingError.dataCorrupted(.init(codingPath: decoder.codingPath, debugDescription: "unknown \(text)"))
        }
    }
}
if let value = try? JSONDecoder().decode(Choice.self, from: Data(#""auto""#.utf8)) { print(1) }
if let value = try? JSONDecoder().decode(Choice.self, from: Data(#""bad""#.utf8)) { print(2) } else { print(3) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_substring_eq():
    source = r"""let fields = " -h ".split(whereSeparator: \.isWhitespace)
print(fields == ["-h"])
print(["--help"] != fields)
print(fields.first == "-h")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_character_predicate():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
print("123Ⅷ".allSatisfy(\.isNumber))
print("1a".allSatisfy(\.isNumber))
print("".allSatisfy(\.isNumber))
print("aF09".allSatisfy(\.isHexDigit))
print(" \t".allSatisfy(\.isWhitespace))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse\ntrue\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_int32_parse():
    source = r"""let fields = "-2147483648 2147483647 2147483648 -2147483649 x".split(whereSeparator: \.isWhitespace)
for s in fields { print(Int(Int32(s) ?? 0)) }
print(Int(fields[0]) ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-2147483648\n2147483647\n0\n0\n0\n-2147483648\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_substring_prefix():
    source = r"""let field = "-abc".dropFirst(0)
print(field.hasPrefix("-"))
print(field.hasSuffix("c"))
print(String(field.dropFirst().dropLast()))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\nab\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_iterate_string():
    source = r"""for flag in "-aéb".dropFirst() {
    switch flag {
    case "é": continue
    default: print(String(flag))
    }
}
for letter in "🙂" { print(String(letter)) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a\nb\n🙂\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_early_init():
    source = r"""struct Options {
    var enabled = false
    var number: Int?
    init(_ n: Int) throws {
        if n == 0 { enabled = true; return }
        if n > 0 { number = n; return }
    }
}
if let v = try? Options(0) { print(v.enabled) }
if let v = try? Options(123) { print(v.number ?? 0) }
if let v = try? Options(-1) { print(v.number ?? 0) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n123\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_map_string_init():
    source = r"""let fields = "abc def".split(whereSeparator: \.isWhitespace)
print(fields.first.map(String.init) ?? "")
print(fields.map(String.init)[1])
let empty: [Substring] = []
print(empty.first.map(String.init) ?? "none")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "abc\ndef\nnone\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_regex_presence():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let line = "🙂abc"
if let pattern = try? NSRegularExpression(pattern: "abc$") {
    print(pattern.firstMatch(in: line, range: NSRange(line.startIndex..., in: line)) != nil)
    print(pattern.firstMatch(in: line, range: NSRange(line.endIndex..., in: line)) == nil)
}
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_enum_context():
    source = r"""enum State { case blocked }
enum Other { case blocked }
func state(_ n: Int) -> State? {
    switch n {
    case 1: .blocked
    default: .none
    }
}
print(state(1) != nil)
print(state(2) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_init_method():
    source = r"""struct Counter {
    var value: Int
    init(_ initial: Int) {
        value = initial
        bump()
        self.bump()
    }
    mutating func bump() { value += 1 }
}
print(Counter(3).value)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_default_append():
    source = r"""var groups: [String: [Int]] = [:]
groups["a", default: []].append(2)
let saved = groups
groups["a", default: []].append(3)
groups["b", default: []].append(5)
print(groups["a"] == [2,3])
print(groups["b"] == [5])
print(saved["a"] == [2])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_bound_map():
    source = r"""struct Table {
    let count: Int
    func info(_ n: Int) -> Int? { n + count }
    func info(name: String) -> Int? { nil }
    func lookup(_ key: Int?) -> Int { key.flatMap(info) ?? 0 }
}
print(Table(count: 4).lookup(3))
print(Table(count: 4).lookup(nil))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_compare_wide():
    source = r"""struct Number: Equatable {
 let x0: Int
 let x1: Int
 let x2: Int
 let x3: Int
 let x4: Int
 let x5: Int
 let x6: Int
 let x7: Int
 let x8: Int
 let x9: Int
 static func == (lhs: Number, rhs: Number) -> Bool { lhs.x8 == rhs.x8 }
 func sum(_ b: Number) -> Int { x1 + b.x8 }
}
struct Wide {
 let x0: Number
 let x1: Number
 let x2: Number
 let x3: Number
 let x4: Number
 let x5: Number
 let x6: Number
 let x7: Number
 func sum(_ b: Wide) -> Int { x1.sum(b.x7) }
}
let n = Number(x0: 0, x1: 1, x2: 2, x3: 3, x4: 4, x5: 5, x6: 6, x7: 7, x8: 8, x9: 9)
let a = Wide(x0: n, x1: n, x2: n, x3: n, x4: n, x5: n, x6: n, x7: n)
print(a.sum(a))
print(n == n)
func identity<T>(_ x: T) -> T { x }
print(identity(n).x9)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "9\ntrue\n9\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_tuple_shorthand():
    source = r"""let values = [(2, "ab"), (0, "cd"), (1, "ef")]
let lines = values.filter { $0.0 > 0 }.map { "\($0.0) \($0.1)" }
print(lines.joined(separator: ","))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 ab,1 ef\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dict_first():
    source = r"""let names = ["old": "new", "foo": "bar"]
print(names.first { $0.value == "new" }?.key ?? "none")
print(names.first(where: { $0.key == "z" })?.value ?? "none")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "old\nnone\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_set_disjoint():
    source = r"""let keys: Set<String> = ["a","b"]
let mapping = ["c": 1, "b": 2]
print(keys.isDisjoint(with: mapping.keys))
print(keys.isDisjoint(with: ["x","z"]))
print(keys.isDisjoint(with: []))
print(keys.isDisjoint(with: keys))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false\ntrue\ntrue\nfalse\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_set_transforms():
    source = r"""let keys: Set<String> = ["a","b"]
let mapping = ["a": "b"]
let updated = Set(keys.map { mapping[$0] ?? $0 })
print(updated.count)
let filtered: Set<String> = keys.filter { $0 == "b" }
print(filtered.contains("b"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_set_algebra():
    source = r"""var keys: Set<String> = ["a","b"]
let both = keys.intersection(["b","b","z"])
print(both.count)
print(both.contains("b"))
print(keys.subtracting(both).contains("a"))
print(keys.isSuperset(of: both))
print(keys.isSubset(of: both))
keys.formUnion(["x","a"])
keys.subtract(["b"])
print(keys.count)
print(keys.contains("x"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\ntrue\ntrue\ntrue\nfalse\n2\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_named_closure():
    source = r"""func read(value: () -> Int) -> Int { value() }
func example(_ n: Int) -> Int { read(value: { n + 4 }) }
print(example(3))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_wide_arguments():
    source = r"""struct Number: Sendable {
 let x0: Int
 let x1: Int
 let x2: Int
 let x3: Int
 let x4: Int
 let x5: Int
 let x6: Int
 let x7: Int
 let x8: Int
 let x9: Int
 func sum(_ b: Number) -> Int { x1 + b.x8 }
}
struct Wide: Sendable {
 let x0: Number
 let x1: Number
 let x2: Number
 let x3: Number
 let x4: Number
 let x5: Number
 let x6: Number
 let x7: Number
 func sum(_ b: Wide) -> Int { x1.sum(b.x7) }
}
let n = Number(x0: 0, x1: 1, x2: 2, x3: 3, x4: 4, x5: 5, x6: 6, x7: 7, x8: 8, x9: 9)
let a = Wide(x0: n, x1: n, x2: n, x3: n, x4: n, x5: n, x6: n, x7: n)
actor Counter {
    func add(_ a: Wide, _ b: Wide) -> Int { a.x2.x5 + b.x6.x9 }
}
let counter = Counter()
print(await counter.add(a, a))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "14\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_typed_catches():
    source = r"""struct Deadline: Error { let message: String }
struct Other: Error {}
func work(_ n: Int) throws -> Int {
    if n == 1 { throw CancellationError() }
    if n == 2 { throw Deadline(message: "late") }
    if n == 3 { throw Other() }
    return n
}
func run(_ n: Int) {
    do { let answer = try work(n); print(answer) }
    catch is CancellationError { print("cancel") }
    catch let deadline as Deadline { print(deadline.message) }
    catch { print("other") }
}
run(0)
run(1)
run(2)
run(3)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\ncancel\nlate\nother\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_case():
    source = r"""enum State: Sendable { case cancelled, done }
enum Other { case cancelled }
actor Tracker {
    func code(state: State) -> Int {
        switch state {
        case .cancelled: return 1
        case .done: return 2
        }
    }
}
let tracker = Tracker()
print(await tracker.code(state: .cancelled))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_trailing_callback():
    source = r"""struct Runner {
    static func run(fixed: Int, body: () -> Int) -> Int { fixed + body() }
    static func run(dynamic: () -> Int, body: () -> Int) -> Int { dynamic() + body() }
}
func value(_ n: Int) -> Int {
    Runner.run(dynamic: { n }) { n + 1 }
}
print(value(3))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_character_indices():
    source = r"""let s = "_aébé".dropFirst()
if let i = s.firstIndex(of: "é") { print(String(s[..<i])) }
if let i = s.lastIndex(of: "é") { print(String(s[..<i])) }
print(s.firstIndex(of: "x") == nil)
print("".lastIndex(of: "é") == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "a\naéb\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_slice_contains():
    source = r"""let names = ["skip","abc","def"]
let suffix = names.dropFirst()
print(suffix.contains { $0 == "skip" })
print(suffix.contains(where: { $0 == "abc" }))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_task_throw():
    source = r"""struct Deadline: Error { let message: String }
func fail() throws -> Int { throw Deadline(message: "late") }
let task = Task { try fail() }
do { let value = try await task.value; print(value) }
catch let e as Deadline { print(e.message) }
catch { print("other") }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "late\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_task_join_handler():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func item(_ n: Int) throws -> Int {
    if n < 0 { throw CancellationError() }
    return n + 1
}
func join(_ task: Task<Int, Error>) async throws -> Int {
    let n = try await withTaskCancellationHandler {
        try await task.value
    } onCancel: { task.cancel() }
    return n
}
let first = Task { try item(7) }
print(try await join(first))
print(first.isCancelled)
let bad = Task { try item(-1) }
print(try? await join(bad) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "8\nfalse\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_pass_error():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
enum Problem: LocalizedError {
    case failed
    var errorDescription: String? { "failure" }
}
func show(_ e: Error) {
    if e is CancellationError { print("cancelled") }
    else { print(e.localizedDescription) }
}
show(CancellationError())
do { throw Problem.failed } catch { show(error) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "cancelled\nfailure\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_init_branches():
    source = r"""struct Tint {
    let name: String
    init?(_ s: String) {
        if s == "blue" { name = s; return }
        if s == "" { return nil }
        name = "custom"
    }
}
print(Tint("blue")?.name ?? "-")
print(Tint("other")?.name ?? "-")
print(Tint("")?.name ?? "-")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "blue\ncustom\n-\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_whole_init():
    source = r"""struct Pair {
    let n: Int
    let label: String
    init(_ x: Int) { n = x; label = "ok" }
    init(copy: Pair) { self = copy }
}
let pair = Pair(copy: Pair(5))
print(pair.n, pair.label)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5 ok\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_int_radix():
    source = r"""print(Int("#aBc".dropFirst(), radix: 16) ?? 0)
print(Int("-8000000000000000", radix: 16) ?? 0)
print(Int("8000000000000000", radix: 16) == nil)
print(Int(":", radix: 36) == nil)
print(Int("z", radix: 36) ?? 0)
print(Int("102", radix: 2) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2748\n-9223372036854775808\ntrue\ntrue\n35\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_bitwise_int():
    source = r"""let packed = 0xAABBCC
print((packed >> 16) & 0xFF, (packed >> 8) & 0xFF, packed & 0xFF)
print(1 | 2 & 1)
print(7 ^ 3)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "170 187 204\n1\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_remove_character():
    source = r"""var text = "éabc🙂"
let first = text.removeFirst()
let last = text.removeLast()
print(String(first), text, String(last))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "é abc 🙂\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_map():
    source = r"""let s = "aé🙂"
print(s.map { "\($0)\($0)" }.joined())
print(s.dropFirst().map(String.init).joined(separator: "-"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "aaéé🙂🙂\né-🙂\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_contextual_concat():
    source = r"""enum Part { case text(String) }
enum Other { case text(String) }
func assemble(_ parts: [Part]) -> [Part] {
    return [.text("first")] + parts + [.text("last")]
}
print(assemble([.text("middle")]).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_character_where():
    source = r"""let s = "  /hello world"
print(s.first(where: { !$0.isWhitespace }) == "/")
let rest = s.dropFirst(3)
if let i = rest.firstIndex(where: { $0.isWhitespace }) { print(String(rest[..<i])) }
print(s.last(where: { $0.isNewline }) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nhello\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_utf8_fold():
    source = r"""func fold(_ text: String, seed: UInt64) -> UInt64 {
    var value = seed
    for byte in text.utf8 {
        value ^= UInt64(byte)
        value = value &* 3
    }
    return value
}
print(fold("é", seed: 0))
print(UInt64.max &+ 1)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2208\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_word_bytes():
    source = r"""let high: UInt64 = 0xFFAABBCC11223344
var bytes = withUnsafeBytes(of: high.bigEndian, Array.init)
bytes += withUnsafeBytes(of: high.littleEndian, Array.init)
bytes[6] = (bytes[6] & 0x0F) | 0x50
print(bytes.count, Int(bytes[0]), Int(bytes[6]), Int(bytes[8]))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "16 255 83 68\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_uuid_tuple():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let id = UUID(uuid: (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 255))
print(id.uuidString)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "00010203-0405-0607-0809-0A0B0C0D0EFF\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_collection_keys():
    source = r"""func find<Names: Collection>(_ s: String, among names: Names) -> Bool where Names.Element == String {
    names.contains(s)
}
let dict = ["z": 1, "a": 2]
print(find("a", among: dict.keys))
print(dict.keys.sorted().joined(separator: ","))
print(dict.values.contains(1))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\na,z\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_contextual_uuid():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
extension UUID {
    static func fixed() -> UUID {
        UUID(uuid: (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15))
    }
}
struct Entry { let id: UUID }
print(Entry(id: .fixed()).id.uuidString)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "00010203-0405-0607-0809-0A0B0C0D0E0F\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_empty_constructor():
    source = r"""let names = [String: String]()
print(names.isEmpty)
var words = [String]()
words.append("hi")
print(words.count)
print([Int: [Int]]().keys.contains(1))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n1\nfalse\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_lazy_filter_path():
    source = r"""struct Entry { let id: String; let keep: Bool }
let rows = [Entry(id: "a", keep: false), Entry(id: "b", keep: true)]
let names = Set(rows.lazy.filter { $0.keep }.map(\.id))
print(names.count, names.contains("b"))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1 true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_set_contains_function():
    source = r"""let keys: Set<String> = ["yes"]
let entries = ["no", "yes"]
print(entries.contains(where: keys.contains))
print(entries.filter(keys.contains).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_reversed_enumerated():
    source = r"""let names = ["a","b","c"]
let indexed = names.enumerated().reversed()
for (i, name) in indexed where i != 1 { print(i, name) }
let pairs = Array(indexed)
print(pairs[1].offset, pairs[1].element)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 c\n0 a\n1 b\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_utf8_suffix():
    source = r"""let s = "aé🙂"
print(String(decoding: s.utf8.suffix(3), as: UTF8.self))
print(String(decoding: s.utf8.suffix(5), as: UTF8.self))
print(String(decoding: s.utf8.suffix(99), as: UTF8.self))
print(String(decoding: s.utf8.prefix(5), as: UTF8.self))
print(String(decoding: s.utf8.suffix(0), as: UTF8.self).count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "���\n�🙂\naé🙂\naé�\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_init_array_field():
    source = r"""struct Row { var text: String }
struct List {
    var rows: [Row]
    init(_ input: [Row]) {
        rows = input
        for i in rows.indices { rows[i].text = rows[i].text + "!" }
    }
}
let input = [Row(text: "a"), Row(text: "b")]
let list = List(input)
print(list.rows[1].text, input[1].text)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "b! b\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_control_scalar():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func test(_ s: String) {
    print(s.unicodeScalars.contains(where: CharacterSet.controlCharacters.contains))
}
test("a🙂")
test("a\t")
test("é\0")
test("")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false\ntrue\ntrue\nfalse\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_defer_exit():
    source = r"""struct Failed: Error {}
func work(_ fail: Bool) throws -> Int {
    var x = 1
    defer { print(x) }
    defer { x += 2 }
    for i in 0..<3 {
        defer { print(i) }
        if i == 0 { continue }
        break
    }
    x = 4
    if fail { throw Failed() }
    return x
}
print(try! work(false))
print(try? work(true) == nil)
func answer() -> String {
    var s = "hello"
    defer { s = "other" }
    return s
}
print(answer())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n1\n6\n4\n0\n1\n6\ntrue\nhello\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_range_windows():
    source = r"""func index(_ lines: [String]) -> Int {
    return lines.indices.dropFirst().first(where: { lines[$0] == "---" }) ?? -1
}
print(index([]))
print(index(["---"]))
print(index(["---", "a", "---"]))
print((4..<8).suffix(2).lowerBound)
print((4..<8).dropLast(9).upperBound)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-1\n-1\n2\n6\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_insert():
    source = r"""var text = "é!"
text.insert(contentsOf: "🥑", at: text.index(after: text.startIndex))
text.insert(contentsOf: "*", at: text.startIndex)
text.insert(contentsOf: ".", at: text.endIndex)
print(text)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "*é🥑!.\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_tuple_empty():
    source = r"""func parse(_ text: String) -> (fields: [String: String], body: String, missing: Int?) {
    return ([:], text, nil)
}
let result = parse("ok")
print(result.fields.count)
print(result.body)
print(result.missing == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\nok\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_string_last():
    source = r"""print("".last == nil)
print("abc".last == "c")
print("x😀".last == "😀")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_unicode_name():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func safe(_ s: String) -> String {
    s.map { c in
        c.isLetter || c.isNumber || c == "_" || c == "-" ? String(c) : "-"
    }.joined()
}
print(safe("X_9!àβ٣-😀"))
print("àβ".allSatisfy(\.isLetter))
print("¾٣".allSatisfy(\.isNumber))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "X_9-àβ٣--\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_static_transform():
    source = r"""func describe(_ x: Int) -> String { "global" }
enum Formatter {
    static func describe(_ x: Int) -> String {
        if x == 0 { return "end" }
        return [x - 1].map(describe).joined()
    }
    static func names(_ input: [Int]) -> String {
        input.map(describe).joined(separator: ",")
    }
}
print(Formatter.names([0, 1, 2]))
print([1].map(describe).joined())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "end,end,end\nglobal\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_callback_transform():
    source = r"""func double(_ value: Int) -> Int { value * 2 }
func project(_ n: Int?, _ convert: (Int) -> Int) -> Int {
    n.map(convert) ?? -1
}
func collect(_ values: [Int], _ convert: (Int) -> Int) -> [Int] {
    values.map(convert)
}
print(project(nil, double))
print(project(6, double))
print(collect([5,6], double)[0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-1\n12\n10\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_lazy_reverse_prefix():
    source = r"""struct Entry { let id: String }
func keep(_ entry: Entry) -> Bool {
    print(entry.id)
    return entry.id != "c"
}
func take(_ n: Int) -> String {
    let values = [Entry(id: "a"), Entry(id: "b"), Entry(id: "c"), Entry(id: "d")]
    let ids = values.reversed().lazy.filter { entry in
        keep(entry)
    }.prefix(n).map(\.id)
    return ids.joined()
}
print(take(2))
print(take(0))
print(take(10))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "d\nc\nb\ndb\n\nd\nc\nb\na\ndba\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_substring_cursor():
    source = r"""var text = "é[ok]"
var cursor = Substring(text)
text = "changed"
print(cursor.first == "é")
cursor = cursor.dropFirst()
print(cursor[cursor.index(after: cursor.startIndex)] == "o")
print(cursor.last == "]")
print(Substring().isEmpty)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_catch_where():
    source = r"""struct Failure: Error { let code: Int }
func run(_ code: Int) throws -> Int {
    do { throw Failure(code: code) }
    catch let error as Failure where error.code == 1 { return 11 }
    catch let error as Failure where error.code == 2 { return 22 }
}
print(try! run(1))
print(try! run(2))
print((try? run(3)) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "11\n22\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_cocoa_error():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func run(_ code: CocoaError.Code) throws -> Int {
    do { throw CocoaError(code) }
    catch CocoaError.fileReadNoSuchFile { return 1 }
    catch let error as CocoaError where error.code == .fileWriteNoPermission { return error.code.rawValue }
}
print(try! run(.fileReadNoSuchFile))
print(try! run(.fileWriteNoPermission))
print((try? run(.fileWriteUnknown)) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n513\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_file_cocoa():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func read(_ url: URL) throws -> String {
    try String(contentsOf: url, encoding: .utf8)
}
func load(_ url: URL) throws -> String {
    do { return try read(url) }
    catch let error as CocoaError where error.code == .fileReadNoSuchFile { return "missing" }
}
func remove(_ url: URL) throws -> Bool {
    do { try FileManager.default.removeItem(at: url) }
    catch CocoaError.fileNoSuchFile { return false }
    return true
}
let url = URL(fileURLWithPath: "/tmp/" + UUID().uuidString)
print(try! load(url))
print(try! remove(url))
func write(_ url: URL) throws {
    try "todo".write(to: url, atomically: true, encoding: .utf8)
}
try! write(url)
print(try! load(url))
print(try! remove(url))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "missing\nfalse\ntodo\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_predicate_keypaths():
    source = r"""struct Item { let name: String; let done: Bool }
var items = [Item(name: "a", done: false), Item(name: "b", done: true), Item(name: "c", done: false)]
print(items.contains(where: \.done))
print(items.allSatisfy(\.done))
items.removeAll(where: \.done)
print(items.map(\.name).joined())
print(items.contains(where: \.done))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse\nac\nfalse\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_split_trailing():
    source = r"""let text = ",one,é\n\nthree,"
let parts = text.split { $0 == "\n" || $0 == "," }.map(String.init)
print(parts.joined(separator: "|"))
print(text.split { $0 == "," }.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "one|é|three\n2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dict_default_read():
    source = r"""enum Mode { case enabled, disabled }
func fallback() -> Mode { print("default"); return .disabled }
let modes: [String: Mode] = ["known": .enabled]
print(modes["known", default: fallback()] == .enabled)
print(modes["unknown", default: fallback()] == .disabled)
print(modes["other", default: .disabled] == .disabled)
print(modes.count)
let groups: [String: [String]] = [:]
print(groups["a", default: []].count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ndefault\ntrue\ntrue\n1\n0\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dict_compact():
    source = r"""enum Mode { case on, off }
let modes: [String: Mode] = ["A": .on, "B": .off]
let chosen = Set(modes.compactMap { $0.value == .on ? $0.key : nil })
print(chosen.contains("A"))
print(chosen.contains("B"))
print(modes.flatMap { [$0.key, $0.key] }.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_range_bounds():
    source = r"""func last(_ a: [String]) -> Int {
    guard let end = a.indices.last, end >= 0 else { return -1 }
    return end
}
print(last([]))
print(last(["a", "b"]))
print((4...4).last ?? 0)
print((2..<8).first ?? 0)
print((2..<8).last(where: { $0 < 5 }) ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-1\n1\n4\n2\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_nested_field_append():
    source = r"""struct Row {
    let name: String
    var items: [String]
    let tag: Int
}
var rows = [Row(name: "a", items: [], tag: 1), Row(name: "b", items: ["x"], tag: 2)]
let before = rows
rows[1].items.append("y")
print(rows[1].items.joined())
print(before[1].items.joined())
print(rows[0].items.count)
print(rows[1].tag)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "xy\nx\n0\n2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_contextual_case():
    source = r"""enum Decision {
    case final(String), repair(String)
    func text() -> String {
        switch self {
        case .final(let s): return s
        case .repair(let s): return s
        }
    }
}
enum Stage: String { case initial, final = "done" }
print(Decision.final("ok").text())
print(Stage.final.rawValue)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "ok\ndone\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_dict_write():
    source = r"""struct Policy {
    var modes: [String: String]
    mutating func set(_ mode: String?, _ key: String) {
        modes[key] = mode
    }
}
var p = Policy(modes: ["a": "original"])
let original = p
p.set("changed", "a")
p.set("new", "b")
print(p.modes["a"] ?? "missing")
p.set(nil, "a")
p.set(nil, "unknown")
print(p.modes.count)
print(p.modes["b"] ?? "missing")
print(original.modes["a"] ?? "missing")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "changed\n1\nnew\noriginal\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dict_assignment_payload():
    source = r"""struct Pair { let x: Int; let y: String }
var dict: [String: Pair] = [:]
dict["k"] = Pair(x: 1, y: "before")
let copy = dict
dict["k"] = Pair(x: 2, y: "after")
let old = dict.removeValue(forKey: "k")
print(old?.y ?? "missing")
print(copy["k"]?.x ?? -1)
print(dict.isEmpty)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "after\n1\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dictionary_contains():
    source = r"""enum Mode { case hidden, direct }
let modes: [String: Mode] = ["A": .direct, "B": .hidden]
print(modes.values.contains { $0 == .hidden })
print(modes.keys.contains(where: { $0 == "Z" }))
print(modes.contains { $0.key == "A" && $0.value == .direct })
let names: Set<String> = ["one", "two"]
print(names.contains { $0 == "two" })
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_enum_transform():
    source = r"""enum Choice {
    case name(String)
    case group(Int)
    static func group(named s: String, in list: [Int]) -> Int? { list.first }
    static func select(_ items: [Int]) -> Choice? {
        group(named: "a", in: items).map(Self.group)
    }
}
if case .group(let n) = Choice.select([7])! { print(n) }
print(Choice.select([]) == nil)
let names = ["ok"].map(Choice.name)
if case .name(let s) = names[0] { print(s) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\ntrue\nok\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_set_first():
    source = r"""let names: Set<String> = ["name", "group"]
print(names.filter { $0 == "group" }.first!)
print(names.first(where: { $0 == "name" })!)
let empty = Set<String>()
print(empty.first == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "group\nname\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_int_overflow():
    source = r"""func check(_ value: Int, _ delta: Int) {
    let sum = value.addingReportingOverflow(delta)
    print(sum.overflow)
    print(sum.partialValue)
}
check(Int.max, 1)
check(Int.min, -1)
check(Int.min, Int.max)
let (partial, overflow) = Int.min.subtractingReportingOverflow(1)
print(partial == Int.max)
print(overflow)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n-9223372036854775808\ntrue\n9223372036854775807\nfalse\n-1\ntrue\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_remove_window():
    source = r"""var words = ["a","b","c","d"]
let saved = words
words.removeFirst(words.count - 2)
words.removeLast(1)
words.removeFirst(0)
words.append("e")
print(words.joined())
print(saved.joined())
words.removeLast(words.count)
print(words.isEmpty)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "ce\nabcd\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_dictionary_increment():
    source = r"""func initial() -> Int { print("default"); return 10 }
var values: [String: Int] = [:]
values["a", default: initial()] += 5
let saved = values
values["a", default: initial()] -= 2
print(values["a"] ?? 0)
print(saved["a"] ?? 0)
print(values.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "default\n13\n15\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_set_sorted():
    source = r"""let names: Set<String> = ["two", "one", "four"]
let sorted = names.filter { $0 != "four" }.sorted { $0 > $1 }
print(sorted.joined(separator: ","))
print(names.sorted().first!)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "two,one\nfour\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_set_window():
    source = r"""let names = ["left", "one", "two", "one", "right"]
let selected = Set(names[1..<4])
print(selected.count)
print(selected.contains("left"))
print(selected.union(names.suffix(1)).count)
print(Set(names.prefix(0)).isEmpty)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\nfalse\n3\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_element_store():
    source = r"""struct Context { var replacement: String? }
struct Entry { let name: String; var context: Context? }
func update() -> String { print("called"); return "edit" }
var entries = [Entry(name: "a", context: nil), Entry(name: "b", context: Context(replacement: "old"))]
let before = entries
entries[0].context?.replacement = update()
entries[1].context?.replacement = update()
print(entries[1].context?.replacement ?? "missing")
entries[1].context?.replacement = nil
print(entries[1].context?.replacement == nil)
print(before[1].context?.replacement ?? "missing")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "called\nedit\ntrue\nold\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_last_condition():
    source = r"""let names = ["a","b"]
if let last = names.last { print(last) }
if let first = names.indices.first { print(first) }
for i in names.indices {
    if i == names.indices.last { print(i) }
}
if let found = (names.first { $0 == "b" }) { print(found) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "b\n0\n1\nb\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_ternary_empty():
    source = r"""func parts(_ input: String) -> String {
    var values = input.isEmpty ? [] : ["context:" + input]
    values.append("end")
    return values.joined(separator: ",")
}
func size(_ flag: Bool) -> Int {
    let values = flag ? [:] : ["key": 3]
    return values.count
}
print(parts(""))
print(parts("ok"))
print(size(true))
print(size(false))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "end\ncontext:ok,end\n0\n1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_ternary_binding():
    source = r"""enum Kind { case user, other }
struct Message {
    let kind: Kind
    let text: String
    static func user(_ text: String) -> Message { Message(kind: .user, text: text) }
}
let input = [Message.user("first"), Message(kind: .other, text: "second")]
let output = input.map { m in m.kind == .other ? .user(m.text + "!") : m }
print(output[0].text)
print(output[1].text)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "first\nsecond!\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_conditional_concat():
    source = r"""enum Kind { case user }
struct Message {
    let text: String
    static func user(_ text: String) -> Message { Message(text: text) }
}
func make(_ prompt: String) -> [Message] {
    [.user("start")] + (prompt.isEmpty ? [] : [.user(prompt)])
}
print(make("").count)
print(make("ok")[1].text)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\nok\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_task_sleep():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let start = ContinuousClock.now
try! await Task.sleep(for: .milliseconds(5))
print(ContinuousClock.now >= start.advanced(by: .milliseconds(2)))
try! await Task.sleep(for: .seconds(-1))
print(Task.isCancelled)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_repeat_while():
    source = r"""var n = 0
repeat { n += 1 } while false
print(n)
repeat {
    n += 1
    if n == 3 { continue }
    print(n)
} while n < 3
print(n)
repeat {
    defer { n += 1 }
    break
} while true
print(n)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "1\n2\n3\n4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_optional_any_cast():
    source = r"""let info: [String: Any] = ["due": 2.5, "title": "test"]
print(info["due"] as? Double == 2.5, info["title"] is String)
print(info["missing"] is Int, info["title"] as? Int == nil)
print(info["title"] as! String)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true\nfalse true\ntest\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_deferred_optional_owner():
    source = r"""final class Token {
    var value: Int
    init(_ n: Int) { self.value = n }
    deinit { print("released", value) }
}
func run(_ n: Int) {
    let token: Token?
    if n < 0 { return }
    if n > 0 { token = Token(n) } else { token = nil }
    print(token?.value ?? 0)
}
run(-1)
run(0)
run(7)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n7\nreleased 7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_foundation_rounding():
    source = r"""import Foundation
let f: Float = -1.75
print(ceil(2.1) == 3.0, floor(-2.1) == -3.0, ceil(f) == -1.0, floor(f) == -2.0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true true true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_keyed_corruption():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Record: Decodable {
    let count: Int
    enum CodingKeys: String, CodingKey { case count }
    init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        count = try c.decode(Int.self, forKey: .count)
        if count < 0 {
            throw DecodingError.dataCorruptedError(forKey: .count, in: c, debugDescription: "negative count")
        }
    }
}
let bad = try? JSONDecoder().decode(Record.self, from: Data(#"{"count":-2}"#.utf8))
let good = try! JSONDecoder().decode(Record.self, from: Data(#"{"count":5}"#.utf8))
print(bad == nil, good.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true 5\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_utf8_predicate():
    source = r"""func valid(_ name: String) -> Bool {
    !name.isEmpty && name.utf8.count <= 48 && name.utf8.allSatisfy {
        (97...122).contains($0) || (48...57).contains($0) || $0 == 45 || $0 == 95
    }
}
print(valid("a-z_9"), valid("A"), valid("ç"), valid(""))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true false false false\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_write_subscript():
    source = r"""struct Settings {
    var profiles: [String: String] = [:]
    subscript(profile: String) -> String? {
        get { profiles[profile] }
        set { profiles[profile] = newValue }
    }
}
var settings = Settings()
settings["fast"] = "small"
let before = settings
settings["fast"] = nil
print(before["fast"] ?? "-", settings["fast"] == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "small true\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    bad = compiler("--lang=swift", "-e", source.replace("var settings =", "let settings ="))
    assert bad.returncode != 0 and "immutable" in bad.stderr, bad.stderr

def check_shared_owner():
    source = r"""final class Store {
    static let shared = Store()
    var count = 0
    init() { print("init") }
    deinit { print("released") }
    func increment() { count += 1 }
}
func bump() { let store = Store.shared; store.increment() }
bump()
bump()
print(Store.shared.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "init\n2\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_static_callback():
    if sys.platform != "darwin":
        return
    source = r"""struct Factory {
    static func make() -> Int { 42 }
    static func run(_ value: (() -> Int)?) -> Int {
        let produce = value ?? Self.make
        return produce()
    }
}
func alternate() -> Int { 7 }
print(Factory.run(nil), Factory.run(alternate))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42 7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_class_callback():
    if sys.platform != "darwin":
        return
    source = r"""final class Holder {
    let acquire: () throws -> Int
    init(_ f: @escaping () throws -> Int) { self.acquire = f }
    func call() throws -> Int { try acquire() }
}
func answer() throws -> Int { 42 }
let holder = Holder(answer)
print(try! holder.call())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_power_calls():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
import IOKit.pwr_mgt
func check() {
    var id: IOPMAssertionID = 0
    let result = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleSystemSleep as CFString,
        IOPMAssertionLevel(kIOPMAssertionLevelOn), "probe" as CFString, &id)
    if result == kIOReturnSuccess { _ = IOPMAssertionRelease(id) }
}
print(kIOPMAssertionTypePreventUserIdleSystemSleep, kIOPMAssertionLevelOn)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "PreventUserIdleSystemSleep 255\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_return_callback():
    if sys.platform != "darwin":
        return
    source = r"""func capture(_ n: Int) throws -> () -> Int {
    var value = n
    value += 1
    return { value }
}
let left = try! capture(3)
let right = try! capture(8)
print(left(), right(), left())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 9 4\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_nested_dictionary_write():
    source = r"""final class Store {
    static let shared = Store()
    var pins: [String: [String: Int]] = [:]
    static func pin(_ name: String, delta: Int) {
        let count = (shared.pins["dir"]?[name] ?? 0) + delta
        shared.pins["dir", default: [:]][name] = count > 0 ? count : nil
    }
}
Store.pin("a", delta: 2)
let before = Store.shared.pins
Store.pin("a", delta: -1)
Store.pin("b", delta: 1)
print(before["dir"]?["a"] ?? 0, Store.shared.pins["dir"]?["a"] ?? 0)
Store.pin("a", delta: -1)
print(Store.shared.pins["dir"]?["a"] == nil, Store.shared.pins["dir"]?["b"] ?? 0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 1\ntrue 1\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_extended_lifetime():
    source = r"""final class Pin {
    let n: Int
    init(_ n: Int) { self.n = n }
    deinit { print("released", n) }
}
func load() -> Int {
    let pin = Pin(1)
    defer { withExtendedLifetime(pin) {} }
    return withExtendedLifetime(Pin(2)) { held in
        let n = held.n
        print("reading", n)
        return n + pin.n
    }
}
print(load())
enum Problem: Error { case failed }
func fail() throws -> Int { throw Problem.failed }
func attempt() throws -> Int {
    return try withExtendedLifetime(Pin(4)) {
        let n = try fail()
        return n
    }
}
print((try? attempt()) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "reading 2\nreleased 2\nreleased 1\n3\nreleased 4\ntrue\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_local_record():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
func read() throws -> Int {
    struct Row: Decodable { let value: Int }
    return try JSONDecoder().decode(Row.self, from: Data(#"{"value":7}"#.utf8)).value
}
func label() -> String {
    struct Row { let value: String }
    return Row(value: "ok").value
}
print(try! read(), label())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7 ok\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_path_extension():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
let dir = URL(fileURLWithPath: "/files.d/messages.v2.json", isDirectory: true)
let base = dir.deletingPathExtension()
print(dir.pathExtension, base.path, base.hasDirectoryPath)
print(URL(fileURLWithPath: "/files.d/.hidden").deletingPathExtension().path)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "json /files.d/messages.v2 true\n/files.d/.hidden\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "process"
        built = compiler("-o", exe, "--lang=swift", "-e", source)
        assert built.returncode == 0, built.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout

def check_actor_clock():
    if sys.platform != "darwin":
        return
    source = """actor Budget {
    private let startedAt = ContinuousClock.now
    var started: Bool { ContinuousClock.now >= startedAt }
}
let a = Budget()
print(await a.started)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)


def check_actor_struct_args():
    source = """struct Usage {
    var tokens: Int
    var extra: Int?
    var estimated: Bool
}
actor Budget {
    var total = 0
    init(_ initial: Usage) { self.total = initial.tokens }
    func record(_ usage: Usage) -> Int {
        self.total = self.total + usage.tokens + (usage.extra ?? 0)
        return total
    }
}
let budget = Budget(Usage(tokens: 1, extra: nil, estimated: false))
var amount = Usage(tokens: 4, extra: 2, estimated: true)
let snapshot = amount
async let pending = budget.record(snapshot)
amount.tokens = 9
print(await pending)
print(await budget.record(amount))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n18\n", (r.stdout, r.stderr)
    bad = """final class Ref { var x = 1 }
struct Invalid { let ref: Ref }
actor A { func f(_ input: Invalid) -> Int { return 1 } }
let a = A()
print(await a.f(Invalid(ref: Ref())))"""
    r = compiler("--lang=swift", "-e", bad)
    assert r.returncode != 0 and "unsupported actor struct argument payload" in r.stderr, r.stderr


def check_actor_getters():
    source = """struct Usage {
    let count: Int
    let busy: Bool
}
actor Budget {
    private(set) var turns = 2
    var remaining: Int { 4 - turns }
    var used: Usage? { Usage(count: turns, busy: turns > 2) }
    func claim() { self.turns = self.turns + 1 }
}
let a = Budget()
print(await a.remaining)
await a.claim()
let used = await a.used
print(await a.remaining, used!.count, used!.busy)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\n1 3 true\n", (r.stdout, r.stderr)
    for bad, error in (("actor A { let x: Int { 1 } }", "requires var"),
                       ("actor A { private(set) var x: Int { 1 } }", "no setter"),
                       (source.replace("a.remaining", "a.remaining()"), "not callable")):
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_actor_defaults():
    source = """actor Budget {
    private var turns = 2
    private var enabled: Bool = true
    func claim() -> Int {
        if enabled { self.turns = self.turns + 1 }
        return turns
    }
}
actor Seeded {
    var count: Int = 9
    init(_ n: Int) { self.count = self.count + n }
    func read() -> Int { return count }
}
let a = Budget()
let b = Budget()
let c = Seeded(3)
print(await a.claim(), await a.claim(), await b.claim(), await c.read())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3 4 3 12\n", (r.stdout, r.stderr)


def check_actor_deinit():
    source = """actor Counter {
    var count: Int
    init(_ n: Int) { self.count = n }
    func add(_ n: Int) -> Int { self.count = self.count + n; return self.count }
    deinit { print(count) }
}
if false { let unused = Counter(99) }
let one = Counter(40)
let other = Counter(7)
async let pending = one.add(2)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n7\n", (r.stdout, r.stderr)
    for body, error in (("deinit {} deinit {}", "duplicate deinit"),
                        ("deinit { return 1 }", "deinit cannot return a value")):
        r = compiler("--lang=swift", "-e", "actor A { " + body + " }; let a = A()")
        assert r.returncode > 0 and error in r.stderr, r.stderr


def check_throwing_actor_init():
    if sys.platform != "darwin":
        return
    source = """import Foundation
actor Log {
    let url: URL
    let handle: FileHandle
    init(url: URL, fail: Int) throws {
        if fail == 1 { throw CancellationError() }
        self.url = url
        self.handle = try FileHandle(forWritingTo: url)
        if fail == 2 { return }
    }
    deinit { try? handle.close(); print(url.path.utf8.count) }
    func length() -> Int { return self.url.path.utf8.count }
}
let url = URL(fileURLWithPath: "/dev/null")
let failed = try? Log(url: url, fail: 1)
print(failed == nil)
let good = try Log(url: url, fail: 2)
print(await good.length())
let other = try! Log(url: url, fail: 0)
print(await other.length())
let missing = try? Log(url: URL(fileURLWithPath: "/dev/null/missing"), fail: 0)
print(missing == nil)
"""
    expected = "true\n9\n9\ntrue\n9\n9\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "throwing-actor"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for bad, error in (("try? ", "requires try"), ("throws ", "nonthrowing function")):
        r = compiler("--lang=swift", "-e", source.replace(bad, ""))
        assert r.returncode > 0 and error in r.stderr, r.stderr


def check_actor_urls():
    if sys.platform != "darwin":
        return
    source = """import Foundation
actor Log {
    let url: URL
    let seed: Int
    init(url: URL, seed: Int) {
        self.url = url
        self.seed = seed
    }
    func match(_ n: Int, _ other: URL, _ extra: Int) -> Int {
        if self.url.path == other.path { return self.seed + n + extra }
        return other.lastPathComponent.utf8.count
    }
}
let base = URL(fileURLWithPath: "/tmp", isDirectory: true)
let url = base.appendingPathComponent("log")
let log = Log(url: url, seed: 39)
let first = await log.match(1, url, 2)
print(first)
async let pending = log.match(1, base.appendingPathComponent("other"), 4)
async let same = log.match(3, url, 4)
print(await same)
print(await pending)
"""
    expected = "42\n46\n5\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "actor-url"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for bad in (source.replace("url: url,", "url: 1,"), source.replace("1, url, 2", "1, 0, 2")):
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode > 0 and "swift:" in r.stderr, r.stderr


def check_dates():
    if sys.platform != "darwin":
        return
    source = """import Foundation
struct Stamp: Equatable { let date: Date }
let epoch = Date(timeIntervalSince1970: 0)
let ref = Date(timeIntervalSinceReferenceDate: 0)
let interval: TimeInterval = 1.25
let d = ref.addingTimeInterval(interval)
print(epoch < ref)
print(d.timeIntervalSince(ref) == interval)
print(d.timeIntervalSince1970 == 978307201.25)
print(epoch.timeIntervalSinceReferenceDate == -978307200)
print(Stamp(date: d) == Stamp(date: Date(timeIntervalSince1970: 978307201.25)))
print(Date() > ref)
print(Date.now.timeIntervalSince1970 > 1700000000)
print(epoch.timeIntervalSinceNow < 0)
"""
    encode = r"""import Foundation
let epoch = Date(timeIntervalSince1970: 0)
let d = Date(timeIntervalSinceReferenceDate: 1.25)
let e = JSONEncoder()
FileHandle.standardOutput.write(try! e.encode(epoch))
FileHandle.standardOutput.write(Data("\n".utf8))
FileHandle.standardOutput.write(try! e.encode(d))
FileHandle.standardOutput.write(Data("\n".utf8))
"""
    for code, expected in ((source, "true\n" * 8), (encode, "-978307200\n1.25\n")):
        r = compiler("--lang=swift", "-e", code)
        assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "dates"
            r = compiler("-o", exe, "--lang=swift", "-e", code)
            assert r.returncode == 0, r.stderr
            assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for bad in ("Date(0)", "Date(timeIntervalSince1970: true)", "Date() == 0",
                "Date().timeIntervalSince(1)", "Date().addingTimeInterval(Date())"):
        r = compiler("--lang=swift", "-e", "import Foundation\nlet bad = " + bad)
        assert r.returncode != 0, bad


def check_url_collections():
    if sys.platform != "darwin":
        return
    source = """import Foundation
struct Cache {
    var contents: [URL: String] = [:]
    var directories: Set<URL> = []
}
let root = URL(fileURLWithPath: "/", isDirectory: true)
let file = root.appendingPathComponent("猫", isDirectory: false)
let same = URL(fileURLWithPath: "/猫", isDirectory: false)
let dir = URL(fileURLWithPath: "/猫", isDirectory: true)
var cache = Cache()
print(cache.contents.count, cache.directories.isEmpty)
cache.contents[file] = "one"
cache.contents[dir] = "two"
print(cache.contents[same]!)
print(cache.contents[dir]!)
print(file == same, file != dir, dir.hasDirectoryPath)
let seen: Set<URL> = [file, same, dir]
print(seen.count, seen.contains(same), seen.contains(root))
print(dir.deletingLastPathComponent() == root)
"""
    expected = "0 true\none\ntwo\ntrue true true\n2 true false\ntrue\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "url-cache"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for bad in ("struct Cache { var items: [String] = [:] }",
                "struct Cache { var items: [URL: String] = [] }",
                'var cache: [URL: String] = [:]; cache["path"] = "value"'):
        r = compiler("--lang=swift", "-e", "import Foundation\n" + bad)
        assert r.returncode != 0 and "swift:" in r.stderr, (bad, r.stderr)


def check_file_urls():
    if sys.platform != "darwin":
        return
    source = """import Foundation
struct Log { let url: URL }
func file(_ base: URL, _ name: String) -> URL {
    return base.appendingPathComponent(name, isDirectory: false)
}
let root = URL(fileURLWithPath: "/", isDirectory: true)
let dir = root.appendingPathComponent("/a b/", isDirectory: true)
let a = Log(url: file(dir, "猫.json"))
let b = file(dir, "two")
print(root.lastPathComponent)
print(root.deletingLastPathComponent().path)
print(dir.path)
print(a.url.path)
print(a.url.lastPathComponent)
print(a.url.deletingLastPathComponent().path)
print(b.path)
print(b.isFileURL)
print(URL(fileURLWithPath: "/one/").deletingLastPathComponent().path)
print(dir.appendingPathComponent("/child").path)
print(root.appendingPathComponent("file").path)
print(dir.appendingPathComponent("").path)
"""
    expected = "/\n/\n/a b\n/a b/猫.json\n猫.json\n/a b\n/a b/two\ntrue\n/\n/a b/child\n/file\n/a b\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "url"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for bad in ('URL(string: "https://example.com")', 'URL(fileURLWithPath: "relative")',
                'URL(fileURLWithPath: 1)', 'URL(fileURLWithPath: "/", isDirectory: 1)',
                'URL(fileURLWithPath: "/").appendingPathComponent(false)',
                'URL(fileURLWithPath: "/").unknownMember'):
        r = compiler("--lang=swift", "-e", "import Foundation\nlet u = " + bad)
        assert r.returncode > 0 and "swift:" in r.stderr, (bad, r.stderr)


def check_uuid_sets():
    if sys.platform != "darwin":
        return
    source = """import Foundation
struct Workspace: Equatable {
    public private(set) var modifiedChatIDs: Set<UUID>
    public private(set) var removedChatIDs: Set<UUID>
}
let first = UUID()
let second = UUID()
let ids = [first, second, first]
let ws = Workspace(modifiedChatIDs: Set(ids), removedChatIDs: [])
print(ws.modifiedChatIDs.count)
print(ws.modifiedChatIDs.contains(first))
print(ws.modifiedChatIDs.contains(UUID()))
print(ws.removedChatIDs == Set<UUID>())
print(ws == Workspace(modifiedChatIDs: [second, first], removedChatIDs: []))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\ntrue\nfalse\ntrue\ntrue\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("Set(ids)", 'Set<UUID>(["wrong"])'))
    assert r.returncode != 0 and "Set element type mismatch" in r.stderr, r.stderr


def check_string_sets():
    r = compiler("--lang=swift", "-e", """struct Chat {
    struct Listing {
        struct Tools {
            var toolNames: Set<String>?
            var toolGroupNames: Set<String>?
        }
    }
}
let tools = Chat.Listing.Tools(toolNames: ["run", "read", "run"], toolGroupNames: nil)
let names = tools.toolNames ?? []
let groups = tools.toolGroupNames ?? []
print(names.count)
print(names.contains("read"))
print(names.contains("write"))
print(groups.isEmpty)
let items = ["read", "run"]
print(names == Set(items))
print(names == Set(["read", "write"]))
print(groups == Set<String>())
var total = 0
for name in names { total = total + name.count }
print(total)
print(names == ["read", "run"])
let empty: Set<String>? = []
print(empty == nil)
let noItems: [String] = []
print(Set(noItems).isEmpty)
""")
    expected = "2\ntrue\nfalse\ntrue\ntrue\nfalse\ntrue\n7\ntrue\nfalse\ntrue\n"
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", """enum Tools {
    static let first = "a"
    static let names: Set<String> = [first, "b"]
    static let old = ["b": first, "c": first]
    static let all = names.union(old.keys).union(["d", "a"])
}
print(Tools.all.count, Tools.names.count, Tools.all.contains("c"))
""")
    assert r.returncode == 0 and r.stdout == "4 2 true\n", (r.stdout, r.stderr)
    for source in ('let a: Set<Int> = ["x"]', 'let a = ["x"]; let b: Set<String> = a',
                   'let a = Set(["x"]); print(a[0])', 'let a = Set()'):
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode != 0 and "swift:" in r.stderr, (source, r.stderr)


def check_integer_wrapper():
    source = r"""public struct AgentPID: RawRepresentable, Hashable, Codable, Sendable, Comparable,
  CustomStringConvertible, ExpressibleByIntegerLiteral
{
  public let rawValue: Int

  public init(rawValue: Int) { self.rawValue = rawValue }
  public init(_ rawValue: Int) { self.init(rawValue: rawValue) }
  public init(integerLiteral value: Int) { self.init(rawValue: value) }
  public var description: String { "#\(rawValue)" }

  public static func < (lhs: AgentPID, rhs: AgentPID) -> Bool { lhs.rawValue < rhs.rawValue }
}
let a: AgentPID = 4
let b = AgentPID(7)
print(a,b)
print(a < b, a <= 4, a > b, 7 >= b, b == 7)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "#4 #7\ntrue true false true true\n", (r.stdout, r.stderr)
    for invalid in (source.replace("rhs: AgentPID", "rhs: Int"),
                    source.replace("integerLiteral value", "other value"),
                    source.replace("let a: AgentPID = 4", "let n = 4; let a: AgentPID = n")):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_module_aliases():
    source = """public typealias Count = Int
typealias Size = Count
typealias Row = Box<Size>
struct Box<T> { let value: T }
let row: Row = Box<Int>(value: 42)
print(row.value)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    for invalid in ("typealias A = Missing", "typealias A = Int; typealias A = Bool",
                    "typealias A = Missing<Int>", "typealias A = A"):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_function_references():
    if sys.platform != "darwin":
        return
    source = """final class History {
    private var handles: [Int: @Sendable () -> Bool] = [:]
    func register(_ id: Int, stop: @escaping @Sendable () -> Bool) {
        self.handles[id] = stop
    }
    func invoke(_ id: Int) -> Bool {
        let stop = self.handles[id]
        return stop?() ?? false
    }
}
func accept() -> Bool { true }
func reject() -> Bool { false }
func run(_ callback: () -> Bool) -> Bool { callback() }
let h = History()
h.register(1, stop: accept)
h.register(2, stop: reject)
print(h.invoke(1))
print(h.invoke(2))
print(h.invoke(3))
print(run(accept))
public enum ProviderEvent: Sendable { case update(Int) }
public typealias ProviderEventHandler = @Sendable (ProviderEvent) async -> Void
func handle(_ event: ProviderEvent) async {
    switch event { case .update(let value): print(value) }
}
func dispatch(_ cb: @escaping ProviderEventHandler, _ event: ProviderEvent) async {
    await cb(event)
}
func twice(_ n: Int) async -> Int { return n * 2 }
func runAsync(_ cb: (Int) async -> Int) async -> Int { return await cb(21) }
await dispatch(handle, ProviderEvent.update(17))
print(await runAsync(twice))
public actor Host {
    public typealias Runner = @Sendable (String) async throws -> String
}
func echo(_ line: String) async throws -> String { return line + "!" }
func call(_ runner: Host.Runner) async throws -> String {
    return try await runner("hello")
}
print(try! await call(echo))
func fail(_ line: String) async throws -> String { throw CancellationError() }
let failed = try? await call(fail)
print(failed ?? "cancelled")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nfalse\nfalse\ntrue\n17\n42\nhello!\ncancelled\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "callbacks.swift"
        exe = Path(tmp) / "callbacks"
        path.write_text(source)
        native = compiler("-o", exe, path)
        assert native.returncode == 0, native.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    for invalid in (source.replace("accept() -> Bool { true }", "accept() -> Int { 1 }"),
                    source.replace("try await runner", "await runner"),
                    source.replace("await cb(event)", "cb(event)"),
                    source.replace("cb(event)", "cb(42)"),
                    source.replace("runAsync(twice)", "runAsync(handle)"),
                    "func f(_ x: @escaping Int) { print(x) }"):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_class_signatures():
    source = """final class Store {
    var id: Int
    init(_ row: Row) { self.id = row.id }
    func read(_ row: Row) -> Row { row }
}
struct Row { let id: Int; let title: String }
let input = Row(id: 7, title: "test")
let store = Store(input)
print(store.id)
print(store.read(input).title)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\ntest\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("init(_ row: Row)", "init(_ row: Row) -> Int"))
    assert r.returncode != 0 and "init cannot declare a return type" in r.stderr, r.stderr


def check_dictionary_layout():
    source = """struct PID: Hashable { let value: Int }
var byParent: [PID?: Int] = [:]
let root: PID? = nil
let child = PID(value: 0)
byParent[root] = 4
byParent[child] = 9
print(byParent[nil] ?? -1, byParent[child] ?? -1)
byParent[nil] = nil
print(byParent[root] ?? -1, byParent[child] ?? -1)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "4 9\n-1 9\n", (r.stdout, r.stderr)
    source = """struct Context {
    struct Revision {
        let providerState: [String: JSONValue]?
        let entries: [Int: Entry]
    }
}
enum JSONValue { case integer(Int) }
struct Entry { let value: Int }
let row = Context.Revision(providerState: ["key": JSONValue.integer(42)], entries: [1: Entry(value: 13)])
let state = row.providerState!
switch state["key"]! {
case .integer(let n): print(n)
}
print(row.entries[1]!.value)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n13\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("[Int: Entry]", "[Double: Entry]"))
    assert r.returncode > 0 and "unsupported dictionary key type" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", "struct Table { let values: [String: Missing]? }")
    assert r.returncode > 0 and "unknown type 'Missing'" in r.stderr, r.stderr

    source = """struct Record {
    let run: Event
    let name: String
}
final class History {
    var entries: [Int: Record] = [:]
}
struct Event { let id: Int }
let history = History()
history.entries[1] = Record(run: Event(id: 42), name: "test")
let record = history.entries[1]!
print(record.run.id)
print(record.name)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\ntest\n", (r.stdout, r.stderr)
    fields = "; ".join(f"let n{i}: String" for i in range(48))
    params = ", ".join(f'_ p{i}: String = "value{i}"' for i in range(48))
    stores = "; ".join(f"self.n{i} = p{i}" for i in range(48))
    source = f"struct Wide {{ {fields}; init({params}) {{ {stores} }} }}"
    r = compiler("--lang=swift", "-e", source + """
func make() -> Wide { Wide() }
let x = make()
print(x.n0, x.n32, x.n47)
""")
    assert r.returncode == 0 and r.stdout == "value0 value32 value47\n", (r.stdout, r.stderr)
    large = source + "\nstruct Large { let a: Wide; let b: Wide; let c: Wide; "
    r = compiler("--lang=swift", "-e", large + """}
func last(_ value: Large) -> String { value.c.n47 }
let item = Large(a: Wide(), b: Wide(), c: Wide())
print(last(item))
""")
    assert r.returncode == 0 and r.stdout == "value47\n", (r.stdout, r.stderr)
    padding = "; ".join(f"let n{i}: Wide" for i in range(5))  # 8 × 96 words
    limit = large + padding + " }"
    r = compiler("--lang=swift", "-e", limit + "; let tooWide: Large? = nil")
    assert r.returncode != 0 and "wire limit" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", limit + "\nclass Table { var values: [Int: Large] = [:] }")
    assert r.returncode != 0 and "unsupported dictionary value type" in r.stderr, r.stderr


def check_dictionary_equality():
    source = """struct Record: Equatable { let values: [String: String] }
let a = ["a": "one", "b": "two"]
let b = ["b": "two", "a": "one"]
print(a == b, a != b, a == [:])
print(a == ["a": "one", "c": "two"])
print(Record(values: a) == Record(values: b))
print(a == ["a": "one", "b": "three"])
let none: Int? = nil
let x = [1: none]
print(x == [1: none], x == [2: none])
print([1: 0.0] == [1: -0.0])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == (
        "true false false\nfalse\ntrue\nfalse\ntrue false\ntrue\n"), (r.stdout, r.stderr)
    bad = "struct V { let x: Int }; let a = [1: V(x: 2)]; print(a == a)"
    r = compiler("--lang=swift", "-e", bad)
    assert r.returncode != 0 and "Equatable values" in r.stderr, r.stderr


def check_dictionaries():
    r = compiler("--lang=swift", "-e", 'var d = ["a": "x"]; print(d); print(d.values); d.removeAll(); print(d)')
    assert r.returncode == 0 and r.stdout == '["a": "x"]\n["x"]\n[:]\n', (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", """var a: [Int: Int] = [:]
print(a.isEmpty)
a[1] = 4
a[2] = 9
let b = a
a[1] = 5
print(a[1] ?? -1)
print(b[1] ?? -1)
print(a.count)
print(a.removeValue(forKey: 1) ?? -1)
print(a[2] ?? -1)
print(a[1] ?? -1)
a[2] = nil
print(a.count)
var s = ["a": 24, "b": 42]
print(s["b"] ?? -1)
let snapshot = Array(s.values)
s.removeAll(keepingCapacity: true)
print(s.count)
var total = 0
for v in snapshot { total = total + v }
print(total)
""")
    assert r.returncode == 0 and r.stdout == "true\n5\n4\n2\n5\n9\n-1\n0\n42\n0\n66\n", (r.stdout, r.stderr)
    for invalid in ("let d: [Int: Int] = [:]; d[0] = 2",
                    'var d: [Int: Int] = [:]; d["x"] = 1'):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr
    if sys.platform == "darwin":
        r = compiler("--lang=swift", "-e", """import Foundation
final class Waiters {
    private var table: [UUID: Int] = [:]
    func put(_ key: UUID, _ x: Int) -> Int {
        self.table[key] = x
        return self.table.count
    }
    func take(_ key: UUID) -> Int? {
        return self.table.removeValue(forKey: key)
    }
}
let w = Waiters()
let k = UUID()
print(w.put(k, 42))
print(w.take(UUID()) ?? -1)
print(w.take(k) ?? -1)
print(w.take(k) ?? -1)
""")
        assert r.returncode == 0 and r.stdout == "1\n-1\n42\n-1\n", (r.stdout, r.stderr)


def check_enum_arrays():
    source = """enum Tree {
    case leaf(Int)
    case branch([Tree])
}
func total(_ tree: Tree) -> Int {
    switch tree {
    case .leaf(let n): return n
    case .branch(let children):
        var sum = 0
        for child in children { sum = sum + total(child) }
        return sum
    }
}
let tree = Tree.branch([.branch([.leaf(1)]), .branch([]), .leaf(41)])
print(total(tree))
enum Token: Equatable { case text(String), number(Int) }
let tokens = [Token.text("one"), Token.number(2)]
print(tokens == [Token.text("one"), Token.number(2)])
print(tokens == [Token.text("two"), Token.number(2)])
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\ntrue\nfalse\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "print(tree)")
    assert r.returncode != 0 and "printing recursive enum" in r.stderr, r.stderr


def check_inout_struct():
    source = """struct Limits { var n: Int; var time: Int? }
enum Cap {
    case calls(Int, Bool)
    case time(Int)
    func disable(_ limits: inout Limits) {
        switch self {
        case .calls: limits.n = 0
        case .time: limits.time = nil
        }
    }
}
struct Controller {
    func bump(_ a: inout Limits, _ b: inout Limits) -> Int {
        let n = a.n
        a.n = b.n
        b.n = n
        return n
    }
}
func clear(_ limits: inout Limits) { Cap.time(23).disable(&limits) }
var a = Limits(n: 4, time: 23)
var b = Limits(n: 9, time: 42)
print(Controller().bump(&a, &b))
print(a.n, b.n)
clear(&a)
Cap.calls(2, false).disable(&b)
print(a.time == nil, b.n, b.time ?? 0)
"""
    expected = "4\n9 4\ntrue 0 42\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "inout"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for invalid, message in [
        (source.replace("bump(&a, &b)", "bump(&a, &a)"), "overlapping inout"),
        (source.replace("var a =", "let a ="), "mutable variable"),
        (source.replace("clear(&a)", "clear(a)"), "pass '&variable'"),
        (source + "var c = Controller(); clear(&c)", "exact parameter type"),
    ]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode > 0 and message in r.stderr, r.stderr


def check_enum_layout():
    source = """enum Attention { case approval(Request) }
struct Process { let action: Attention }
enum Action {
    case read
    func run(_ process: Process) -> Int {
        switch process.action { case .approval(let request): return request.id }
    }
}
struct Request { let id: Int }
print(Action.read.run(Process(action: Attention.approval(Request(id: 42)))))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        model = Path(tmp) / "Models.swift"
        tooling = Path(tmp) / "Tooling.swift"
        main = Path(tmp) / "main.swift"
        model.write_text("""struct ToolResult {
    let content: [ContentPart]
    let importance: Importance
}
enum ContentPart {
    case result(ToolResult)
    case rating(Importance)
    case text(String)
}
""")
        tooling.write_text("enum Importance: String { case normal, important }")
        main.write_text("""let result = ToolResult(content: [.text("ok")], importance: .important)
let part = ContentPart.result(result)
switch part {
case .result(let value): print(value.content.count, value.importance.rawValue)
default: print(0)
}
""")
        for inputs in [(model, tooling), (tooling, model)]:
            r = compiler(*inputs, main)
            assert r.returncode == 0 and r.stdout == "1 important\n", (r.stdout, r.stderr)
        r = compiler(model, main)
        assert r.returncode > 0 and "unknown type 'Importance'" in r.stderr, r.stderr
        for invalid in ["enum A { case next(A) }",
                        "enum A { case next(B) }\nstruct B { let value: A }"]:
            r = compiler("--lang=swift", "-e", invalid)
            assert r.returncode > 0 and "recursive value layout" in r.stderr, r.stderr


def check_enum_capacity():
    source = "".join(f"enum E{i}: String {{ case value{i} }}\n" for i in range(256))
    r = compiler("--lang=swift", "-e", source + "print(E0.value0.rawValue, E255.value255.rawValue)")
    assert r.returncode == 0 and r.stdout == "value0 value255\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "enum Overflow { case extra }")
    assert r.returncode > 0 and "too many enums" in r.stderr, r.stderr


def check_package_access():
    source = """package struct Tool {
    package static let limit = 64
    package var count: Int
    package var display: Int { count + 1 }
}
package func read(_ tool: Tool) -> Int { tool.display }
var package = 1
package = read(Tool(count: package))
print(package, Tool.limit)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2 64\n", (r.stdout, r.stderr)


def check_json_any():
    if sys.platform != "darwin":
        return
    source = """import Foundation
enum Value: Equatable {
    case integer(Int)
    case nothing
    init(json: Any) {
        guard let value = json as? Int else {
            self = .nothing
            return
        }
        self = .integer(value)
    }
}
func inspect(_ json: Any) {
    if let row = json as? [Any] {
        print(row.count, row[0] is Bool, row[1] is Double)
        if let n = row[2] as? String { print(n) }
    }
    if let map = json as? [String: Any] {
        if let item = map["a"] { print(item is NSNull) }
        if let item = map["b"] { print(item is Int, item is Bool) }
    }
}
let row: [Any] = [true, 2.5, "ok"]
let map: [String: Any] = ["a": NSNull(), "b": 42, "c": row]
inspect(row)
inspect(map)
print(Value(json: 23) == .integer(23), Value(json: false) == .nothing)
let x = "text" as Any
print(x is String, x is Double)
print(x as? Int ?? 7, x is String ? 1 : 0)
"""
    expected = "3 true true\nok\ntrue\ntrue false\ntrue true\ntrue false\n7 1\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "any"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for invalid in ["let x: Any = nil", "struct X {}\nlet x: Any = X()"]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode > 0 and "swift:" in r.stderr, r.stderr


def check_enum_initializers():
    source = """enum Value: Equatable {
    case integer(Int)
    case nothing
    case text(String)
    init(_ n: Int, add: Int = 2) {
        let v = n + add
        if v > 0 { self = .integer(v) }
        else if v == 0 { self = .text("zero") }
        else { self = .nothing }
    }
    init(json: Int?) {
        guard let value = json else {
            self = .nothing
            return
        }
        self = .integer(value)
    }
}
print(Value(3) == .integer(5), Value(0, add: 0) == .text("zero"), Value(-3) == .nothing)
print(Value(json: nil) == .nothing, Value(json: 7) == .integer(7))
enum Key: String {
    case name
    init(_ n: Int) { self = .name }
}
print(Key(2).rawValue, Key(rawValue: "name") != nil)
"""
    expected = "true true true\ntrue true\nname true\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "enum-init"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for invalid in [source.replace("return", ""), source.replace("self = .text(\"zero\")", ""),
                    source.replace("init(json: Int?)", "init(_ n: Int, add: Int)")]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode > 0 and "swift:" in r.stderr, r.stderr


def check_recursive_equality():
    source = """enum Tree: Equatable {
    case leaf(Int)
    case branch([Tree])
}
func build(_ n: Int, _ value: Int) -> Tree {
    if n == 0 { return .leaf(value) }
    return .branch([.leaf(n), build(n - 1, value)])
}
let a = build(32, 1)
print(a == build(32, 1), a != build(32, 2), a == build(31, 1))
struct Node: Equatable { let children: [String: Node] }
let leaf = Node(children: [:])
let tree = Node(children: ["a": leaf])
print(tree == Node(children: ["a": leaf]), tree != leaf)
"""
    expected = "true true false\ntrue true\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "tree"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected


def check_enum_defaults():
    source = """struct Goal {
    enum Status: String { case paused, active }
    var status: Status = .active
}
struct Review { var state: State = .pending }
enum State: String { case done, pending }
struct TaskInfo {
    let state: State
    init(state: State = .done) { self.state = state }
}
print(Goal().status.rawValue)
print(Goal(status: .paused).status.rawValue)
print(Review().state.rawValue)
print(TaskInfo().state.rawValue)
enum ResultState { case idle, active, failed(Int) }
struct Job { var state: ResultState = .active }
switch Job().state { case .active: print(42); default: print(0) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "active\npaused\npending\ndone\n42\n", (r.stdout, r.stderr)
    for bad, message in (
        ("struct A { var x: Int = .active }", "requires an enum type"),
        ("enum E { case a }; struct A { var x: E = .missing }", "has no case"),
        ("enum E { case a(Int) }; struct A { var x: E = .a }", "requires a payload"),
    ):
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode > 0 and message in r.stderr, r.stderr


def check_struct_capacity():
    models = "".join(f"struct M{i} {{ let n: Int; init(_ n: Int) {{ self.n = n }} }}\n"
                     for i in range(300))
    r = compiler("--lang=swift", "-e", models + "print(M299(42).n)")
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)


def check_function_capacity():
    methods = "".join(f"static func value{i}() -> Int {{ {i} }}\n" for i in range(600))
    source = "enum Tools {\n" + methods + "}\nprint(Tools.value599())"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "599\n", (r.stdout, r.stderr)


def check_type_capacity():
    # 25 distinct enums, structs and two optional layers per enum.
    models = "".join(f"enum State{i} {{ case active }}\n"
                     f"struct Model{i} {{ let state: State{i}?? }}\n" for i in range(25))
    source = models + "let value = Model24(state: nil)\nprint(value.state == nil)"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)


def check_static_getters():
    source = "struct S { static let base = 41; static var value: Int { base + 1 }; }; print(S.value)"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
    for bad in ("struct S { static var value = 42 }", source.replace("S.value)", "S.value())"),
                "struct S { static var x: Int { 1 }; static var x: Int { 2 } }",
                "struct S { static let x = 1; static var x: Int { 2 } }"):
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode > 0 and "swift:" in r.stderr, (bad, r.stderr)
    if sys.platform != "darwin":
        return
    source = """import Foundation
struct Scope {
    @TaskLocal static var id = 1
    static var current: Int { id }
    static var next: Int { current + 1 }
    static func read() -> Int { next }
}
enum Paths {
    static var directory: URL { URL(fileURLWithPath: "/tmp", isDirectory: true) }
}
print(Scope.current)
let changed = Scope.$id.withValue(41) { Scope.read() }
print(changed)
print(Scope.next)
print(Paths.directory.path)
"""
    expected = "1\n42\n2\n/tmp\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "getters"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected


def check_unsigned_literals():
    source = """struct Seeds {
    static let high: UInt64 = 0xCBF2_9CE4_8422_2325
    let low: UInt64 = 0x8422_2325_CBF2_9CE4
}
func seed(_ n: UInt64) -> UInt64 { return n }
let limit: UInt64 = 18_446_744_073_709_551_615
print(Seeds.high, Seeds().low, limit, seed(0x8000000000000000))
"""
    r = compiler("--lang=swift", "-e", source)
    expected = "14695981039346656037 9521211207457086692 18446744073709551615 9223372036854775808\n"
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    for bad in ("let x: UInt64 = 18446744073709551616", "let x: UInt64 = 0x10000000000000000",
                "let x: Int = 0x8000000000000000", "let x = 9223372036854775808"):
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_static_generics():
    decl = """enum Search {
    static let offset = 2
    static func size<T: Collection>(_ names: T, plus extra: Int) -> Int where T.Element == String {
        return names.count + extra + offset
    }
    static func via<T: Collection>(_ names: T) -> Int where T.Element == String {
        return size(names, plus: 4)
    }
}
"""
    source = decl + """print(Search.size(["a","b"], plus: 1), Search.via(["abc"]))
let names: Set<String> = ["one"]
print(Search.size(names, plus: 0))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5 7\n3\n", (r.stdout, r.stderr)
    for args, error in [('1, plus: 1', "does not conform"), ('[1], plus: 1', "where equality"),
                        ('["x"], wrong: 1', "argument label")]:
        r = compiler("--lang=swift", "-e", decl + f"print(Search.size({args}))")
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_characters():
    source = """enum Prefix {
    static let marker: Character = "💡"
    static let prefixes: Set<Character> = ["/", "$", "💡"]
    static func match(_ input: String) -> Bool {
        guard let first = input.first, prefixes.contains(first) else { return false }
        return true
    }
}
print(Prefix.match("/ok"), Prefix.match("$ok"), Prefix.match("💡test"), Prefix.match(""), Prefix.match("x"))
var text = "école"
let ch = text.first
text = "a"
print(ch ?? "?", ch == nil)
print(Prefix.marker == "💡")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true true true false false\né false\ntrue\n", (r.stdout, r.stderr)
    for invalid in ('let ch: Character = ""', 'let ch: Character = "ab"',
                    'let s = "x"; let ch: Character = s', 'let bad: Set<Character> = ["two"]'):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_tuple_labels():
    source = """struct Tint {
    let n: Int
    var rgb: (red: Int, green: Int, blue: Int) { (n, n + 1, n + 2) }
}
var color = Tint(n: 40).rgb
print(color.red, color.1, color.blue)
color.0 = 7
color.green = 8
print(color)
let pair = (x: 2, y: 3)
print(pair.y, pair.0)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "40 41 42\n(red: 7, green: 8, blue: 42)\n3 2\n", (r.stdout, r.stderr)
    for invalid in ("let v = (x: 1, x: 2)", "let v: (x: Int, y: Int) = (a: 1, b: 2)",
                    "let a = (x: 1, y: 2); let b = (1, 2); print(b.x)"):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_callback_defaults():
    if sys.platform != "darwin":
        return
    source = """enum Commands {
    static func run(_ pid: Int, limit: Int? = nil, onAdmitted: @escaping @Sendable () async -> Void = {}, count: Int) async -> Int {
        await onAdmitted()
        return pid + (limit ?? count)
    }
}
func announce() async { print(7) }
print(await Commands.run(1, count: 2))
print(await Commands.run(2, onAdmitted: announce, count: 4))
print(await Commands.run(3, limit: 6, count: 8))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\n7\n6\n9\n", (r.stdout, r.stderr)
    for invalid in (source.replace("1, count: 2", "1"),
                    source.replace("1, count: 2", "1, wrong: 2"),
                    source.replace("= {}", "= { print(1) }")):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_task_handles():
    if sys.platform != "darwin":
        return
    source = """struct Launch {
    let task: Task<String, Error>
}
func work(_ value: String) async throws -> String {
    if value == "" { throw CancellationError() }
    return value + "!"
}
func launch(_ value: String) -> Launch {
    let handle = Task { try await work(value) }
    return Launch(task: handle)
}
let a = launch("first")
let b = launch("second")
print(try! await a.task.value)
print(try! await b.task.value)
let copy = a.task
copy.cancel()
print(a.task.isCancelled)
print(try! await copy.value)
let failed = launch("")
let bad = try? await failed.task.value
print(bad ?? "failed")
let number: Task<Int, Never> = Task { 42 }
print(await number.value)
func complete() async { print("done") }
let end = Task<Void, Never> { await complete() }
await end.value
"""
    expected = "first!\nsecond!\ntrue\nfirst!\nfailed\n42\ndone\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "tasks"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for invalid, error in (
        (source.replace("try! await a.task.value", "await a.task.value"), "requires try"),
        (source.replace("await number.value", "number.value"), "requires await"),
        (source.replace("let handle = Task {", "let handle = Task<String, Never> {"), "failure type"),
        ("let t = Task<Int, Never> { false }", "does not match"),
    ):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_task_locals():
    if sys.platform != "darwin":
        return
    source = """struct Scope: Sendable {
    @TaskLocal static var current: Scope?
    let id: Int
}
enum Policy {
    @TaskLocal public static var active = false
    @TaskLocal static var count = 7
}
func readID() -> Int {
    let scope = Scope.current
    return scope == nil ? -1 : scope!.id
}
func nested() -> Int {
    print(readID())
    let inner = Scope.$current.withValue(Scope(id: 9)) { readID() }
    print(inner)
    return readID()
}
func readPolicy() async -> Bool { Policy.active }
print(readID())
let result = Scope.$current.withValue(Scope(id: 4)) { nested() }
print(result)
print(readID())
let active = await Policy.$active.withValue(true) { await readPolicy() }
print(active)
print(Policy.active)
print(Policy.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "-1\n4\n9\n4\n-1\ntrue\nfalse\n7\n", (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "scope.swift"
        exe = Path(tmp) / "scope"
        path.write_text(source)
        native = compiler("-o", exe, path)
        assert native.returncode == 0, native.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == r.stdout
    throwing = """enum Context {
    @TaskLocal static var id = 2
}
func read(_ fail: Bool) async throws -> Int {
    print(Context.id)
    if fail { throw CancellationError() }
    return Context.id
}
func nested(_ fail: Bool) async throws -> Int {
    return try await Context.$id.withValue(5) {
        try await Context.$id.withValue(7) { try await read(fail) }
    }
}
let good = try? await nested(false)
print(good ?? -1)
print(Context.id)
let bad = try? await nested(true)
print(bad ?? -1)
print(Context.id)
let direct = try? await Context.$id.withValue(9) { try await read(true) }
print(direct ?? -1)
print(Context.id)
"""
    r = compiler("--lang=swift", "-e", throwing)
    assert r.returncode == 0 and r.stdout == "7\n7\n2\n7\n-1\n2\n9\n-1\n2\n", (r.stdout, r.stderr)
    declarations = """actor Counter { func read() -> Int { Scope.id } }
enum Scope { @TaskLocal static var id = 4 }
"""
    bind = "print(Scope.$id.withValue(7) { Scope.id })\nprint(Scope.id)\n"
    instance = "let c = Counter()\nprint(await c.read())\n"
    r = compiler("--lang=swift", "-e", declarations + bind)
    assert r.returncode == 0 and r.stdout == "7\n4\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", declarations + instance)
    assert r.returncode == 0 and r.stdout == "4\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", declarations + bind + instance)
    assert r.returncode != 0 and "without actor instances" in r.stderr, r.stderr
    for invalid, error in (
        (throwing.replace("direct = try? await", "direct = await"), "requires try"),
        ("enum Scope { @TaskLocal static var value: Int }", "needs a default"),
        ("struct Scope { @TaskLocal var name: String? }", "expected 'static'"),
        ("enum Scope { static let id = 1 }; print(Scope.$id)", "expected a task-local property"),
    ):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_continuations():
    if sys.platform != "darwin":
        return
    with tempfile.TemporaryDirectory() as tmp:
        swift = Path(tmp) / "main.swift"
        exe = Path(tmp) / "app"
        swift.write_text("""import Foundation
let answer = await withCheckedContinuation { (reply: CheckedContinuation<Int, Never>) in
    reply.resume(returning: 42)
}
print(answer)
func fetch() async throws -> Int {
    return try await withCheckedThrowingContinuation { (c: CheckedContinuation<Int, any Error>) in
        c.resume(throwing: CancellationError())
    }
}
let cancelled = try? await fetch()
print(cancelled ?? -1)
try await withCheckedThrowingContinuation { (c: CheckedContinuation<Void, any Error>) in
    var waiters: [UUID: CheckedContinuation<Void, any Error>] = [:]
    let id = UUID()
    waiters[id] = c
    let pending = Array(waiters.values)
    waiters.removeAll(keepingCapacity: true)
    for waiter in pending { waiter.resume() }
}
print("done")
let job = try? await withCheckedThrowingContinuation { (reply: CheckedContinuation<Int, any Error>) in
    var replies: [Int: CheckedContinuation<Int, any Error>] = [:]
    replies[1] = reply
    replies.removeValue(forKey: 2)?.resume(returning: 0)
    replies.removeValue(forKey: 1)?.resume(returning: 12)
}
print(job ?? -1)
""")
        r = compiler("-o", exe, swift)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], timeout=10) == b"42\n-1\ndone\n12\n"
        swift.write_text("""await withCheckedContinuation { (reply: CheckedContinuation<Void, Never>) in
    let alias = reply
    reply.resume()
    alias.resume()
}
""")
        r = compiler("-o", exe, swift)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([exe], timeout=10)
        assert r.returncode in (-signal.SIGTRAP, -signal.SIGILL), r.returncode
    r = compiler("--lang=swift", "-e", """await withCheckedContinuation {
        (reply: CheckedContinuation<Int, Never>) in
        reply.resume(throwing: CancellationError())
    }""")
    assert r.returncode != 0 and "Never continuation" in r.stderr, r.stderr


def check_static_overloads():
    source = r"""enum Policy {
    static func select(in n: Int) -> Int {
        return select(in: n, extra: true)
    }
    static func select(in n: Int, extra: Bool) -> Int {
        return extra ? n + 1 : n
    }
    static func select(in b: Bool) -> Int { return b ? 10 : 20 }
    static func select(from n: Int) -> Int { return n * 2 }
}
print(Policy.select(in: 4))
print(Policy.select(in: 4, extra: false))
print(Policy.select(in: true))
print(Policy.select(from: 4))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == '5\n4\n10\n8\n', (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "print(Policy.select(other: 2))")
    assert r.returncode != 0 and "no matching overload" in r.stderr, r.stderr
    duplicate = "enum E { static func f(_ a: Int) -> Int { return a } static func f(_ b: Int) -> Int { return b } }"
    r = compiler("--lang=swift", "-e", duplicate)
    assert r.returncode != 0 and "duplicate function" in r.stderr, r.stderr

def check_static_names():
    source = r"""enum AgentTranscriptEditor {
    static func answeringUnansweredToolCalls(_ n: Int) -> Int { return n + 1 }
    static func answeringUnansweredToolCallsAgain(_ n: Int) -> Int {
        return answeringUnansweredToolCalls(n) + 1
    }
}
print(AgentTranscriptEditor.answeringUnansweredToolCalls(1))
print(AgentTranscriptEditor.answeringUnansweredToolCallsAgain(1))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == '2\n3\n', (r.stdout, r.stderr)


def check_static_strings():
    source = """struct Prompt {
    let name: String
    static let marker = Skill.marker
    static let all = [one, two]
    static let one = Prompt(name: marker)
    static let two = Prompt(name: "second")
}
enum Skill { static let marker = "$ARGS" }
print(Prompt.marker)
print(Prompt.all[0].name, Prompt.all[1].name)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "$ARGS\n$ARGS second\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "enum A { static let x = B.y }; enum B { static let y = A.x }")
    assert r.returncode != 0 and "cyclic static type inference" in r.stderr, r.stderr
    many = "enum Many {" + "".join(f"static let n{i} = {i};" for i in range(300)) + "}"
    r = compiler("--lang=swift", "-e", many + "; print(Many.n299)")
    assert r.returncode == 0 and r.stdout == "299\n", (r.stdout, r.stderr)
    source = r"""public enum MaiContextTools {
  public static let listName = "context_list"
  public static let recallName = "context_recall"
  public static let removeName = "context_remove"
  public static let rewriteName = "context_rewrite"
  public static let compactName = "context_compact"
  public static let groupID = "context"

  public static let toolNames = [listName, recallName, removeName, rewriteName, compactName]
    static let other: [String] = ["hello", listName, "hello"]
}
let listName = "shadow"
print(MaiContextTools.toolNames)
print(MaiContextTools.other)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == '["context_list", "context_recall", "context_remove", "context_rewrite", "context_compact"]\n["hello", "context_list", "hello"]\n', (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "enum Token { static let names = [missing] }")
    assert r.returncode != 0 and "unknown static constant" in r.stderr, r.stderr

def check_static_arrays():
    with tempfile.TemporaryDirectory() as tmp:
        tools = Path(tmp) / "Tools.swift"
        model = Path(tmp) / "Item.swift"
        main = Path(tmp) / "main.swift"
        tools.write_text("""enum Tools {
    static let single = Item(name: "second", args: [])
    static let all: [Item] = [
        Item(name: "first", args: ["a", "b",]),
        single,
    ]
    static let empty: [Item] = []
    static let nums: [Int] = [41, 42,]
}
""")
        model.write_text("""struct Item {
    let name: String
    let args: [String]
}
""")
        main.write_text("""print(Tools.all.count)
print(Tools.all[0].name)
print(Tools.all[0].args.count)
print(Tools.all[1].name)
print(Tools.empty.count)
var nums = Tools.nums
nums[0] = 9
print(Tools.nums[0])
""")
        expected = "2\nfirst\n2\nsecond\n0\n41\n"
        for files in ((tools, model, main), (model, tools, main)):
            r = compiler(*files)
            assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
        exe = Path(tmp) / "arrays"
        r = compiler("-o", exe, tools, model, main)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for bad in ("[Unknown] = []", "[Int] = [true]", "[Bool] = [1]", "[Int] = [1,"):
        r = compiler("--lang=swift", "-e", "enum Bad { static let list: " + bad + " }")
        assert r.returncode > 0 and "swift:" in r.stderr, (bad, r.stderr)


def check_static_constructors():
    source = """enum Tools {
    static let id = "context"
    static let names = ["a", "b", "a"]
    static let group = Group(id: id, description: "abc" + "def", names: Set(names))
    static let base = Item(value: 41)
    static let updated: Item = {
        var item = base
        item.value += 1
        print(7)
        return item
    }()
    static let count: Int = readUpdated()
    static func readUpdated() -> Int { print(8); return updated.value }
    static let box: Box = Box(seed())
    static func seed() -> Int { print(70); return 41 }
    static func read() -> Int { return box.count }
}
struct Item { var value: Int }
struct Group {
    let id: String
    let description: String
    let names: Set<String>
}
final class Box {
    var count: Int
    init(_ n: Int) { self.count = n }
    func bump() { self.count += 1 }
}
print(Tools.group.id)
print(Tools.group.description)
print(Tools.group.names.count)
Tools.box.bump()
print(Tools.read())
print(Tools.box.count)
print(Tools.count)
print(Tools.count)
print(Tools.updated.value)
print(Tools.base.value)
"""
    expected = "context\nabcdef\n2\n70\n42\n42\n8\n7\n42\n42\n42\n41\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "static"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    for bad in ("{ return 1 }(2)", "Pair(x: 1)"):
        r = compiler("--lang=swift", "-e", "struct Pair { let x: Int; static let p: Int = " + bad + " }")
        assert r.returncode > 0 and "swift:" in r.stderr, (bad, r.stderr)
    for bad in ("Missing()", "Pair(x: true)", "Pair(x: 1", "Pair(x: 1, x: 2)"):
        r = compiler("--lang=swift", "-e", "struct Pair { let x: Int; static let p = " + bad + " }")
        assert r.returncode > 0 and "swift:" in r.stderr, (bad, r.stderr)


def check_option_sets():
    source = """struct Flags: OptionSet, Codable {
    let rawValue: UInt
    init(rawValue: UInt) { self.rawValue = rawValue }
    static let read = Flags(rawValue: 1 << 0)
    static let write = Flags(rawValue: 1 << 1)
    static let top = Flags(rawValue: 1 << 63)
    static let both: Flags = [.read, .write]
}
struct Request {
    var flags: Flags
    init(flags: Flags = []) { self.flags = flags }
}
let flags: Flags = [.read, .top, .read]
print(flags.contains(.top), flags.contains(.both), flags.contains([]))
print(flags.intersection(.both).rawValue, flags.subtracting(.top).rawValue)
print(flags.union(.write).rawValue)
print(Request().flags.isEmpty, Request(flags: [.write, .read]).flags == Flags.both)
print(Flags() == [])
"""
    expected = "true false true\n1 1\n9223372036854775811\ntrue true\ntrue\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    for bad in (source + "print(flags.contains(.unknown))", source + "print(flags.contains(1))",
                source.replace("rawValue: UInt", "rawValue: String"),
                source.replace("init(rawValue: UInt)", "init(_ rawValue: UInt)")):
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr
    if sys.platform == "darwin":
        r = compiler("--lang=swift", "-e", "import Foundation\n" + source.split("let flags:")[0] +
                     "let data = try! JSONEncoder().encode(Flags.top)\nFileHandle.standardOutput.write(data)")
        assert r.returncode == 0 and r.stdout == "9223372036854775808", (r.stdout, r.stderr)


def check_integer_shifts():
    source = """let max: UInt = UInt.max
let mask: UInt = 1 << 63
print(mask, mask >> 63, max >> 1)
print(1 << 4, 3 * 1 << 2, 1 + 1 << 3)
print(-8 >> 2, -8 >> 64, 1 << 65, 16 << -2, 4 >> -1)
func shift(_ n: Int, _ amount: Int) -> Int { n >> amount }
print(shift(-8, 63), shift(-8, 64), shift(-8, -2))
print(max << UInt.max, -7 >> UInt.max)
"""
    expected = ("9223372036854775808 1 9223372036854775807\n16 12 9\n"
                "-2 -1 0 4 8\n-1 -1 -32\n0 -1\n")
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    for bad in ("true << 1", "3 >> 1.5", "1 << 2 << 3", "1 < < 3"):
        r = compiler("--lang=swift", "-e", "print(" + bad + ")")
        assert r.returncode != 0 and "swift:" in r.stderr, (bad, r.stderr)


def check_escaped_case_names():
    source = """enum Decision: String {
    case `continue`, complete, blocked
}
let d = Decision.continue
print(d.rawValue, Decision.`continue` == d, Decision.complete == d)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "continue true false\n", (r.stdout, r.stderr)
    for bad in ("``", "`3d`", "`a b`", "`continue"):
        r = compiler("--lang=swift", "-e", "enum E { case " + bad + " }")
        assert r.returncode != 0 and "backtick" in r.stderr, r.stderr


def check_numeric_literals():
    source = """enum Policy {
    private static let maximumBytes = 4_096
    static func limit() -> Int { maximumBytes }
}
print(Policy.limit(), 0o600, 0x0a, 0b10_11)
print(0x7fff_ffff_ffff_ffff, 1__2, 1_)
print(1_2.3_4e1_0 == 123400000000.0)
print(0xFF_FF == 65_535)
"""
    expected = "4096 384 10 11\n9223372036854775807 12 1\ntrue\ntrue\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    for bad in ("0x", "0b_1", "0o8", "0b102", "0xGG", "1e_1", "1.2e+_1",
                "9_223_372_036_854_775_808", "0x8000_0000_0000_0000"):
        r = compiler("--lang=swift", "-e", "print(" + bad + ")")
        assert r.returncode != 0 and "swift:" in r.stderr, (bad, r.stderr)


def check_double_arithmetic():
    source = """enum Policy {
    static let minimumShare = 0.3
}
func share(_ n: Int, _ total: Int) -> Double {
    return Double(n) / Double(total)
}
func meets(_ n: Int, _ total: Int) -> Bool {
    return total == 0 || share(n, total) >= Policy.minimumShare
}
print(meets(29, 100))
print(meets(3, 10))
print(meets(31, 100))
print(meets(0, 0))
let ratio = share(1, 4)
print(ratio == 2.5e-1)
print(-ratio * 2 + 1.5 == 1)
print(0.0 == -0.0)
let zero = share(0, 1)
let nan = zero / zero
print(nan == nan)
print(nan != nan)
print(nan < 0.1)
print(nan <= 0.1)
print(nan >= 0.1)
print(nan > 0.1)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == 'false\ntrue\ntrue\ntrue\ntrue\ntrue\ntrue\nfalse\ntrue\nfalse\nfalse\nfalse\nfalse\n', (r.stdout, r.stderr)
    for bad in ["print(1.0 % 2.0)", "let n = 1; print(0.5 < n)", "let x = 1e+"]:
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0, bad


def check_long_strings():
    prefix = "abc" * 40
    source = ('enum Note { static let message = "' + prefix + '" }\n'
              'let offset = 123\nprint("' + prefix + r'\(offset)\(Note.message)")')
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == prefix + "123" + prefix + "\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", 'enum E: String { case value = "' + prefix + '" }')
    assert r.returncode != 0 and "enum raw value exceeds" in r.stderr, r.stderr


def check_long_strings():
    prefix = "雪" * 400
    suffix = "x" * 1000
    full = "a" * 8192
    source = ('let n = 17\nlet prompt = """\n  ' + prefix + '\\(n)\n  ' + suffix +
              '\n  """\nprint(prompt)\nprint("' + full + '")\n')
    expected = prefix + "17\n" + suffix + "\n" + full + "\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, r.stderr
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "long"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    bad = 'print("' + "a" * 4096 + '\\(1)' + "b" * 4097 + '")'
    r = compiler("--lang=swift", "-e", bad)
    assert r.returncode != 0 and "literal chunks exceed" in r.stderr, r.stderr


def check_multiline_strings():
    raw = r'''let path = #"abc\s+"hello"\(literal)"#
print(path)
print(##"a\#n b\##n\##(2 + 3)\##u{21}"##)
let lines = #"""
    #if false
    \#(path)
    #endif
    """#
print(lines)
'''
    r = compiler("--lang=swift", "-e", raw)
    assert r.returncode == 0 and r.stdout == r'''abc\s+"hello"\(literal)
a\#n b
5!
#if false
abc\s+"hello"\(literal)
#endif
''', (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", 'print(##"unterminated"#)')
    assert r.returncode != 0 and "unterminated string" in r.stderr, r.stderr
    source = r'''enum Prompts {
    static let template = """
        A "quoted" line with more than sixty-four bytes of text in the prompt.

          #if DEBUG
        """
}
let n = 3
let message = """
    \(Prompts.template)
    雪 \(n)
    continued\
    here
    """
print(message)
print("""
    """.isEmpty)
'''
    expected = ('A "quoted" line with more than sixty-four bytes of text in the prompt.\n'
                '\n  #if DEBUG\n雪 3\ncontinuedhere\ntrue\n')
    for ending in ("\n", "\r\n"):
        r = compiler("--lang=swift", "-e", source.replace("\n", ending))
        assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    for literal, reason in [
        ('"""oops\n"""', "content must begin"),
        ('"""\n x\n  """', "insufficient indentation"),
        ('"""\nx"""', "closing delimiter"),
        ('"""\nx', "unterminated multiline"),
        ('"""\n' + 'x' * 8193 + '\n"""', "exceeds"),
    ]:
        r = compiler("--lang=swift", "-e", "print(" + literal + ")")
        assert r.returncode != 0 and reason in r.stderr, r.stderr


def check_unicode_strings():
    source = r"""let placeholder = "—"
let message = "é\(placeholder)東京🚀"
print(message)
print(message.count)
print(message.utf8.count)
print(message == "\u{E9}\u{2014}東京\u{1F680}")
print(message.contains("東京"))
print("éA19".contains(/[0-9]+/))
print("éA19".wholeMatch(of: /[0-9]+/) == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "é—東京🚀\n5\n15\ntrue\ntrue\ntrue\ntrue\n", (r.stdout, r.stderr)
    prefix = "a" * 63
    r = compiler("--lang=swift", "-e", f'func add(_ x: String) -> String {{ x + "🚀" }}; print(add("{prefix}"))')
    assert r.returncode == 0 and r.stdout == prefix + "🚀\n", (r.stdout, r.stderr)


def check_enum_encoder():
    if sys.platform != "darwin":
        return
    source = """import Foundation
enum Tree: Encodable {
    case leaf(Double)
    case nodes([Tree])
    case empty
    func encode(to e: Encoder) throws {
        var c = e.singleValueContainer()
        switch self {
        case .empty: try c.encodeNil()
        case .nodes(let items): try c.encode(items)
        case .leaf(let x): try c.encode(x)
        }
    }
}
"""
    r = compiler("--lang=swift", "-e", source + """
let tree = Tree.nodes([.nodes([.leaf(1.5)]), .empty])
let data = try JSONEncoder().encode(tree)
let bad = Tree.nodes([.leaf(0.0 / 0.0)])
let failed = try? JSONEncoder().encode(bad)
if failed == nil { FileHandle.standardOutput.write(data) }
""")
    assert r.returncode == 0 and r.stdout == "[[1.5],null]", (r.stdout, r.stderr)
    for invalid in [source.replace("case .empty: try c.encodeNil()", ""),
                    source.replace("c.encode(x)", "c.encode(items)"),
                    source.replace("case .leaf(let x): try c.encode(x)", "case .empty: try c.encodeNil()")]:
        r = compiler("--lang=swift", "-e", invalid + "print(1)")
        assert r.returncode > 0 and "swift:" in r.stderr, r.stderr


def check_json_collections():
    if sys.platform != "darwin":
        return
    source = r"""import Foundation
struct Row: Encodable {
    let ids: [Int]
    let scores: [Double]
    let fields: [String: String]
}
let row = Row(ids: [1,2,3], scores: [1.25, 2.5], fields: ["a\n":"b\"", "c":"d"])
let empty = Row(ids: [], scores: [], fields: [:])
let rows = [row, empty]
FileHandle.standardOutput.write(try JSONEncoder().encode(rows))
"""
    expected = [{"ids": [1, 2, 3], "scores": [1.25, 2.5], "fields": {"a\n": 'b"', "c": "d"}},
                {"ids": [], "scores": [], "fields": {}}]
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and json.loads(r.stdout) == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "collections"
        r = compiler("-o", exe, "--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert json.loads(subprocess.check_output([exe], timeout=10)) == expected
    r = compiler("--lang=swift", "-e", """import Foundation
let bad = [1.0, 0.0 / 0.0]
let result = try? JSONEncoder().encode(bad)
print(result == nil)
""")
    assert r.returncode == 0 and r.stdout == "true\n", (r.stdout, r.stderr)


def check_json_encoder():
    if sys.platform != "darwin":
        return
    # Repeated worst-case reservations used to exhaust the object arena
    # after two records. Verify that a previous result remains readable.
    repeated = """import Foundation
let encoder = JSONEncoder()
let first = try encoder.encode("keep")
for i in 0..<12 {
    let next = try encoder.encode("abcdefghijklmnopqrstuvwxyz0123456789")
    print(next.count)
}
FileHandle.standardOutput.write(first)
"""
    r = compiler("--lang=swift", "-e", repeated)
    assert r.returncode == 0 and r.stdout.count("38\n") == 12 and '"keep"' in r.stdout, (r.stdout, r.stderr)
    stored = """import Foundation
struct Log { let encoder: JSONEncoder = JSONEncoder() }
struct Entry: Encodable { let value: Int }
let log = Log()
let first = try log.encoder.encode(Entry(value: 42))
let second = try log.encoder.encode(Entry(value: 13))
try FileHandle.standardOutput.write(contentsOf: first)
try FileHandle.standardOutput.write(contentsOf: second)
"""
    expected = '{"value":42}{"value":13}'
    r = compiler("--lang=swift", "-e", stored)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "encoder"
        r = compiler("-o", exe, "--lang=swift", "-e", stored)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == expected
    r = compiler("--lang=swift", "-e", stored.replace("try log.encoder", "log.encoder"))
    assert r.returncode > 0 and "requires try" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", stored + "print(log.encoder.outputFormatting)")
    assert r.returncode > 0 and "unsupported JSONEncoder member" in r.stderr, r.stderr
    keyed = """import Foundation
struct Chat: Encodable {
    let title: String
    let goal: String?
    let fork: Int?
    let ignored: Bool
    enum CodingKeys: String, CodingKey { case name = "label", goal, fork }
    func encode(to encoder: any Encoder) throws {
        var container = encoder.container(keyedBy: CodingKeys.self)
        try container.encode(self.title, forKey: .name)
        try container.encodeIfPresent(goal, forKey: .goal)
        try container.encode(fork, forKey: .fork)
    }
}
let item = Chat(title: "Hello", goal: nil, fork: nil, ignored: true)
let data = try JSONEncoder().encode(item)
for byte in data { print(byte) }
"""
    for source, expected in (
        (keyed, {"label": "Hello", "fork": None}),
        (keyed.replace("any Encoder", "Encoder").replace("goal: nil, fork: nil", 'goal: "test", fork: 7'),
         {"label": "Hello", "goal": "test", "fork": 7}),
    ):
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert json.loads(bytes(map(int, r.stdout.splitlines()))) == expected, r.stdout
    for replacement, message in ((".unknown", "has no case"), (".name", "duplicate encoding key")):
        r = compiler("--lang=swift", "-e", keyed.replace("forKey: .fork", "forKey: " + replacement))
        assert r.returncode != 0 and message in r.stderr, r.stderr
    optional = """import Foundation
struct Row: Encodable {
    let first: String?
    let count: Int?
    let active: Bool?
}
let item = Row(first: nil, count: 0, active: false)
let data = try JSONEncoder().encode(item)
for byte in data { print(byte) }
"""
    for source, expected in (
        (optional, {"count": 0, "active": False}),
        (optional.replace("count: 0, active: false", "count: nil, active: nil"), {}),
        (optional.replace("first: nil", 'first: "hi"'), {"first": "hi", "count": 0, "active": False}),
        (optional.replace("let item = Row(first: nil, count: 0, active: false)", "let item: String? = nil"), None),
    ):
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode == 0, r.stderr
        assert json.loads(bytes(map(int, r.stdout.splitlines()))) == expected, r.stdout
    strings = r"""import Foundation
struct Row: Codable { let title: String; let text: String }
let item = Row(title: "hello", text: "a\n\t\"b\\c\0!")
let data = try JSONEncoder().encode(item)
for byte in data { print(byte) }
"""
    r = compiler("--lang=swift", "-e", strings)
    assert r.returncode == 0, r.stderr
    decoded = json.loads(bytes(map(int, r.stdout.splitlines())))
    assert decoded == {"title": "hello", "text": 'a\n\t"b\\c\0!'}, decoded
    source = """import Foundation
struct Flags: Codable { let active: Bool; let hidden: Bool }
struct Entry: Codable { static let version = 1; let flags: Flags; let delta: Int }
let entry = Entry(flags: Flags(active: true, hidden: false), delta: -42)
let payload: Data = try JSONEncoder().encode(entry)
print(payload.count)
for byte in payload { print(byte) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0, r.stderr
    count, *octets = map(int, r.stdout.splitlines())
    assert len(octets) == count
    assert bytes(octets) == b'{"flags":{"active":true,"hidden":false},"delta":-42}', bytes(octets)
    for invalid, error in [(source.replace("try JSONEncoder", "JSONEncoder"), "requires try"),
                           (source.replace("Entry: Codable", "Entry"), "requires a Codable struct")]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_trimming():
    if sys.platform != "darwin":
        return
    r = compiler("--lang=swift", "-e", r"""import Foundation
func clean(_ s: String) -> String { s.trimmingCharacters(in: .whitespacesAndNewlines) }
print(clean("").count)
print(clean(" \n\t\r").count)
print(clean(" \nNew chat\t "))
print(" \na\n ".trimmingCharacters(in: .whitespaces).count)
print("\n a \r".trimmingCharacters(in: .newlines).count)
var s = "  hello  "
s = s.trimmingCharacters(in: .whitespaces)
print(s)
""")
    assert r.returncode == 0 and r.stdout == "0\n0\nNew chat\n3\n3\nhello\n", (r.stdout, r.stderr)


def check_static_members():
    r = compiler("--lang=swift", "-e", """struct Chat {
    static func title(_ text: String) -> String { text.isEmpty ? fallback() : text }
    static func fallback() -> String { Self.placeholderTitle }
    static let placeholderTitle = "New chat"
    static let derivedTitleLength: Int = 48
    let index: Int
}
enum Defaults { static let derivedTitleLength = -3; case empty }
class Mode { static let enabled: Bool = true }
func fallback() -> String { "global" }
print(Chat.title(""))
print(Chat.derivedTitleLength + Defaults.derivedTitleLength)
print(Mode.enabled)
print(Chat(index: 8).index)
""")
    assert r.returncode == 0 and r.stdout == "New chat\n45\ntrue\n8\n", (r.stdout, r.stderr)
    for invalid in ["struct S { static let n: Bool = 1 }",
                    "struct S { static let n = 1; static let n = 2 }",
                    "enum E { case item; static let item = 1 }"]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0, invalid


def check_explicit_initializers():
    r = compiler("--lang=swift", "-e", """struct Chat {
    var changes = 0
    var names: [String] {
        didSet { changes += 1 }
    }
    let id: Int
    init(number: Int, names: [String]? = nil) {
        self.id = number + 1
        self.names = names ?? ["start"]
    }
}
var a = Chat(number: 3)
let b = Chat(number: 7, names: ["hi"])
print(a.id)
print(a.names)
print(b.names)
print(a.changes)
a.names = []
print(a.changes)
""")
    assert r.returncode == 0 and r.stdout == '4\n["start"]\n["hi"]\n0\n1\n', (r.stdout, r.stderr)


def check_memberwise_defaults():
    if sys.platform != "darwin":
        return
    source = """import Foundation
struct Chat {
    static let placeholder = "New chat"
    let id: UUID
    let title: String
    let agent: Int
    var names: [String]
    var active: Bool
    var parent: UUID?
    init(id: UUID = UUID(), title: String = Chat.placeholder, agent: Int,
         names: [String] = [], active: Bool = false, parent: UUID? = nil) {
        self.id = id
        self.title = title
        self.agent = agent
        self.names = names
        self.active = active
        self.parent = parent
    }
}
let a = Chat(agent: 1)
let b = Chat(title: "Child", agent: 2, parent: a.id)
print(a.id != b.id)
print(a.title)
print(b.title)
print(b.parent == a.id)
print(b.names.count)
print(a.active)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\nNew chat\nChild\ntrue\n0\nfalse\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("Chat(agent: 1)", "Chat()"))
    assert r.returncode != 0 and "missing initializer argument 'agent'" in r.stderr, r.stderr


def check_field_defaults():
    fields = "; ".join(f"var f{i} = {i}" for i in range(64))
    r = compiler("--lang=swift", "-e", f"struct Wide {{ {fields} }}; print(Wide(f63: 77).f63)")
    assert r.returncode == 0 and r.stdout == "77\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", f"struct TooWide {{ {fields}; var extra = 0 }}")
    assert r.returncode != 0 and "too many fields" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", """struct Chat {
    var history = History()
    var name = "New"
    var window: Int? = nil
    var items: [String] = []
    var changes = 0
    var active = true
}
class History { var count = 0 }
let a = Chat()
let b = Chat(name: "Saved", window: 4)
print(a.history !== b.history)
print(a.name)
print(b.name)
print(a.window ?? 0)
print(b.window ?? 0)
print(a.items.count)
print(a.active)
""")
    assert r.returncode == 0 and r.stdout == "true\nNew\nSaved\n0\n4\n0\ntrue\n", (r.stdout, r.stderr)
    for field in ["var n: Int = nil", "var name: String = 4", "var a = []"]:
        r = compiler("--lang=swift", "-e", "struct Bad { " + field + " }")
        assert r.returncode != 0, field


def check_enum_equality():
    source = """enum Decision: Equatable, Sendable {
    case compact, clearChat, cancelRun
}
enum Event: Equatable {
    case idle
    case text(String, Int)
    case code(Int)
}
struct Row: Equatable { let action: Decision; let event: Event }
let a = Row(action: Decision.compact, event: Event.text("a", 3))
let b = Row(action: Decision.compact, event: Event.text("a", 3))
print(a == b)
print(a.action != Decision.clearChat)
print(a.event == Event.code(3))
print(a.event != Event.text("a", 4))
print(Event.code(9) == Event.code(9))
print(Event.idle == Event.idle)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\ntrue\nfalse\ntrue\ntrue\ntrue\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "struct Plain { let n: Int }; enum Bad: Equatable { case wrapped(Plain) }")
    assert r.returncode != 0 and "cannot synthesize Equatable for case" in r.stderr, r.stderr


def check_custom_equality():
    source = """struct Workspace: Equatable {
    let version: Int
    let chats: [String]
    let dirty: Bool
    static func == (lhs: Workspace, rhs: Workspace) -> Bool {
        lhs.version == rhs.version && lhs.chats == rhs.chats
    }
}
let a = Workspace(version: 1, chats: ["a"], dirty: true)
let b = Workspace(version: 1, chats: ["a"], dirty: false)
let c = Workspace(version: 1, chats: ["b"], dirty: true)
print(a == b)
print(a != c)
print([a] == [b])
let x: Workspace? = a
let y: Workspace? = b
print(x == y)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n" * 4, (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("rhs: Workspace", "rhs: Int"))
    assert r.returncode != 0 and "static == requires two operands" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", """struct Trace: Equatable {
    let n: Int
    static func == (lhs: Trace, rhs: Trace) -> Bool {
        print(42)
        return lhs.n == rhs.n
    }
}
let x: Trace? = nil
let y: Trace? = Trace(n: 1)
print(x == x)
print(x == y)
print(y == y)
""")
    assert r.returncode == 0 and r.stdout == "true\nfalse\n42\ntrue\n", (r.stdout, r.stderr)


def check_native_function_batches():
    if platform.machine() not in ("arm64", "aarch64", "x86_64", "AMD64"):
        return
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "many.swift"
        steps = "x = x + 1;" * 40
        path.write_text("".join(
            f"func f{i}(_ a: Int) -> Int {{ var x = a; {steps} return x }}\n"
            for i in range(500)
        ) + "print(f0(f250(f499(1))))\n")
        r = compiler(path)
        assert r.returncode == 0 and r.stdout == "121\n", (r.stdout, r.stderr)
        binary = path.with_suffix("")
        r = compiler("--gc-functions", "-o", binary, path)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([binary], text=True, timeout=10) == "121\n"
        r = compiler("-g", "-c", "-o", path.with_suffix(".o"), path)
        assert r.returncode == 0 and path.with_suffix(".o").stat().st_size, r.stderr


def check_large_type_table():
    source = "".join(
        f"struct T{i} {{ let n: Int }}\nfunc f{i}(_ items: [T{i}]?) -> Int {{ return 7 }}\n"
        for i in range(360)
    )
    r = compiler("--lang=swift", "-e", source + "print(f359(nil))\n")
    assert r.returncode == 0 and r.stdout == "7\n", (r.stdout, r.stderr)


def check_struct_method_limit():
    methods = [f"func m{i}() -> Int {{ self.n + {i} }}" for i in range(33)]
    for count in (32, 33):
        source = "struct Home { let n: Int\n" + "\n".join(methods[:count]) + "}\nprint(Home(n: 11).m31())"
        r = compiler("--lang=swift", "-e", source)
        if count == 32:
            assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)
        else:
            assert r.returncode != 0 and "too many methods in struct" in r.stderr, r.stderr


def check_struct_extensions():
    source = """extension Record {
    static func recovering(_ n: Int) -> Record { Record(id: n) }
    mutating func update(_ n: Int) { self.id = n }
}
struct Record {
    private(set) var id: Int
}
extension Record {
    func matches(_ other: Record) -> Bool { self.id == other.id }
}
var a = Record.recovering(7)
let b = Record.recovering(42)
print(a.matches(b))
a.update(42)
print(a.matches(b))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "false\ntrue\n", (r.stdout, r.stderr)


def check_constrained_extensions():
    source = """extension FileStore where Chat == AgentChat {
    func summary() -> String { self.chat.title }
}
extension FileStore where Chat: PagedChat {
    func size() -> Int { self.chat.count }
}
struct FileStore<Chat> { let chat: Chat }
protocol PagedChat { var count: Int { get } }
struct AgentChat: PagedChat { let title: String; let count: Int }
let a = FileStore(chat: AgentChat(title: "Hello", count: 8))
let b = FileStore(chat: 42)
print(a.summary())
print(a.size())
print(b.chat)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "Hello\n8\n42\n", (r.stdout, r.stderr)
    for method in ("summary", "size"):
        r = compiler("--lang=swift", "-e", source + f"print(b.{method}())")
        assert r.returncode != 0 and "has no member" in r.stderr, r.stderr


def check_method_overloads():
    if sys.platform != "darwin":
        return
    source = """import Foundation
struct Workspace {
    let count: Int
    func remaining(keeping id: UUID? = nil) -> Int { id == nil ? 0 : 1 }
    func remaining(keeping ids: Set<UUID>) -> Int { ids.count }
    func remaining(removing ids: Set<UUID>) -> Int { count - ids.count }
}
let ws = Workspace(count: 5)
let id = UUID()
let ids = Set([id, UUID()])
print(ws.remaining())
print(ws.remaining(keeping: nil))
print(ws.remaining(keeping: id))
print(ws.remaining(keeping: ids))
print(ws.remaining(removing: ids))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "0\n0\n1\n2\n3\n", (r.stdout, r.stderr)
    for invalid, message in (
        (source.replace("removing ids", "keeping ids"), "duplicate method"),
        (source + "print(ws.remaining(keeping: 1))", "no matching overload"),
        (source + "print(ws.remaining(other: ids))", "no matching overload"),
    ):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and message in r.stderr, r.stderr


def check_discardable_result():
    source = """struct Workspace {
    private(set) var selected: Int
    @discardableResult
    public mutating func selectChat(id: Int) -> Bool {
        self.selected = id
        return true
    }
}
var ws = Workspace(selected: 1)
ws.selectChat(id: 3)
print(ws.selected)
print(ws.selectChat(id: 4))
print(ws.selected)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "3\ntrue\n4\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "struct Bad { @discardableResult var id: Int }")
    assert r.returncode != 0 and "requires a function or initializer" in r.stderr, r.stderr


def check_internal_setters():
    source = """public struct AgentResult {
    public internal(set) var autoModelNotice: String? = nil
}
var result = AgentResult()
result.autoModelNotice = "local"
print(result.autoModelNotice ?? "none")
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "local\n", (r.stdout, r.stderr)
    for field in ("let id: Int", "var id: Int { 42 }"):
        r = compiler("--lang=swift", "-e", "struct X { public internal(set) " + field + " }")
        assert r.returncode > 0 and "swift:" in r.stderr, r.stderr


def check_private_setters():
    source = """public struct Workspace {
    public private(set) var selected: Int
    private(set) var names: [String]
    mutating func select(_ id: Int) { self.selected = id }
}
var ws = Workspace(selected: 0, names: ["a"])
ws.select(7)
print(ws.selected)
print(ws.names.count)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n1\n", (r.stdout, r.stderr)
    for statement in ("ws.selected = 9", "ws.names = []"):
        r = compiler("--lang=swift", "-e", source + statement)
        assert r.returncode != 0 and "is private" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", "struct X { private(set) let id: Int }")
    assert r.returncode != 0 and "requires var" in r.stderr, r.stderr


def check_struct_getters():
    source = """struct Chat {
    var messages: [String]
    var historyMessageCount: Int { messages.count }
    var isEmpty: Bool { get { return historyMessageCount == 0 } }
    let title: String
    var displayTitle: String {
        let name = self.title
        return name.isEmpty ? "New chat" : name
    }
}
var chat = Chat(messages: ["hello", "world"], title: "")
print(chat.historyMessageCount)
print(chat.displayTitle)
print(chat.isEmpty)
chat.messages = []
print(chat.isEmpty)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "2\nNew chat\nfalse\ntrue\n", (r.stdout, r.stderr)
    for invalid in (source.replace("var isEmpty", "let isEmpty"),
                    source.replace("print(chat.isEmpty)", "print(chat.isEmpty())"),
                    source + "chat.historyMessageCount = 1"):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_string_identifiers():
    source = r"""struct Key: RawRepresentable, Hashable, CustomStringConvertible {
    let rawValue: String
    init(rawValue: String) { self.rawValue = rawValue }
    var description: String { "key:" + rawValue }
}
let item = Key(rawValue: "abc")
let copy = Key(rawValue: "abc")
let keys = Set([item, copy])
var map: [Key: Int] = [:]
map[copy] = 42
print(item, "\(copy)")
print(item == copy, keys.count, map[item]!)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "key:abc key:abc\ntrue 1 42\n", (r.stdout, r.stderr)
    for bad, reason in (
        ("struct Bad: RawRepresentable { let value: String }", "rawValue"),
        ("struct Bad: RawRepresentable { let rawValue: String; init(_ s: String) { self.rawValue = s } }", "init(rawValue:"),
        ("struct Bad: CustomStringConvertible { var description: Int { 1 } }", "description getter"),
        ("struct A: Equatable { let n: Int }; struct Bad: Hashable { let a: A }", "cannot synthesize Hashable"),
    ):
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and reason in r.stderr, r.stderr


def check_string_literal_initializers():
    source = """enum Defaults { static let label: ID = "later" }
struct ID: ExpressibleByStringLiteral {
    static let first: ID = "hello"
    static let second: Self = "world"
    let raw: String
    init(stringLiteral value: String) { self.raw = "id-" + value }
}
func read(_ value: ID) -> String { value.raw }
let direct: ID = "direct"
print(ID.first.raw, ID.second.raw, ID.first.raw)
print(read("arg"), direct.raw)
print(Defaults.label.raw)
"""
    expected = "id-hello id-world id-hello\nid-arg id-direct\nid-later\n"
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == expected, (r.stdout, r.stderr)
    for bad in (source.replace(": ExpressibleByStringLiteral", ""),
                source.replace("stringLiteral value", "other value"),
                source + 'let text = "plain"; let invalid: ID = text',
                source + r'let invalid: ID = "value \(1)"'):
        r = compiler("--lang=swift", "-e", bad)
        assert r.returncode != 0 and "swift:" in r.stderr, r.stderr


def check_delegating_initializers():
    source = """struct ID {
    let rawValue: String
    init(stringLiteral value: String) { self.init(value) }
    init(_ value: String) { self.init(rawValue: value) }
    init(rawValue: String, prefix: String = "id-") { self.rawValue = prefix + rawValue }
}
print(ID(stringLiteral: "hi").rawValue)
print(ID("bye").rawValue)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "id-hi\nid-bye\n", (r.stdout, r.stderr)
    for body in ("init() { self.init() }",
                 "init() { self.init(1) }; init(_ value: Int) { self.init() }"):
        r = compiler("--lang=swift", "-e", "struct Cycle { " + body + " }")
        assert r.returncode != 0 and "cyclic initializer delegation" in r.stderr, r.stderr


def check_initializer_labels():
    r = compiler("--lang=swift", "-e", """struct Marker: Equatable {
    init() {}
    init(from value: Int) {}
}
func makeMarker() -> Marker {
    print(42)
    return Marker(from: 1)
}
let marker = makeMarker()
print(marker == Marker())
""")
    assert r.returncode == 0 and r.stdout == "42\ntrue\n", (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """struct Entry {
    let count: Int
    init(from names: Set<String>) { self.count = names.count }
    init(from number: Int, extra: Int) { self.count = number + extra }
    init(_ number: Int) { self.count = number }
    init(base: Int = 2, times n: Int) { self.count = base * n }
}
print(Entry(from: ["read", "run", "run"]).count)
print(Entry(from: 4, extra: 5).count)
print(Entry(6).count)
print(Entry(times: 4).count)
""")
    assert r.returncode == 0 and r.stdout == "2\n9\n6\n8\n", (r.stdout, r.stderr)
    for source, error in (
        ("struct A { var n: Int; init(x: Int) { self.n = 1 }; init(x y: Int) { self.n = 1 } }", "duplicate struct initializer labels"),
        ("struct A { var n: Int; init(x: Int) { self.n = 1 }; init(y: Int) { self.n = 1 } }; let a = A(z: 1)", "no matching initializer"),
        ("struct A { var n: Int; init(x: Int = 0) { self.n = 1 }; init(y: Int = 1) { self.n = 1 } }; let a = A()", "ambiguous initializer"),
    ):
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode != 0 and error in r.stderr, (source, r.stderr)


def check_enum_nested_types():
    source = """enum Tools {
    case start
    static func make(_ n: Int) -> View { return View(value: n) }
    static let first = View(value: 41)
    struct View {
        let value: Int
        func next() -> Int { return value + 1 }
    }
    enum Status: String { case ready }
}
enum Other {
    struct View { let text: String }
}
extension Tools {
    static func read(_ view: View) -> Int { return view.next() }
}
let v: Tools.View = Tools.make(12)
print(v.value)
print(Tools.read(Tools.first))
print(Tools.View(value: 3).next())
print(Other.View(text: "other").text)
print(Tools.Status.ready.rawValue)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "12\n42\n4\nother\nready\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "let wrong: View = v")
    assert r.returncode > 0 and "unknown type 'View'" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", "enum E { struct V {} enum V {} }")
    assert r.returncode > 0 and "duplicate type 'E.V'" in r.stderr, r.stderr


def check_nested_structs():
    source = """struct Chat {
    struct Listing {
        struct Tools { let count: Int }
        let tools: Tools
        func size() -> Int { tools.count }
    }
    static func make() -> Listing { Listing(tools: Listing.Tools(count: 7)) }
}
struct Other { struct Listing { let title: String } }
let row: Chat.Listing = Chat.make()
let more = Chat.Listing.Tools(count: 42)
print(row.size())
print(more.count)
print(Other.Listing(title: "saved").title)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "7\n42\nsaved\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source + "let wrong: Listing = row")
    assert r.returncode != 0 and "unknown type 'Listing'" in r.stderr, r.stderr


def check_coding_keys():
    if sys.platform != "darwin":
        return
    source = """import Foundation
struct Row: Codable {
    var ignored = 7
    let name: String
    let age: Int
    enum CodingKeys: String, CodingKey { case name = "user_name", age }
}
struct Other {
    enum CodingKeys: String, CodingKey { case name = "id" }
}
print(Row.CodingKeys.name.stringValue)
print(Other.CodingKeys.name.stringValue)
print(Row.CodingKeys(stringValue: "user_name") == Row.CodingKeys.name)
print(Row.CodingKeys.age.intValue == nil)
let bytes = try JSONEncoder().encode(Row(name: "Pat", age: 30))
for byte in bytes { print(byte) }
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0, r.stderr
    lines = r.stdout.splitlines()
    assert lines[:4] == ["user_name", "id", "true", "true"], lines
    assert json.loads(bytes(map(int, lines[4:]))) == {"user_name": "Pat", "age": 30}
    r = compiler("--lang=swift", "-e", source.replace('user_name", age', 'user_name"'))
    assert r.returncode != 0 and "missing coding key" in r.stderr, r.stderr


def check_string_enums():
    source = """enum Detail: String, Codable, Sendable {
    case automatic = "auto", low, high
}
func describe(_ d: Detail) -> String { d.rawValue }
print(describe(Detail.automatic))
print(describe(Detail.high))
print(Detail(rawValue: "low") == Detail.low)
print(Detail(rawValue: "automatic") == nil)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "auto\nhigh\ntrue\ntrue\n", (r.stdout, r.stderr)
    for invalid in ['enum E: String { case a, b = "a" }', 'enum E: String { case x(Int) }']:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0, invalid
    if sys.platform == "darwin":
        r = compiler("--lang=swift", "-e", "import Foundation\n" + source + """
let data = try JSONEncoder().encode(Detail.automatic)
for byte in data { print(byte) }
""")
        assert r.returncode == 0, r.stderr
        assert bytes(map(int, r.stdout.splitlines()[4:])) == b'"auto"'


def check_zip_predicates():
    r = compiler("--lang=swift", "-e", """struct Message: Equatable { let id: Int; let text: String }
struct Chat {
    var messages: [Message] {
        didSet {
            let common = zip(oldValue, messages).prefix { $0 == $1 }.count
            dirty = common
        }
    }
    var dirty = 0
}
let x = Message(id: 1, text: "hi")
let y = Message(id: 2, text: "yes")
let z = Message(id: 2, text: "no")
var chat = Chat(messages: [x, y])
chat.messages = [x, z]
print(chat.dirty)
chat.messages = [x, z, y]
print(chat.dirty)
chat.messages = [x]
print(chat.dirty)
chat.messages = []
print(chat.dirty)
print(zip([1, 2], [2, 4, 5]).allSatisfy { $0 < $1 })
print(zip([1, 5], [2, 4]).allSatisfy { $0 < $1 })
""")
    assert r.returncode == 0 and r.stdout == "1\n2\n1\n0\ntrue\nfalse\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "print(zip([1], [1]).allSatisfy { $0 + $1 })")
    assert r.returncode != 0 and "requires a Bool" in r.stderr, r.stderr


def check_observers():
    r = compiler("--lang=swift", "-e", """struct Tracker {
    var count: Int {
        didSet {
            changes += 1
            delta = count - oldValue
            if count < 0 { count = 0 }
        }
    }
    var changes: Int
    var delta: Int
    mutating func bump() { count += 1 }
}
var a = Tracker(count: 2, changes: 0, delta: 0)
print(a.changes)
var b = a
b.count = 8
print(b.delta)
b.bump()
print(b.delta)
b.count = -1
print(b.count)
print(b.changes)
print(a.count)
struct Log {
    var entries: [Int] { didSet(previous) { oldCount = previous.count } }
    var oldCount: Int
}
var log = Log(entries: [1,2], oldCount: 0)
log.entries.append(3)
print(log.oldCount)
log.entries = [4]
print(log.oldCount)
""")
    assert r.returncode == 0 and r.stdout == "0\n6\n1\n0\n3\n2\n2\n3\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "struct Bad { let x: Int { didSet { print(x) } } }")
    assert r.returncode != 0 and "didSet requires a var" in r.stderr, r.stderr


def check_structs():
    source = """struct Counter {
    var count: Int
    mutating func add(_ n: Int) { count += n }
    func read() -> Int { count }
    func plus(_ count: Int) -> Int { self.count + count }
}
var c = Counter(count: 2)
c.add(3)
print(c.read())
print(c.plus(8))
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "5\n13\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", source.replace("mutating func", "func"))
    assert r.returncode != 0 and "requires 'mutating'" in r.stderr, r.stderr
    r = compiler("--lang=swift", "-e", """struct Plain { let id: Int }
struct Invalid: Codable { let item: Plain? }""")
    assert r.returncode != 0 and "cannot synthesize Codable" in r.stderr, r.stderr
    source = """struct Pair: Codable, Equatable {
    let a: Int
    let b: Int
    public init(a: Int, b: Int) { self.a = a; self.b = b }
}
print(Pair(a: 2, b: 3) == Pair(a: 2, b: 3))
print(Pair(a: 2, b: 3).b)
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "true\n3\n", (r.stdout, r.stderr)
    computed = source.replace("self.a = a", "self.a = b").replace("self.b = b", "self.b = a + b")
    r = compiler("--lang=swift", "-e", computed)
    assert r.returncode == 0 and r.stdout == "true\n5\n", (r.stdout, r.stderr)
    for invalid in [source.replace("self.a = a", "self.a = missing"),
                    source.replace("self.b = b", "self.a = b"),
                    source.replace("self.b = b", ""),
                    source.replace("a: 2, b: 3", "b: 3, a: 2")]:
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0, invalid
    r = compiler("--lang=swift", "-e", """struct Name: Equatable { let label: String }
struct Record: Equatable, Sendable { let name: Name; let count: Int? }
let a = Record(name: Name(label: "ab"), count: nil)
let b = Record(name: Name(label: "a" + "b"), count: nil)
print(a == b)
print(a != Record(name: b.name, count: 0))
print(a == Record(name: Name(label: "ac"), count: nil))
""")
    assert r.returncode == 0 and r.stdout == "true\ntrue\nfalse\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "class Box {} struct Bad: Equatable { let box: Box }")
    assert r.returncode != 0 and "cannot synthesize Equatable" in r.stderr, r.stderr


def check_effects():
    r = compiler("--lang=swift", "-e", """class Inbox {
    func get(_ n: Int) async throws -> Int {
        if n == 0 { throw CancellationError() }
        return n + 1
    }
}
func answer(_ n: Int) async throws -> Int {
    let v = try await Inbox().get(n)
    return v * 2
}
let a = try? await answer(20)
let b = try? await answer(0)
print(a ?? -1)
print(b ?? -1)
""")
    assert r.returncode == 0 and r.stdout == "42\n-1\n", (r.stdout, r.stderr)
    for call, error in [("await read()", "requires try"), ("try read()", "requires await"),
                        ("func bad() { throw CancellationError() }", "unhandled cancellation")]:
        r = compiler("--lang=swift", "-e", "func read() async throws -> Int { return 1 }\n" + call)
        assert r.returncode != 0 and error in r.stderr, r.stderr


def check_properties():
    getter = "var summary: Int { summary(at: 2) }"
    method = "func summary(at x: Int) -> Int { n + x }"
    for first, second in ((getter, method), (method, getter)):
        source = f"""struct S {{ let n: Int; {first}; {second} }}
let s = S(n: 40)
print(s.summary, s.summary(at: 3))
"""
        r = compiler("--lang=swift", "-e", source)
        assert r.returncode == 0 and r.stdout == "42 43\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", "struct S { var x: Int { 1 }; func x() -> Int { 2 } }")
    assert r.returncode != 0 and "duplicate method" in r.stderr, r.stderr

    r = compiler("--lang=swift", "-e", """enum Session {
    static func label(_ name: String) -> String { name.lowercased() }
}
class Pair { func twice(_ n: Int) -> Int { n * 2 } }
func add(_ x: Int) -> Int { x + 1 }
func ignore() { Session.label("IGNORED") }
ignore()
print(Session.label("CHAT"))
print(add(Pair().twice(20)))
""")
    assert r.returncode == 0 and r.stdout == "chat\n41\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", """func show(_ x: Int?) {
    if let x, x > 0 { print(x + 1) } else { print(0) }
    guard let x else { return }
    print(x * 2)
}
show(5)
show(nil)
""")
    assert r.returncode == 0 and r.stdout == "6\n10\n0\n", (r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e", """func pick(_ value: Int? = nil) -> Int { return value ?? 5 }
class Number {
    let n: Int
    init(_ x: Int? = nil) { self.n = pick(x) }
    func plus(_ x: Int? = nil) -> Int { return n + (x ?? 0) }
}
print(pick())
print(Number().plus(3))
print(Number(2).plus())""")
    assert r.returncode == 0 and r.stdout == "5\n8\n2\n", (r.stdout, r.stderr)

    if sys.platform == "darwin":
        r = compiler("--lang=swift", "-e", """let clock = ContinuousClock()
let first: ContinuousClock.Instant = clock.now
let later = first + .seconds(2)
print(first < later)
print(first + .milliseconds(2000) == later)
print(later - .seconds(2) == first)
print(ContinuousClock.now >= first)
""")
        assert r.returncode == 0 and r.stdout == "true\n" * 4, (r.stdout, r.stderr)

        r = compiler("--lang=swift", "-e", """import Foundation
final class Inbox {
    private let lock = NSLock()
    private var generation: UInt64 = 0
    private var entries: [Int: Int] = [:]
    var revision: UInt64 { lock.withLock { generation } }
    func add(_ n: Int) { lock.withLock { entries[n] = n } }
    func drain() -> Int {
        let pending = lock.withLock {
            generation &+= 1
            let snapshot = Array(entries.values)
            entries.removeAll(keepingCapacity: true)
            return snapshot
        }
        var sum = 0
        for item in pending { sum = sum + item }
        return sum
    }
}
let inbox = Inbox()
inbox.add(2)
inbox.add(3)
print(inbox.drain())
print(inbox.drain())
print(inbox.revision)""")
        assert r.returncode == 0 and r.stdout == "5\n0\n2\n", (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """final class State {
    var count: UInt64 = 0
    var names: [Int: String] = [:]
    func update() {
        count &-= 1
        names[1] = "one"
    }
}
let s = State()
s.update()
print(s.count)
print(s.names[1] ?? "missing")
s.count &+= 1
print(s.count)""")
    assert r.returncode == 0 and r.stdout == "18446744073709551615\none\n0\n", (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """class Meter {
    var count = 3
    var doubled: Int { count * 2 }
    var next: Int { get { return doubled + 1 } }
    func shadow(_ count: Int) -> Int { return count + self.count }
}
let m = Meter()
print(m.next)
m.count = 8
print(m.doubled)
print(m.shadow(1))""")
    assert r.returncode == 0 and r.stdout == "7\n16\n9\n", (r.stdout, r.stderr)


def check_maicore():
    source = """public struct Counter {
    public let value: Int
    private func doubled() -> Int { return self.value * 2 }
    public func answer() -> Int { return self.doubled() }
}
internal func run() -> Int { return Counter(value: 21).answer() }
print(run())
"""
    r = compiler("--lang=swift", "-e", source)
    assert r.returncode == 0 and r.stdout == "42\n", (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """public enum A { public static func f(_ x: Int) -> Int { return x + 1 } }
enum B { case other
    static func f(_ x: Int) -> Int { return A.f(x) * 2 }
}
print(B.f(20))""")
    assert r.returncode == 0 and r.stdout == '42\n', (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """func unwrap(_ x: Int?) -> Int {
    guard let n = x, n > 0 else { return -1 }
    return n
}
print(unwrap(nil))
print(unwrap(0))
print(unwrap(42))""")
    assert r.returncode == 0 and r.stdout == '-1\n-1\n42\n', (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """func parse(_ s: String) -> Int { return Int(s) ?? 99 }
print(parse("+42"))
print(parse("-7"))
print(parse(""))
print(parse("-"))
print(parse(" 3"))
print(parse("2x"))
print(parse("9223372036854775807"))
print(parse("-9223372036854775808"))
print(parse("9223372036854775808"))
print(parse("-9223372036854775809"))""")
    assert r.returncode == 0 and r.stdout == '42\n-7\n99\n99\n99\n99\n9223372036854775807\n-9223372036854775808\n99\n99\n', (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """func choose(_ n: Int) -> Int? {
    let v = n > 0 ? n - 1 : 5 + n
    return n == 0 ? nil : v
}
print(choose(2) ?? 99)
print(choose(-2) ?? 99)
print(choose(0) ?? 99)
print((false ? 1 : nil) ?? 99)""")
    assert r.returncode == 0 and r.stdout == '1\n3\n99\n99\n', (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """print((0..<3).contains(3))
print((0...3).contains(3))
print((-1..<1).contains(-1))
print((0..<0).contains(0))""")
    assert r.returncode == 0 and r.stdout == 'false\ntrue\ntrue\nfalse\n', (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """public final class Box: @unchecked Sendable {
    private var n: Int
    public init(_ n: Int) { self.n = n }
    public func get() -> Int { return self.n }
}
struct Message: Sendable { let value: Int }
print(Box(Message(value: 42).value).get())""")
    assert r.returncode == 0 and r.stdout == '42\n', (r.stdout, r.stderr)

    r = compiler("--lang=swift", "-e", """let n: UInt64 = UInt64.max
print(n)
print(n > 0)
print(n / 2)
print(n % 10)
print(1 < n)""")
    assert r.returncode == 0 and r.stdout == '18446744073709551615\ntrue\n9223372036854775807\n5\ntrue\n', (r.stdout, r.stderr)


def check_conditions():
    source = """#if canImport(FoundationNetworking)
import FoundationNetworking
#elseif canImport(Swift) && (!os(Windows) || os(Windows))
func answer() -> Int {
    #if os(macOS) && canImport(Foundation)
    return 42
    #elseif os(Linux) || os(Windows)
    return 7
    #else
    return 0
    #endif
}
#else
import Missing
#endif
print(answer())
"""
    r = compiler("--lang=swift", "-e", source)
    expected = 42 if sys.platform == "darwin" else 7 if sys.platform in ("linux", "win32") else 0
    assert r.returncode == 0 and r.stdout == f"{expected}\n", (r.stdout, r.stderr)
    versions = """#if swift(>=6) && compiler(>=6.4.2) && swift(<6.4.3)
#if compiler(<6.4.2) || swift(>=6.5)
print(0)
#else
print(1)
#endif
#endif
"""
    r = compiler("--lang=swift", "-e", versions)
    assert r.returncode == 0 and r.stdout == "1\n", (r.stdout, r.stderr)
    for arch, name in (("arm64", "arm64"), ("x64", "x86_64")):
        # Select the requested architecture even when cross-compiling.
        source = f"""#if targetEnvironment(simulator)
import UnexpectedSimulator
#elseif arch({name}) && !(arch(arm64) && arch(x86_64))
print(1)
#else
import WrongTarget
#endif
"""
        r = compiler(f"--arch={arch}", "--emit-only", "--lang=swift", "-e", source)
        assert r.returncode == 0, (arch, r.stderr)
    for invalid in ("#if swift(>6)\n#endif", "#if compiler(<6.)\n#endif",
                    "#if arch()\n#endif", "#if targetEnvironment(\n#endif",
                    "#if false", "#else", "#if true\n#else\n#else\n#endif", "#if os(\n#endif"):
        r = compiler("--lang=swift", "-e", invalid)
        assert r.returncode != 0 and "swift:" in r.stderr, (invalid, r.stderr)


def check_c_calls():
    for decl in ("func f(_ x: String) -> Int", "func f() -> Bool",
                 "func f() -> Int { return 1 }", "func f() -> Int; f(1)"):
        r = compiler("--lang=swift", "-e", "@_extern(c) " + decl)
        assert r.returncode != 0 and "swift:" in r.stderr, (decl, r.stderr)

    with tempfile.TemporaryDirectory() as tmp:
        swift = Path(tmp) / "main.swift"
        bridge = Path(tmp) / "bridge.c"
        exe = Path(tmp) / "app"
        swift.write_text("func answer() -> Int { return add(4294967296, -7) }\n"
                         "@_extern(c) func add(_ x: Int, _ y: Int) -> Int\n"
                         "print(answer())\n")
        bridge.write_text("long long add(long long x, long long y) { return x + y; }\n")
        r = compiler("-o", exe, swift, bridge)
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], timeout=10) == b"4294967289\n"

        if sys.platform == "darwin":
            r = compiler("--lang=swift", "-e", "import Foundation\n"
                         "let n: NSInteger = NSNotFound\nprint(n)\n"
                         'print("a-b".replacingOccurrences(of: "-", with: "+"))')
            assert r.returncode == 0 and r.stdout == "9223372036854775807\na+b\n", r.stderr
            for source in ("print(NSNotFound)", "import FoundationX",
                           "import Foundation\nvar x = 0\nprint(SecRandomCopyBytes(kSecRandomDefault, 1, &x))"):
                r = compiler("--lang=swift", "-e", source)
                assert r.returncode != 0 and "swift:" in r.stderr, (source, r.stderr)

            swift.write_text("""import Foundation
let a = NSLock()
let b: NSLock = a
a.lock()
print(b.try())
a.unlock()
print(b.withLock { 42 })
public final class Gate: @unchecked Sendable {
    let lock = NSLock()
    var value = 7
    func read() -> Int { return self.lock.withLock { self.value } }
}
let left = Gate()
let right = Gate()
left.lock.lock()
print(right.lock.try())
right.lock.unlock()
left.lock.unlock()
print(left.read())
""")
            r = compiler("-o", exe, swift)
            assert r.returncode == 0, r.stderr
            assert subprocess.check_output([exe], timeout=10) == b"false\n42\ntrue\n7\n"
            swift.write_text("""import Foundation
func generate() -> UUID { return UUID() }
let x = generate()
let y = generate()
print(x)
print(x.uuidString)
print(y)
print(x == x)
print(x != y)
""")
            r = compiler(swift)
            assert r.returncode == 0, r.stderr
            x, copy, y, equal, different = r.stdout.splitlines()
            assert x == copy and x != y and equal == different == "true", r.stdout
            for value in (x, y):
                parsed = uuid.UUID(value)
                assert parsed.version == 4 and str(parsed).upper() == value, value
            sample = ROOT / "examples" / "swift"
            dice = sample / "dice.swift"
            r = compiler(dice)
            assert r.returncode == 0 and int(r.stdout) in range(1, 7), r.stderr
            if shutil.which("swiftc"):
                subprocess.run(["swiftc", "-swift-version", "6", dice, "-o", exe], check=True, timeout=90)
                assert int(subprocess.check_output([exe], timeout=10)) in range(1, 7)
            for decl, count in (("let", 1), ("var", 9)):
                r = compiler("--lang=swift", "-e", f"import Security\n{decl} x = 0\n"
                             f"print(SecRandomCopyBytes(kSecRandomDefault, {count}, &x))")
                assert r.returncode != 0 and "SecRandomCopyBytes requires" in r.stderr, r.stderr
            r = compiler("-o", exe, dice, "-framework", "Security")
            assert r.returncode == 0, r.stderr
            assert int(subprocess.check_output([exe], timeout=10)) in range(1, 7)


def run_fast_tier(s2_cases):
    check_swift_files()
    check_enum_arrays()
    check_enum_initializers()
    check_inout_struct()
    check_enum_layout()
    check_enum_capacity()
    check_package_access()
    check_json_any()
    check_recursive_equality()
    check_enum_defaults()
    check_struct_capacity()
    check_function_capacity()
    check_type_capacity()
    check_static_getters()
    check_unsigned_literals()
    check_static_generics()
    check_characters()
    check_tuple_labels()
    check_callback_defaults()
    check_task_handles()
    check_task_locals()
    check_continuations()
    check_protocol_inheritance()
    check_value_arrays()
    check_data_files()
    check_file_handles()
    check_generic_field_forward_references()
    check_nested_actor_entries()
    check_generic_actor_methods()
    check_actor_callbacks()
    check_shared_actor()
    check_explicit_existentials()
    check_nonisolated_class_fields()
    check_actor_enum_results()
    check_value_array_append()
    check_actor_events()
    check_actor_capacity()
    check_actor_registry()
    check_actor_init_defaults()
    check_actor_children()
    check_nested_actor_types()
    check_deferred_reference_collections()
    check_set_mutations()
    check_wide_actor()
    check_optional_actor_caches()
    check_actor_struct_defaults()
    check_actor_optional_strings()
    check_actor_enum_defaults()
    check_actor_optional_models()
    check_late_signal()
    check_actor_inputs()
    check_shared_handle()
    check_late_supervisor()
    check_actor_protocol_input()
    check_approval_default()
    check_supervisor_default()
    check_runtime_labels()
    check_shared_capacity()
    check_actor_noop()
    check_actor_messages()
    check_actor_late_result()
    check_actor_string_defaults()
    check_actor_overloads()
    check_actor_controls()
    check_actor_late_method()
    check_actor_static_members()
    check_many_actor_methods()
    check_inout_callback()
    check_generic_edit()
    check_static_array_map()
    check_nonisolated_static()
    check_struct_subscript()
    check_nested_turns()
    check_authorization_status()
    check_main_actor_class()
    check_notification_bridge()
    check_native_singletons()
    check_forward_class_field()
    check_class_status()
    check_class_enum()
    check_observable_model()
    check_uint32_checked()
    check_power()
    check_class_alias()
    check_main_callback()
    check_isolated_shared()
    check_identifiable()
    check_refined_id()
    check_factory_results()
    check_json_scalars()
    check_implicit_generic()
    check_generic_static_getter()
    check_generic_init()
    check_context_static_default()
    check_throwing_store()
    check_grouped_callback()
    check_generic_defaults()
    check_template_arrays()
    check_template_overloads()
    check_template_static_func()
    check_many_store_methods()
    check_async_provider()
    check_forward_protocol()
    check_nested_class()
    check_recursive_access()
    check_rethrow_factory()
    check_range_window()
    check_protocol_getters()
    check_localized_error()
    check_value_self()
    check_string_join()
    check_wide_string()
    check_enum_all_cases()
    check_actor_extension()
    check_class_release()
    check_class_deinit()
    check_class_field_release()
    check_class_equality()
    check_negative_defaults()
    check_self_field_default()
    check_class_array_defaults()
    check_data_append()
    check_minimum_maximum()
    check_qualified_error()
    check_static_alias()
    check_class_nested_record()
    check_uuid_field()
    check_class_overload()
    check_class_inout()
    check_actor_string_fields()
    check_record_field_calls()
    check_string_index()
    check_default_predicate()
    check_class_implicit_release()
    check_class_enum_release()
    check_managed_escape()
    check_scalar_slice()
    check_byte_integer()
    check_data_bytes()
    check_implicit_struct_init()
    check_mutating_getter()
    check_scalar_value()
    check_scalar_whitespace()
    check_async_stream()
    check_class_capacity()
    check_protocol_capacity()
    check_response()
    check_ports()
    check_value_nested_class()
    check_stdlib_constraints()
    check_metatype()
    check_generic_optional()
    check_integer_double_defaults()
    check_enum_set()
    check_late_static_field()
    check_multi_callback()
    check_distant_dates()
    check_dynamic_member()
    check_actor_delegation()
    check_explicit_cases()
    check_mixed_actor()
    check_qualified_default()
    check_value_self()
    check_process_test()
    check_pipe_test()
    check_request_test()
    check_chain_test()
    check_url_protocol()
    check_optional_field()
    check_keyed_signature()
    check_async_default()
    check_class_children()
    check_class_actor()
    check_scoped_alias()
    check_case_names()
    check_enum_methods()
    check_filesetter()
    check_implicit_generic()
    check_effects_generic()
    check_static_enum()
    check_protocol_arity()
    check_static_math()
    check_dict_arrays()
    check_locale_test()
    check_nested_keys()
    check_static_concat()
    check_isolated_protocol()
    check_isolated_requirement()
    check_refined_generic()
    check_c_callback_import()
    check_c_enum_import()
    check_queue_test()
    check_opaque_test()
    check_timer_test()
    check_stored_closure()
    check_large_indirect_record()
    check_wide_receiver()
    check_generic_nil()
    check_generic_array_result()
    check_protocol_array()
    check_float()
    check_string_ext()
    check_uuid_ext()
    check_struct_ext()
    check_swift_result()
    check_protocol_static()
    check_guard_continue()
    check_array_map()
    check_protocol_helper()
    check_protocol_trailing()
    check_coding_info()
    check_value_inout()
    check_keypath()
    check_protocol_getter()
    check_session_shared()
    check_builtin_extension()
    check_class_conformance()
    check_int32()
    check_session_task()
    check_closure_loop()
    check_continuation_array()
    check_actor_optional_url()
    check_isolated_class()
    check_actor_sendable_class()
    check_optional_protocol()
    check_marker()
    check_decodable()
    check_mutating_async()
    check_async_sequence()
    check_ns_subclass()
    check_protocol_ownership()
    check_session_delegate()
    check_inherited_id()
    check_date_defaults()
    check_wide_pair()
    check_custom_decoder()
    check_collection_defaults()
    check_process_environment()
    check_failable_init()
    check_enum_collection()
    check_uuid_default()
    check_context_init()
    check_member_default()
    check_method_init_default()
    check_shared_default()
    check_getter_callback()
    check_method_inout()
    check_outer_default()
    check_numeric_default()
    check_named_default()
    check_overload_init()
    check_int_set()
    check_dict_callback()
    check_enum_payload()
    check_string_tuple()
    check_data_default()
    check_foundation_regex()
    check_outer_alias()
    check_stored_data()
    check_file_manager()
    check_context_static()
    check_qualified_array_default()
    check_closure_default()
    check_custom_hash()
    check_substring_drop()
    check_enum_literal()
    check_constrained()
    check_template_inout()
    check_opt_ext()
    check_array_ext()
    check_array_protocol_extension()
    check_inout_param()
    check_element_write()
    check_predicate()
    check_array_overload()
    check_fold()
    check_home()
    check_variadic()
    check_enum_arg()
    check_named_callback()
    check_extrema()
    check_isolated_param()
    check_value_slice()
    check_calendar_day()
    check_calendar_math()
    check_calendar_week()
    check_date_format()
    check_calendar_locale()
    check_iso_style()
    check_custom_date()
    check_signed64()
    check_duration_units()
    check_clock_deadline()
    check_static_string_default()
    check_actor_sendable()
    check_uint32_ranges()
    check_session_defaults()
    check_member_default()
    check_span_array()
    check_index_writeback()
    check_string_writeback()
    check_form_index()
    check_optional_accumulation()
    check_http_status()
    check_http_headers()
    check_set_writeback()
    check_int_bound_defaults()
    check_url_error()
    check_actor_data_reply()
    check_actor_fp_reply()
    check_actor_dict_reply()
    check_enum_arg_literal()
    check_actor_array_reply()
    check_wide_actor_reply()
    check_actor_writeback()
    check_actor_protocol_args()
    check_actor_value_results()
    check_actor_handle_reply()
    check_generic_actor_effects()
    check_actor_window()
    check_actor_async_handles()
    check_optional_enum_default()
    check_generic_actor_writeback()
    check_generic_dictionary()
    check_actor_postings()
    check_throwing_class()
    check_throwing_cleanup()
    check_session_disposition()
    check_session_callback_types()
    check_wide_class_init()
    check_guarded_encoder()
    check_custom_decoder_keys()
    check_json_fixed_integers()
    check_json_data()
    check_json_file_url()
    check_json_conditional_bool()
    check_json_single_field()
    check_json_optional_method()
    check_json_getter()
    check_raw_failable()
    check_json_float_array()
    check_json_constant_key()
    check_json_enum_payload()
    check_json_enum_witness()
    check_enum_failable()
    check_deadline_wait()
    check_unique_reference()
    check_json_keyed_decode()
    check_json_decoded_sets()
    check_json_unkeyed()
    check_json_uuid()
    check_initializer_reads()
    check_json_nested_custom()
    check_json_enum_decode()
    check_json_decoded_numbers()
    check_managed_arrays()
    check_json_managed_array()
    check_initializer_branches()
    check_context_call_init()
    check_initializer_append()
    check_local_observer_copy()
    check_json_object()
    check_json_sets()
    check_recursive_json_struct()
    check_enum_comparison_context()
    check_json_writing()
    check_array_windows()
    check_optional_transform()
    check_contains_where()
    check_collection_clear()
    check_field_initializer()
    check_optional_assignment()
    check_whitespace_split()
    check_ternary_array_context()
    check_managed_transform()
    check_typed_first()
    check_stable_sorted()
    check_computed_keypath()
    check_projected_mutations()
    check_typed_remove()
    check_element_mutation()
    check_transform_block()
    check_dictionary_transform()
    check_dictionary_loop()
    check_if_expression()
    check_try_expression()
    check_file_paths()
    check_directory_flag()
    check_alias_constructor()
    check_alias_init()
    check_local_mutation()
    check_optional_memberwise()
    check_lock_guard()
    check_truncate_int()
    check_enumerated()
    check_sort_closure()
    check_values_predicate()
    check_array_indices()
    check_deferred_let()
    check_compact_keypath()
    check_remove_ends()
    check_exact_integer()
    check_compact_guard()
    check_switch_expression()
    check_substring_binary()
    check_rebase_slice()
    check_reverse_search()
    check_reversed_range()
    check_range_search()
    check_enumerated_map()
    check_array_snapshot()
    check_all_satisfy()
    check_mutable_case()
    check_nested_returns()
    check_discard_result()
    check_optional_subscript()
    check_transform_if()
    check_separator_split()
    check_dictionary_pairs()
    check_local_function()
    check_last_where()
    check_typed_insert()
    check_contextual_cases()
    check_overload_context()
    check_reduce_names()
    check_case_bindings()
    check_escaping_initializer()
    check_protocol_array_map()
    check_actor_async_function()
    check_actor_parameter()
    check_string_switch()
    check_caught_error()
    check_getter_switch()
    check_static_self_call()
    check_remove_where()
    check_lazy_first()
    check_string_walk()
    check_foundation_range()
    check_string_partial()
    check_interpolate_slice()
    check_array_flatmap()
    check_range_filter()
    check_trim_charset()
    check_ternary_optional()
    check_natural_sort()
    check_nested_constant()
    check_optional_field_init()
    check_named_transform()
    check_enum_factory()
    check_split_predicate()
    check_repeat_string()
    check_string_components()
    check_enumerated_tuple()
    check_prefix_predicate()
    check_join_slice()
    check_deferred_var()
    check_compact_returns()
    check_group_counts()
    check_init_subscript()
    check_lazy_fallback()
    check_contextual_array_chain()
    check_slice_transform()
    check_utf8_prefix()
    check_reverse_array()
    check_capitalized()
    check_optional_initializer()
    check_drop_predicate()
    check_flatmap_set()
    check_path_components()
    check_reversed_result()
    check_string_file()
    check_tuple_transform()
    check_resolve_file()
    check_init_mutation()
    check_charset_binding()
    check_contains_character()
    check_dict_sort()
    check_components_charset()
    check_modification_date()
    check_remove_file()
    check_loop_delegate()
    check_localized_compare()
    check_append_contents()
    check_accent_range()
    check_localized_date()
    check_inline_by()
    check_nested_json()
    check_int_exact()
    check_double_string()
    check_parse_double()
    check_optional_string_case()
    check_dict_map_values()
    check_encoder_format()
    check_data_text()
    check_overload_literal()
    check_element_case()
    check_enum_init_switch()
    check_decoder_context()
    check_substring_eq()
    check_character_predicate()
    check_int32_parse()
    check_substring_prefix()
    check_iterate_string()
    check_early_init()
    check_map_string_init()
    check_regex_presence()
    check_optional_enum_context()
    check_init_method()
    check_default_append()
    check_bound_map()
    check_compare_wide()
    check_tuple_shorthand()
    check_dict_first()
    check_set_disjoint()
    check_set_transforms()
    check_set_algebra()
    check_named_closure()
    check_actor_wide_arguments()
    check_typed_catches()
    check_actor_case()
    check_trailing_callback()
    check_character_indices()
    check_slice_contains()
    check_task_throw()
    check_task_join_handler()
    check_pass_error()
    check_init_branches()
    check_whole_init()
    check_int_radix()
    check_bitwise_int()
    check_remove_character()
    check_string_map()
    check_contextual_concat()
    check_character_where()
    check_utf8_fold()
    check_word_bytes()
    check_uuid_tuple()
    check_collection_keys()
    check_contextual_uuid()
    check_empty_constructor()
    check_lazy_filter_path()
    check_set_contains_function()
    check_reversed_enumerated()
    check_utf8_suffix()
    check_init_array_field()
    check_control_scalar()
    check_defer_exit()
    check_range_windows()
    check_string_insert()
    check_tuple_empty()
    check_string_last()
    check_unicode_name()
    check_static_transform()
    check_callback_transform()
    check_lazy_reverse_prefix()
    check_substring_cursor()
    check_catch_where()
    check_cocoa_error()
    check_file_cocoa()
    check_predicate_keypaths()
    check_split_trailing()
    check_dict_default_read()
    check_dict_compact()
    check_range_bounds()
    check_nested_field_append()
    check_contextual_case()
    check_optional_dict_write()
    check_dict_assignment_payload()
    check_dictionary_contains()
    check_enum_transform()
    check_set_first()
    check_int_overflow()
    check_remove_window()
    check_dictionary_increment()
    check_set_sorted()
    check_set_window()
    check_optional_element_store()
    check_last_condition()
    check_ternary_empty()
    check_ternary_binding()
    check_conditional_concat()
    check_task_sleep()
    check_repeat_while()
    check_optional_any_cast()
    check_deferred_optional_owner()
    check_foundation_rounding()
    check_keyed_corruption()
    check_utf8_predicate()
    check_write_subscript()
    check_shared_owner()
    check_static_callback()
    check_class_callback()
    check_power_calls()
    check_return_callback()
    check_nested_dictionary_write()
    check_extended_lifetime()
    check_local_record()
    check_path_extension()
    check_actor_clock()
    check_actor_struct_args()
    check_actor_getters()
    check_actor_defaults()
    check_actor_deinit()
    check_throwing_actor_init()
    check_actor_urls()
    check_dates()
    check_url_collections()
    check_file_urls()
    check_uuid_sets()
    check_string_sets()
    check_integer_wrapper()
    check_module_aliases()
    check_function_references()
    check_class_signatures()
    check_dictionary_layout()
    check_dictionary_equality()
    check_dictionaries()
    check_unicode_strings()
    check_static_overloads()
    check_static_names()
    check_static_strings()
    check_static_arrays()
    check_static_constructors()
    check_option_sets()
    check_integer_shifts()
    check_escaped_case_names()
    check_numeric_literals()
    check_double_arithmetic()
    check_long_strings()
    check_long_strings()
    check_multiline_strings()
    check_json_encoder()
    check_json_collections()
    check_enum_encoder()
    check_trimming()
    check_static_members()
    check_explicit_initializers()
    check_memberwise_defaults()
    check_field_defaults()
    check_enum_equality()
    check_custom_equality()
    check_native_function_batches()
    check_large_type_table()
    check_struct_method_limit()
    check_struct_extensions()
    check_enum_extensions()
    check_enum_getters()
    check_constrained_extensions()
    check_method_overloads()
    check_discardable_result()
    check_internal_setters()
    check_private_setters()
    check_struct_getters()
    check_string_identifiers()
    check_string_literal_initializers()
    check_delegating_initializers()
    check_initializer_labels()
    check_enum_nested_types()
    check_nested_structs()
    check_coding_keys()
    check_string_enums()
    check_zip_predicates()
    check_observers()
    check_structs()
    check_effects()
    check_properties()
    check_maicore()
    check_main_attribute()
    check_conditions()
    check_c_calls()
    generics_ops_source = fixture_path("generics_ops").read_text()
    strings_replace_source = fixture_path("strings_replace").read_text()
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

    # Concatenation grows beyond the fixed buffer.
    forty = "a" * 40
    r = compiler("--lang=swift", "-e",
                 f'let a = "{forty}"\nlet b = "{forty}"\nlet c = a + b\n'
                 f'print(c.count)\nprint(c.hasPrefix(a))')
    assert r.returncode == 0 and r.stdout == "80\ntrue\n", (r.returncode, r.stdout, r.stderr)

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
        ("class C { var x: Int = true; init() {} }; print(1)",
         "class field initializer type mismatch"),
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
        ("actor A { var x: Int = true; init() {} }; print(1)",
         "actor field initializer type mismatch"),
        ("actor A { var x = 1; var y: Int }; print(1)",
         "requires an explicit init"),
        ("actor A { var x: Int }; print(1)",
         "requires an explicit init"),
        ("final class Ref { var x = 1 }; actor A { func f(_ x: Ref) -> Int { return 1 } }; print(1)",
         "actor 'A' method parameters must be Int"),
        ("final class Ref { var x = 1 }; struct Entry { let ref: Ref }; "
         "actor A { func f() -> [Entry] { return [] } }; print(1)",
         "actor 'A' method return type must be Int"),
        ('final class Ref { var x = 1 }; enum E { case s(Ref) }; actor A { func f() -> E { return .s(Ref()) } }; print(1)',
         "actor 'A' method return type must be Int"),
        ("actor A { var x: Int; init() { self.x = 1 } }; let a = A(); print(a.x)",
         "field 'x' is isolated"),
        ("actor A { func f() -> Int { return 1 } }; "
         "func g(_ a: A) -> Int { return a.f() }; print(1)",
         "actor calls in functions require await"),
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
        ("actor A { func x() -> Int { let values = [1, 2]; return values[0] } }; let a = A()",
         "arrays in actor methods are not in the S6a subset"),
        ("actor A { init() {}; func f(_ a: [Int]) -> Int { return 1 } }; print(1)",
         "actor 'A' method parameters must be Int"),
        ("actor A { var a: [Int]; init() {} }; print(1)",
         "array fields are not in the S6a subset"),
        ("struct S { var a: [Int] }; func mk() -> S { return S(a: [1]) }; "
         "mk().a.append(3); print(1)",
         "array method 'append' requires an array variable"),
        ("struct S { var a: [Int]; func f() { self.a.append(1) } }; print(1)",
         "mutating self in struct/enum methods requires 'mutating'"),
        ("let a = []; print(1)", "cannot infer"),
        ("var a: [Bool] = [true, 2]; print(1)", "array elements have different types"),
        ("struct S { var a: [Int] }; var s = S(a: [1]); "
         "func f(_ a: inout [Int]) {}; f(&s.a); print(1)",
         "only whole variables can be passed inout"),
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
         "extension P { mutating func f() -> Int { return 1 } }\nprint(1)",
         "mutating protocol extension methods are not in the S4d subset"),
        ("extension Q { func f() -> Int { return 1 } }\nprint(1)",
         "unknown protocol 'Q' in extension"),
        ("struct S {}; extension S { var stored: Int }; print(1)",
         "stored properties are not allowed in struct extensions"),
        ("struct S { mutating func f(_ a: inout [Int]) { } }; print(1)",
         "'inout' parameters are only supported on free functions"),
        ("protocol P { func f(_ a: inout [Int]) }; print(1)",
         "'inout' parameters are only supported on free functions"),
        ("protocol Unsafe {}; actor Runner { func call(_ p: any Unsafe) -> Int { 1 } }",
         "actor method protocol must inherit Sendable"),
        ("actor A { init() {}; func f(_ a: inout [Int]) { } }; print(1)",
         "actor 'A' method parameters must be Int"),
        ("actor A { func f(_ n: inout Int) -> Int { return n } }; let a = A(); "
         "var n = 0; async let x = a.f(&n); print(await x)",
         "async let cannot borrow inout arguments"),
        ("actor A { func f(_ n: inout Int) -> Int { return n } }; let a = A(); "
         "let n = 0; print(await a.f(&n))", "inout Int requires a mutable variable"),
        ("func f(_ n: inout Int) { }; let n = 1; f(&n)",
         "inout Int requires a mutable variable"),
        ("func f(_ a: inout [Int]) { a[0] = 4 }; let a = [1]; f(&a)",
         "inout array requires a mutable variable"),
        ("func f(_ a: inout [Int]) { }; var n = 1; f(&n)",
         "requires an array variable"),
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
        ("actor A { func f() -> String { return \"x\" } }; let a = A(); async let r = a.f()",
         "async let requires a nonthrowing Int actor result"),
        ("print(\"\\(true)\")",
         "string interpolation supports Int and String only"),
        ("let a = [1]; print(\"\\(a)\")",
         "string interpolation supports Int and String only"),
        ("print(String())", "String(...) expects 1 argument, got 0"),
        ("print(String(1, 2))", "String(...) expects 1 argument, got 2"),
        ("print(String(true))", "type mismatch"),
        ("print(\"\\u{d800}\")", "invalid Unicode scalar"),
        ("print(\"\\u{110000}\")", "invalid Unicode scalar"),
        ("print(\"\\u{}\")", "empty Unicode escape"),
        ("let s = \"\\q\"; print(1)", "unknown escape"),
        ("let s = \"abc\nprint(1)", "unterminated string literal"),
        ("let s = \"" + "a" * 8193 + "\"; print(1)",
         "string literal exceeds the 8192-byte limit"),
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
        ("let s = \"a\"; print(s[0])", "String subscript requires String.Index"),
        ("let s = \"a\"; switch s { case \"a\": print(1) }",
         "non-exhaustive String switch"),
        ("var s = \"a\"; s -= \"b\"; print(1)",
         "operator '-=' is not supported for String in the S7e subset"),
        ("var s = \"a\"; s += 1; print(1)", "type mismatch"),
        ("let s = \"a\"; print(s.contains())",
         "'contains' expects 1 argument, got 0"),
        ("let s = \"a\"; print(s.contains(\"a\", \"b\"))",
         "'contains' expects 1 argument, got 2"),
        ("let s = \"a\"; print(s.contains(1))", "type mismatch"),
        ('print("abc".contains(/abc))', "unterminated regex literal"),
        ('print("abc".contains(/[z-a]/))', "invalid character range"),
        ('let bad = /[a-z/', "unclosed character class"),
        ('print("abc".contains(/(?=ab)/))', "invalid or unsupported regex"),
        ('print("abc".firstMatch(of: /abc/))', "requires a comparison with nil"),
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
        ("var a = [1]; a.append(true)", "type mismatch"),
        ("var a = [1]; a.removeLast(1, 2)", "expects no arguments"),
        ("func f(_ a: inout [Int]) { }; var a = [1, 2]; f(&a[0])",
         "only whole variables can be passed inout"),
        ("func f(_ a: inout [Int], _ b: inout [Int]) { }; "
         "var a = [1, 2]; f(&a, &a)",
         "overlapping inout access to 'a'"),
        ("func f(_ a: inout [Int]) { }; f(&[1, 2])",
         "'&' requires a variable name"),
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
         "cannot infer generic type parameter 'T' for 'f'"),
        ("class C { init<T>(_ x: Int) {} }\nprint(1)",
         "cannot infer generic type parameter 'T' for 'init'"),
        ("protocol P { func f() -> Int }; struct N {}; "
         "class C { var n: Int; init<T: P>(_ x: T) { self.n = 1 } }; "
         "let c = C(N()); print(1)",
         "type does not conform to protocol 'P' required by generic parameter 'T' of 'init'"),
        ("class Pair<T> { var a: T; var b: T; "
         "init<U>(_ x: T, _ y: U) where U == T { self.a = x; self.b = y } }; "
         "let p = Pair(1, \"x\"); print(1)",
         "same-type requirement makes generic parameters equivalent"),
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
        ("final class Ref { var x = 1 }; actor A { func f<T>(_ x: T) -> T { return x } }\n"
         "let a = A(); let value = await a.f(Ref())",
         "actor 'A' method return type must be Int"),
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
        ("func f<T>(_ a: T?) -> Int { return 0 }\nprint(f(nil))",
         "cannot infer generic type parameter"),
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
         "print(1)",
         "same-type requirement makes generic parameter non-generic"),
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
    def expected_text(want):
        return want if isinstance(want, str) else f"{want}\n"

    if shutil.which("swiftc"):
        with tempfile.TemporaryDirectory() as s2tmp:
            for name, (source, want) in s2_cases.items():
                path = Path(s2tmp) / f"{name}.swift"
                path.write_text(source)
                oracle = subprocess.run(["swiftc", "-swift-version", "6", "-O", str(path), "-o",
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

    # A standalone executable must carry the initialized DFA tables too.
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "strings_regex"
        r = compiler("--exe", "-o", exe, fixture_path("strings_regex"))
        assert r.returncode == 0, r.stderr
        assert subprocess.check_output([exe], text=True, timeout=10) == s2_cases["strings_regex"][1]

    # S8a: unconstrained type parameters are checked per instantiation, so
    # requiring no Swift constraints makes `+` usable for Int and String
    # instances (swiftc would require a constraint on T). This is a native
    # and RTL test, not part of the swiftc oracle cases above.
    r = compiler("--lang=swift", "-e", generics_ops_source)
    assert r.returncode == 0 and r.stdout == \
        "abc\n16\n7\n42\nabab\n12\nxxxx\n", (r.returncode, r.stdout, r.stderr)
    r = compiler("--lang=swift", "-e",
                 "func twice<T>(_ x: T) -> T { return x + x }\nprint(twice(true))")
    assert r.returncode != 0 and "requires an Int value" in r.stderr, r.stderr

    # S7e: Foundation-style replacingOccurrences is implemented by the subset
    # but is not part of the Swift standard library, so it is verified natively
    # and on RTL rather than in the swiftc-oracle cases above.
    r = compiler("--lang=swift", "-e", strings_replace_source)
    assert r.returncode == 0 and r.stdout == \
        ("a+b+c\nba\nabc\nabc\nabc\nlonglong\nheLLLLo worLLd\n64\n"
         "ABXYEF\nalongc\n"), (r.returncode, r.stdout, r.stderr)



def run_rtl_tier(s2_cases, generics_ops_source, strings_replace_source,
                  jobs, cache, include_synth):
    if shutil.which("verilator"):
        with tempfile.TemporaryDirectory() as tmp:
            pool = JobPool(jobs)

            def run_rtl(name, source, want, recursive=False, forbid=None):
                def job(key, tag):
                    stem = f"{name}_{tag}"
                    out = Path(tmp) / f"{stem}.v"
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
                    obj = Path(tmp) / f"obj_{stem}"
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
                cached_job(pool, cache, "rtl", f"rtl:{name}",
                           (name, source, want, recursive, forbid), job)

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
                def job(key, tag):
                    stem = f"{name}_{tag}"
                    out = Path(tmp) / f"{stem}.v"
                    r = compiler("--verilog", "--tb", "--lang=swift", "-e", source,
                                 "-o", str(out))
                    assert r.returncode == 0, r.stderr
                    obj = Path(tmp) / f"obj_{stem}"
                    b = subprocess.run(["verilator", "--binary", "--Wno-lint",
                                        "--top-module", "tb_main", "--Mdir", str(obj),
                                        "-o", "sim", str(out)], capture_output=True,
                                       text=True, timeout=600)
                    assert b.returncode == 0, b.stderr
                    sim = subprocess.run([str(obj / "sim")], capture_output=True,
                                         text=True, timeout=120)
                    for frag in (want if isinstance(want, (list, tuple)) else [want]):
                        assert frag in sim.stdout, sim.stdout
                cached_job(pool, cache, "rtltext", f"rtl_text:{name}",
                           (name, source, want), job)

            def run_actor_rtl(name, source, want, channels):
                def job(key, tag):
                    stem = f"{name}_{tag}"
                    out = Path(tmp) / f"{stem}.v"
                    r = compiler("--verilog", "--tb", "--lang=swift", "-e", source,
                                 "-o", str(out))
                    assert r.returncode == 0, r.stderr
                    rtl = out.read_text()
                    assert "module main (" in rtl and "module __actor_dispatch (" in rtl
                    assert "module cf_top (" in rtl
                    assert rtl.count("module cf_fifo_") == channels, rtl[:400]
                    for wrapper in ("init", "send", "recv", "ready"):
                        assert f"module cfrt_actor_{wrapper} (" not in rtl
                    obj = Path(tmp) / f"obj_{stem}"
                    b = subprocess.run(["verilator", "--binary", "--Wno-lint",
                                        "--Wno-MULTITOP", "--top-module", "tb_cf_top",
                                        "--Mdir", str(obj), "-o", "sim", str(out)],
                                       capture_output=True, text=True, timeout=600)
                    assert b.returncode == 0, b.stderr
                    sim = subprocess.run([str(obj / "sim")], capture_output=True,
                                         text=True, timeout=120)
                    assert f"PRINTF={want}" in sim.stdout, sim.stdout
                    if include_synth and shutil.which("yosys"):
                        design = Path(tmp) / f"{stem}_design.v"
                        d = compiler("--verilog", "--lang=swift", "-e", source,
                                     "-o", str(design))
                        assert d.returncode == 0, d.stderr
                        js = Path(tmp) / f"{stem}.json"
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
                cached_job(pool, cache, "actor_rtl", f"actor_rtl:{name}",
                           (name, source, want, channels, include_synth), job)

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
    init(_ x: T, _ y: T) {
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
            if include_synth and shutil.which("yosys"):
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
                    def synth_job(key, tag, name=name, source=source):
                        stem = f"{name}_{tag}"
                        design = Path(tmp) / f"{stem}_design.v"
                        d = compiler("--verilog", "--lang=swift", "-e", source,
                                     "-o", str(design))
                        assert d.returncode == 0, d.stderr
                        js = Path(tmp) / f"{stem}.json"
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
                    cached_job(pool, cache, "yosys", f"yosys:{name}",
                               (name, source), synth_job)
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
            pool.wait()


def run_synth_tier(s2_cases, generics_ops_source, strings_replace_source,
                   jobs, cache):
    if not shutil.which("yosys"):
        return
    with tempfile.TemporaryDirectory() as tmp:
        pool = JobPool(jobs)
        cases = []
        for name in ("inout_arrays_rtl", "inout_replace_rtl",
                     "array_methods_rtl", "strings_rtl"):
            if name in s2_cases:
                cases.append((name, s2_cases[name][0]))
        cases.append(("generics_ops", generics_ops_source))
        cases.append(("strings_replace", strings_replace_source))
        for name, source in cases:
            def synth_job(key, tag, name=name, source=source):
                stem = f"{name}_{tag}"
                design = Path(tmp) / f"{stem}_design.v"
                d = compiler("--verilog", "--lang=swift", "-e", source,
                             "-o", str(design))
                assert d.returncode == 0, d.stderr
                js = Path(tmp) / f"{stem}.json"
                syn = subprocess.run(
                    ["yosys", "-q", "-p",
                     f'read_verilog {design}; setattr -set fsm_encoding "none" w:*; '
                     f"synth_ice40 -top main -json {js}"],
                    capture_output=True, text=True, timeout=600)
                assert syn.returncode == 0, (name, syn.stderr[-1200:])
            cached_job(pool, cache, "yosys", f"yosys:{name}",
                       (name, source), synth_job)
        pool.wait()


def main():
    if not CFABRIC.exists():
        sys.exit("missing cfabric; run make first")
    ap = argparse.ArgumentParser(description="tiered Swift frontend tests")
    ap.add_argument("--tier", choices=("fast", "rtl", "synth", "all"),
                    default=os.environ.get("SWIFT_TEST_TIER", "all"))
    ap.add_argument("--jobs", type=int,
                    default=int(os.environ.get("SWIFT_TEST_JOBS", "4")))
    ap.add_argument("--refresh-cache", action="store_true")
    args = ap.parse_args()
    cache = TestCache(refresh=args.refresh_cache)
    s2_cases = load_s2_cases()
    generics_ops_source = fixture_path("generics_ops").read_text()
    strings_replace_source = fixture_path("strings_replace").read_text()
    if args.tier in ("fast", "all"):
        run_fast_tier(s2_cases)
    if args.tier == "synth":
        run_synth_tier(s2_cases, generics_ops_source, strings_replace_source,
                       args.jobs, cache)
    elif args.tier in ("rtl", "all"):
        run_rtl_tier(s2_cases, generics_ops_source, strings_replace_source,
                     args.jobs, cache, args.tier == "all")
    print(f"swift frontend tests passed (tier={args.tier})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
