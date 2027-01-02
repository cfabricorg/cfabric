"""Exercise the installed-style CLI against a workspace and a local dependency."""
import base64
import gzip
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DOC = ROOT / "cfdoc"
has_c = len(sys.argv) < 2 or sys.argv[1] == "c"


def run(*args, ok=True):
    result = subprocess.run([DOC, *args], capture_output=True, text=True, timeout=30)
    assert (result.returncode == 0) == ok, result
    return result.stdout


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp) / "quoted project"
    shutil.copytree(ROOT / "examples/cfpkg_polyglot_demo", root,
                    ignore=shutil.ignore_patterns("target", "cfpkg.lock"))
    app = root / "app"
    out = root / "docs"
    # Dependencies may live inside the package checkout.
    shutil.move(root / "pricing", app / "pricing")
    shutil.move(root / "charge", app / "charge")
    manifest = app / "cfabric.toml"
    manifest.write_text(manifest.read_text().replace("../pricing", "pricing"))
    (app / "unrelated").mkdir()
    (app / "unrelated/tool.py").write_text("def helper(): pass\n")
    assert len(json.loads(run("--recursive", "query", "modules", app))) == 3
    assert len(json.loads(run("--recursive", "--deps", "query", "modules", app))) == 5
    assert len(json.loads(run("query", "modules", app))) == 2
    assert len(json.loads(run("--deps", "query", "modules", app))) == 4
    assert run("-rdOq", "modules", app) == run("--recursive", "--deps", "--outline", "query", "modules", app)
    assert run("-fjson", app) == run("--format", "json", app)
    assert run("-h") == run("--help")
    run("-z", app, ok=False)
    run("-f", ok=False)
    quote, = json.loads(run("query", "methods", "Spec", app))
    assert quote["name"] == "quote" and quote["analysis"] == "outline"
    assert json.loads(run("query", "methods", "Other", app)) == []
    (app / "extra.py").write_text("class Example:\n    # <script> & hello\n    def walk(self): pass\n")
    (app / "skip.py").symlink_to(app / "extra.py")
    (app / "target").mkdir()
    (app / "target/generated.py").write_text("class Generated: pass\n")
    assert {s["name"] for s in json.loads(run("query", "classes", app))} == {"Example", "Spec"}
    walk, = json.loads(run("query", "methods", "Example", app))
    assert walk["line"] == 3 and walk["comment"] == "<script> & hello"
    if has_c:
        (app / "odd.c").write_text("/** Twice. */\nint twice(\n    int n)\n{ return n+n; }\n")
        (app / "bad.c").write_text("int unfinished(\n")
        twice, = json.loads(run("query", "functions", app))
        assert twice["analysis"] == "compiler" and twice["line"] == 2
        assert twice["comment"] == "Twice." and "int n)" in twice["signature"]
        assert any(m["analysis"] == "failed" for m in json.loads(run("query", "modules", app)))
    rows = json.loads(run("--deps", "--format", "json", app))
    assert any(s["name"] == "py_quote" and "fixed fee" in s["comment"] for s in rows)
    (app / "Model.ts").write_text("""export class Model extends Parent implements Printable {
  private state?: Map<string, number>;
  constructor(
    private readonly profile: Profile = readProfile(),
    readonly mode: string = "fast",
  ) { this.state = new Map(); }
  /** Format a value. */
  static format<T>(
    value: T,
    settings: { convert: (v: T) => string },
  ): string {
    return settings.convert(value);
  }
  protected reset(): void {}
}
export class Sibling {
  reset(): void {}
}
""")
    methods = json.loads(run("query", "methods", "Model", app))
    assert [s["name"] for s in methods] == ["constructor", "format", "reset"]
    assert methods[0]["signature"].endswith('readonly mode: string = "fast",\n  )')
    assert "private readonly profile: Profile = readProfile()" in methods[0]["signature"]
    assert methods[1]["signature"].endswith("): string")
    assert methods[1]["comment"] == "Format a value."
    fields = [s for s in json.loads(run("--format", "json", app)) if s["kind"] == "property"]
    assert [(s["name"], s["owner"]) for s in fields] == [
        ("state", "Model"), ("profile", "Model"), ("mode", "Model")]
    assert [s["line"] for s in fields] == [2, 4, 5]
    (app / "Inline.ts").write_text("""export interface Hooks { name?: string; start(): void; stop?(): void; }
export class Writer {
    render() {
        return `value: ${
            this.name}`;
    }
    static count = 0;
    end() {}
}
""")
    assert [s["name"] for s in json.loads(run("query", "members", "Hooks", app))] == ["name", "start", "stop"]
    assert [s["name"] for s in json.loads(run("query", "members", "Writer", app))] == ["render", "count", "end"]
    (app / "Instructions.ts").write_text("""export enum ComparisonKind {
    /** Equal operands. */
    Equal = "==",
    Less, Greater = compare(1, 2), // Computed.
    "Other" = ",}"
}
export const enum Flag { Read = 1, Write = 1 << 1, }
""")
    values = json.loads(run("query", "members", "ComparisonKind", app))
    assert [(s["name"], s["line"]) for s in values] == [
        ("Equal", 3), ("Less", 4), ("Greater", 4), ("Other", 5)]
    assert values[0]["comment"] == "Equal operands." and values[2]["comment"] == "Computed."
    assert values[2]["signature"] == "Greater = compare(1, 2)"
    assert values[3]["signature"] == '"Other" = ",}"'
    assert [s["name"] for s in json.loads(run("query", "fields", "Flag", app))] == ["Read", "Write"]
    (app / "event.rs").write_text("pub enum Event { Stop, Move(i32, i32), Key { code: u8, down: bool } }\n")
    (app / "color.v").write_text("pub enum Color {\n    red\n    blue\n}\n")
    assert [s["name"] for s in json.loads(run("query", "members", "Event", app))] == ["Stop", "Move", "Key"]
    assert [s["name"] for s in json.loads(run("query", "members", "Color", app))] == ["red", "blue"]
    (app / "Counter.vala").write_text("""namespace Demo {
    public class Counter {
        private int value;
        public int total { get; set; }
        public Counter (int initial) { value = initial; }
        public void add (int n) { int local = n; value += local; }
    }
}
""")
    assert [s["name"] for s in json.loads(run("query", "fields", "Counter", app))] == ["value", "total"]
    assert [s["name"] for s in json.loads(run("query", "methods", "Counter", app))] == ["Counter", "add"]
    theme = root / "theme.css"
    theme.write_text(":root { --accent: red }")
    run("--deps", "--css", theme, "-o", out, app)
    run("-c", theme, "--output", out, app)
    assert (out / "custom.css").read_bytes() == theme.read_bytes()
    html = (out / "index.html").read_text()
    assert "<em>field</em> <strong>ComparisonKind.Equal</strong>" in html
    assert "<title>polyglot</title>" in html and "href='#top'>polyglot</a>" in html
    assert "custom.css" in html and "&lt;script&gt; &amp; hello" in html
    assert set(re.findall("href='#([^']+)'", html)) <= set(re.findall("id='([^']+)'", html))
    run("--deps", "--format", "markdown", "-o", out, app)
    assert "Spec.quote" in (out / "index.md").read_text()
    assert "constructor(\n        private readonly profile" in (out / "index.md").read_text()
    run("--deps", "--format", "info", "-o", out, app)
    assert "Node: Module 1" in (out / "index.info").read_text()
    run("--format", "invalid", app, ok=False)
    run("-fman", "-o", out, app, ok=False)
    run("--css", root / "absent", app, ok=False)
    run(root, ok=False)
print("CFDoc package boundaries, queries, source links and output formats OK")

# Use a tracked-style file list, including C fragments and a declaration-only API.
with tempfile.TemporaryDirectory() as tmp:
    project = Path(tmp)
    (project / "cfabric.toml").write_text(
        '[package]\nname = "sample"\nversion = "1.0.0"\nlanguage = "c"\nkind = "lib"\n')
    (project / "src").mkdir()
    (project / "src/lib.c").write_text("int excluded(void) { return 1; }\n")
    (project / "api.h").write_text("/** Read 📖 <b> & </section>. */\nint read_count(void);\n")
    (project / "body.inc").write_text("static int inner(void) { return 0; }\n")
    (project / "types.h").write_text(
        "/** Bounds. */\ntypedef struct {\n    int lo, hi;\n} Bounds;\n"
        "enum State { READY, DONE };\ntypedef union { int integer; float real; } Value;\n"
        "typedef struct Handle Handle;\nstruct Handle *get_handle(void);\n")
    (project / "include/detail").mkdir(parents=True)
    (project / "include/detail/example.h").write_text("void init(Bounds *bounds);\n")
    paths = {m["path"] for m in json.loads(run("--outline", "query", "modules", project))}
    assert {"include/detail/example.h", "src/lib.c", "types.h"} <= paths
    run("--files0", "--recursive", project, ok=False)
    types = json.loads(run("query", "structs", project))
    assert [(s["name"], s["line"]) for s in types] == [("Bounds", 2), ("Handle", 7)]
    assert types[0]["comment"] == "Bounds." and types[0]["analysis"] == "outline"
    assert [s["name"] for s in json.loads(run("query", "enums", project))] == ["State"]
    assert [s["name"] for s in json.loads(run("query", "unions", project))] == ["Value"]
    (project / "callbacks.h").write_text("""typedef struct {
    /** Input buffer. */
    const char *names[COUNT];
    void (*notify)(int code, void *ctx); // Called once.
    unsigned ready : 1;
    struct { int x; int y; } point;
} Callbacks;
""")
    fields = json.loads(run("query", "fields", "Callbacks", project))
    assert [(s["name"], s["line"]) for s in fields] == [("names", 3), ("notify", 4), ("ready", 5), ("point", 6)]
    assert fields[0]["comment"] == "Input buffer." and fields[1]["comment"] == "Called once."
    assert fields[1]["signature"] == "void (*notify)(int code, void *ctx)"
    assert not json.loads(run("query", "fields", "Handle", project))
    files = b"api.h\0body.inc\0types.h\0"
    args = [DOC, "--outline", "--files0"]
    data = subprocess.check_output(args + ["--format", "json", project], input=files)
    assert data == subprocess.check_output([DOC, "-O0", "-f", "json", project], input=files)
    assert [r["name"] for r in json.loads(data)] == ["read_count", "inner", "Bounds", "lo", "hi", "State", "READY", "DONE", "Value", "integer", "real", "Handle", "get_handle"]
    assert subprocess.run(args + [project], input=b"../outside.c\0", capture_output=True).returncode
    subprocess.run(args + ["-o", project / "raw", project], input=files, check=True, stdout=subprocess.PIPE)
    sys.path.insert(0, str(ROOT / "tools"))
    from cfdoc_pack import pack
    pack((project / "raw/index.html").read_text(), project / "packed")
    page = (project / "packed/index.html").read_text()
    assert "<title>sample</title>" in page and "href='#top'>sample</a>" in page
    assert "excluded" not in page and "static int inner" not in page
    assert "data-names='inner'" in page
    assert "data-names='struct:Bounds field:Bounds.lo field:Bounds.hi enum:State field:State.READY field:State.DONE union:Value field:Value.integer field:Value.real struct:Handle get_handle'" in page
    part = (project / "packed/part-0.js").read_text()
    unpacked = gzip.decompress(base64.b64decode(part.split("'")[1])).decode()
    assert "&lt;/section&gt;" in unpacked and "static int inner" in unpacked
    assert "excluded" not in unpacked
    assert "<article id='m3S4'>" in unpacked and "href='#m3L5'" in unpacked
    pack((project / "raw/index.html").read_text(), project / "single", single=True)
    single = (project / "single/index.html").read_text()
    assert not list((project / "single").glob("part-*.js"))
    chunks = json.loads(re.search(r"const inlineParts = (.*);", single)[1])
    modules = json.loads(gzip.decompress(base64.b64decode(chunks[0])))
    assert len(modules) == 3 and modules[0][3] == (project / "api.h").read_text().rstrip("\n")
    # Resolve UTF-16 offsets the same way as the browser, including a non-BMP comment.
    restored = []
    for _, _, records, text in modules:
        for record in records:
            line = record[0]
            start = len("".join(text.splitlines(True)[:line - 1]).encode("utf-16-le"))
            values = []
            for value in record[1:]:
                if isinstance(value, list):
                    offset, length = value
                    pos = start + 2 * offset
                    value = text.encode("utf-16-le")[pos:pos + 2 * length].decode("utf-16-le")
                values.append(value)
            restored.append((line, values[0], values[1] if len(values) > 1 else ""))
    assert restored == [(s["line"], s["signature"], s["comment"]) for s in json.loads(data)]
    assert isinstance(modules[0][2][0][1], list) and isinstance(modules[0][2][0][2], list)
print("CFDoc file selection, C outlines and offline compression OK")

# Exercise the offline viewer's identifier matching when Node is available.
if shutil.which("node"):
    reader = (ROOT / "src/doc/reader.js").read_text()
    subprocess.run(["node"], input=reader + r"""
const assert = require('node:assert/strict');
const sample = [
    "typedef struct { int x; } Point;",
    "Point make(Point p) {",
    "  /* Point",
    "     Point */ Point copy = p;",
    '  puts("Point"); // Point',
    "  PointList list;",
    "  return (Point){0};",
    "}"
].join('\n');
const hits = [...referenceLines(sample, 'Point', 1, false)];
assert.deepEqual(hits.map(hit => hit.number), [2, 4, 7]);
assert.equal(hits[2].snippet, 'return (Point){0};');
assert.deepEqual([...referenceLines('# Point\nx = Point()', 'Point', 0, true)],
                 [{number: 2, snippet: 'x = Point()'}]);
const uses = 'int x;\np.x = 1;\np->x++;\nreturn make(p);\ncallback = make;\nPoint p = {.x = 1};';
assert.deepEqual([...referenceLines(uses, 'x', 0, false, true)].map(hit => hit.number), [2, 3, 6]);
assert.deepEqual([...referenceLines(uses, 'make', 0, false)].map(hit => hit.number), [4, 5]);
assert.equal(functionBody(sample, 2, 'make', false), sample.slice(sample.indexOf('{\n')));
const methods = 'class C { one() {} two(x = {a: 1}): {v: string} { return {v: "}"}; } }';
assert.equal(functionBody(methods, 1, 'two', false), '{ return {v: "}"}; }');
assert.equal(functionBody('void f();\nvoid g() {}', 1, 'f', false), null);
assert.equal(functionBody('void f()\n{ /* } */ if (ok) { go(); } // }\n}', 1, 'f', false),
             '{ /* } */ if (ok) { go(); } // }\n}');
assert.equal(functionBody('def f(x: int):\n    if x:\n        go()\n\ndef g(): pass', 1, 'f', true),
             '    if x:\n        go()');
assert.equal(functionBody('    def f(self): return 1', 1, 'f', true), 'return 1');
""", text=True, check=True)
    print("CFDoc reference matching and inline bodies OK")

with tempfile.TemporaryDirectory() as tmp:
    project = Path(tmp)
    (project / "cfabric.toml").write_text(
        '[package]\nname = "podtest"\nversion = "0.1.0"\nlanguage = "cfperl"\n'
        '[[bin]]\nname = "podtest"\npath = "main.pl"\n')
    (project / "main.pl").write_text("""use Demo::One;
=begin cfabric

sub hidden {}
use Demo::Unused;

=end cfabric

=cut
# Detached comment

sub visible {}
__END__
use Demo::Unused;

=head1 EXIT STATUS

Return C<0> on B<success> & E<lt>failureE<gt>.

  say "C<literal>";

=over 4

=item B<-n> I<COUNT>

Print a number.

=back

=head2 Details

.so untouched
'quoted
\\fB literal

=over

=item B<--next>

More.

=back

=cut
""")
    lib = project / "lib/Demo"
    lib.mkdir(parents=True)
    (lib / "One.pm").write_text("require Demo::Two;\n=head2 First\n\nOne.\n=cut\n")
    (lib / "Two.pm").write_text("use Demo::One;\nrequire 'Three.pm';\n# First line\n  # C<literal> & text\nsub two {}\n")
    (lib / "Three.pm").write_text("=pod\n\nThree.\n=cut\n")
    (lib / "Unused.pm").write_text("sub unused {}\n")
    assert [m["path"] for m in json.loads(run("query", "modules", project))] == [
        "lib/Demo/One.pm", "lib/Demo/Three.pm", "lib/Demo/Two.pm", "main.pl"]
    functions = json.loads(run("query", "functions", project))
    assert [s["name"] for s in functions] == ["two", "visible"]
    assert functions[0]["comment"] == "First line\nC<literal> & text"
    assert functions[1]["comment"] == ""
    sections = [s for s in json.loads(run("-fjson", project)) if s["kind"] == "section"]
    assert [s["name"] for s in sections] == ["First", "POD", "EXIT STATUS", "Details"]
    assert sections[0]["comment"] == "One." and sections[1]["comment"] == "Three."
    assert sections[2]["line"] == 16
    body = sections[2]["comment"]
    assert 'Return 0 on success & <failure>.\n\n  say "C<literal>";' in body
    assert "-n COUNT\n\nPrint a number." in body
    selected = subprocess.check_output([DOC, "-0", "query", "modules", project], input=b"main.pl\0")
    assert [m["path"] for m in json.loads(selected)] == ["main.pl"]
    out = project / "doc"
    for fmt, ext in [("html", "html"), ("markdown", "md"), ("info", "info")]:
        run("-f", fmt, "-o", out, project)
        text = (out / ("index." + ext)).read_text()
        assert "EXIT STATUS" in text
        if fmt == "html":
            assert "Return <code>0</code> on <b>success</b> &amp; &lt;failure&gt;" in text
            assert "<dl><dt><b>-n</b> <i>COUNT</i></dt><dd><p>Print a number.</p></dd></dl>" in text
            assert "<pre>  say &quot;C&lt;literal&gt;&quot;;" in text
            pack(text, project / "single", single=True)
            page = (project / "single/index.html").read_text()
            chunks = json.loads(re.search(r"const inlineParts = (.*);", page)[1])
            assert b"<dt><b>--next</b></dt>" in gzip.decompress(base64.b64decode(chunks[0]))
        else:
            assert "Return 0 on success" in text
    run("--format", "man", "-o", out, project)
    assert sorted(p.name for p in out.glob("*.3")) == ["Demo::One.3", "Demo::Three.3"]
    man = (out / "podtest.1").read_text()
    assert man.startswith('.TH "PODTEST" 1 ') and '.SH "EXIT STATUS"' in man and '.SS "Details"' in man
    assert ".TP\n" + r"\fB\-n\fR \fICOUNT\fR" in man and ".nf\n" in man and ".fi\n" in man
    assert r"\&.so untouched" in man and r"\&'quoted" in man and r"\efB literal" in man
    assert "sub hidden" not in man and "use Demo" not in man
print("CFDoc Perl POD and transitive local imports OK")
