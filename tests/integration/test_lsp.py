#!/usr/bin/env python3
"""Exercise the stdio protocol with actual CFabric frontends, not a mock."""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
CF = ROOT / "cfabric"


def frame(method, params=None, id=None):
    msg = {"jsonrpc": "2.0", "method": method}
    if params is not None:
        msg["params"] = params
    if id is not None:
        msg["id"] = id
    return raw(json.dumps(msg, ensure_ascii=True).encode())


def raw(body):
    return f"Content-Length: {len(body)}\r\n\r\n".encode() + body


def run(messages):
    p = subprocess.run([CF, "lsp"], input=b"".join(messages),
                       capture_output=True, timeout=60)
    assert p.returncode == 0, p.stderr.decode(errors="replace")
    data = p.stdout
    result = []
    while data:
        header, data = data.split(b"\r\n\r\n", 1)
        n = int(header.split(b":", 1)[1])
        result.append(json.loads(data[:n]))
        data = data[n:]
    return result


def doc(uri):
    return {"textDocument": {"uri": uri}}


def open_doc(uri, language, text):
    return frame("textDocument/didOpen", {"textDocument": {
        "uri": uri, "languageId": language, "version": 1, "text": text}})


def change(uri, text):
    return frame("textDocument/didChange", {**doc(uri),
                 "contentChanges": [{"text": text}]})


def check(enabled):
    with tempfile.TemporaryDirectory(prefix="cf lsp ") as tmp:
        root = Path(tmp).resolve()
        src = root / "main.c"
        uri = src.as_uri()
        ts = (root / "second.ts").as_uri()
        headers = root / "include dir"
        headers.mkdir()
        (headers / "local.h").write_text("static int header_fn(void) { return 7; }\n")
        # Intentionally different on disk: the language server must use the overlay.
        src.write_text("invalid disk source\n")
        (root / "cfabric.toml").write_text(
            '[package]\nname="demo"\nversion="0.1.0"\nlanguage="c"\n'
            'kind="bin"\ntoolchain="make"\n[[bin]]\nname="demo"\npath="main.c"\n'
            '[profile.dev]\nflags=["-Isrc", "-I", "include dir"]\n'
            '[profile.lsp]\nflags=["-Iextra"]\n')
        (root / "Makefile").write_text("all:\n\ttouch ran-build\n")
        before = frame("textDocument/documentSymbol", doc(uri), 0)
        init = frame("initialize", {"rootUri": root.as_uri()}, "init-🍨")
        valid = '#include "local.h"\nint main(void)\n{ return header_fn(); }\n'
        # Exercise a non-target file with more scalar declarations than IR slots.
        helper = (root / "helper.c").as_uri()
        large = ('#include "local.h"\nint helper(void) {\n' +
                 '{ int n = 1; }\n' * 550 + 'return header_fn(); }\n')
        msgs = [before, raw(b'{"broken":'), init, frame("initialized"),
                frame("cfabric/project", {}, 1),
                frame("initialize", {}, 8),
                frame("textDocument/didClose", doc(uri), 9),
                frame("exit", id=10),
                # Target language comes from cfpkg, not the editor's unknown ID.
                open_doc(uri, "plaintext", valid),
                frame("textDocument/documentSymbol", doc(uri), 2),
                open_doc(helper, "c", large),
                open_doc(ts, "typescript", 'const name = "🍨";\n'),
                change(ts, "const broken = ;\n"),
                change(uri, "int main(void) { return undeclared_name; }\n"),
                frame("textDocument/documentSymbol", doc(uri), 3),
                change(uri, valid),
                frame("textDocument/documentSymbol", doc(uri), 4),
                frame("textDocument/rename", doc(uri), 5),
                frame("textDocument/didClose", doc(uri)),
                frame("textDocument/documentSymbol", doc(uri), 6),
                frame("shutdown", id=7), frame("exit")]
        messages = run(msgs)
        responses = {m["id"]: m for m in messages if "id" in m}
        assert responses[0]["error"]["code"] == -32002
        assert responses[None]["error"]["code"] == -32700
        assert responses["init-🍨"]["result"]["capabilities"]["textDocumentSync"]["change"] == 1
        project = responses[1]["result"]
        assert project["packages"][0]["targets"][0]["src_path"] == str(src)
        assert project["packages"][0]["include_dirs"] == [str(root / "src"), str(headers), str(root / "extra")]
        assert not (root / "ran-build").exists()
        assert src.read_text() == "invalid disk source\n"
        assert responses[5]["error"]["code"] == -32601
        assert responses[8]["error"]["code"] == -32600
        assert responses[9]["error"]["code"] == -32601
        assert responses[10]["error"]["code"] == -32601
        assert responses[3]["result"] == responses[6]["result"] == []
        # Some custom builds disable either frontend.
        diagnostics = [m["params"] for m in messages if m.get("method") == "textDocument/publishDiagnostics"]
        c = [d["diagnostics"] for d in diagnostics if d["uri"] == uri]
        if "c" in enabled:
            assert [d["diagnostics"] for d in diagnostics if d["uri"] == helper] == [[]]
            assert len(c) == 4 and c[0] == c[2] == c[3] == [], c
            assert "undeclared_name" in c[1][0]["message"], c
            symbols = responses[2]["result"]
            assert [s["name"] for s in symbols] == ["main"], symbols
            assert symbols[0]["selectionRange"] == {
                "start": {"line": 1, "character": 4},
                "end": {"line": 1, "character": 8}}, symbols
            assert responses[4]["result"] == symbols
        else:
            assert c == [[]], c  # close clears diagnostics on unsupported languages
        t = [d["diagnostics"] for d in diagnostics if d["uri"] == ts]
        if "ts" in enabled:
            assert len(t) == 2 and t[0] == [] and t[1][0]["severity"] == 1, t
        else:
            assert not t, t
        # The normal compiler path still emits and executes code.
        if "c" in enabled:
            result = subprocess.run([CF, "-e", "int main(void) { return 17; }"],
                                    capture_output=True, timeout=10)
            assert result.returncode == 17, result.stderr
        print("LSP protocol, package metadata, overlay diagnostics and C outline OK")


def check_native_includes():
    with tempfile.TemporaryDirectory(prefix="cf lsp native ") as tmp:
        root = Path(tmp).resolve()
        headers = root / "include" / "demo"
        headers.mkdir(parents=True)
        (headers / "demo.h").write_text("/* padding */\n" * 2048 + "#define VALUE 42\n")
        (root / "extra/demo").mkdir(parents=True)
        (root / "extra/demo/demo.h").write_text("#error wrong include order\n")
        (root / "cfabric.toml").write_text(
            '[package]\nname="demo"\nversion="0.1.0"\nlanguage="c"\nkind="lib"\ntoolchain="cc"\n'
            '[build]\nincludes=["include", "other dir"]\n'
            '[lib]\nname="demo"\npath="src/demo.c"\n'
            '[profile.lsp]\nflags=["-Iextra", "--grow-buffers"]\n')
        # A file outside the native target still uses the package's public headers.
        uri = (root / "example.c").as_uri()
        messages = run([frame("initialize", {"rootUri": root.as_uri()}, 1), frame("initialized"),
                        frame("cfabric/project", {}, 2),
                        open_doc(uri, "c", '#include "demo/demo.h"\nint example(void) { return VALUE; }\n'),
                        frame("shutdown", id=3), frame("exit")])
        package = messages[1]["result"]["packages"][0]
        assert package["include_dirs"] == [str(root / d) for d in ("include", "other dir", "extra")], package
        assert messages[2]["params"]["diagnostics"] == [], messages[2]
        print("Native C build includes and LSP flags apply to non-target files")


def check_buffer_growth():
    with tempfile.TemporaryDirectory(prefix="cf lsp buffers ") as tmp:
        root = Path(tmp).resolve()
        (root / "cfabric.toml").write_text('[workspace]\nmembers = ["dev", "lsp", "release"]\n')
        # A marker at the end verifies that the worker read the entire header.
        header = "/* padding */\n" * 2048 + "#define TAIL 42\n"
        source = '#include "big.h"\nint helper(void) { return TAIL; }\n'
        msgs = [frame("initialize", {"rootUri": root.as_uri()}, 1), frame("initialized"),
                frame("cfabric/project", {}, 2)]
        for profile in ("dev", "lsp", "release"):
            pkg = root / profile
            pkg.mkdir()
            (pkg / "big.h").write_text(header)
            (pkg / "main.c").write_text("int main(void) { return 0; }\n")
            (pkg / "cfabric.toml").write_text(
                f'[package]\nname="{profile}"\nversion="0.1.0"\nlanguage="c"\n'
                f'[[bin]]\nname="{profile}"\npath="main.c"\n'
                f'[profile.{profile}]\nflags=["--grow-buffers"]\n')
            uri = (pkg / "helper.c").as_uri()
            msgs += [open_doc(uri, "c", source), frame("textDocument/documentSymbol", doc(uri), profile)]
        messages = run(msgs + [frame("shutdown", id=3), frame("exit")])
        responses = {m["id"]: m["result"] for m in messages if "id" in m}
        diagnostics = [m["params"]["diagnostics"] for m in messages
                       if m.get("method") == "textDocument/publishDiagnostics"]
        assert len(diagnostics) == 3 and diagnostics[:2] == [[], []], diagnostics
        assert diagnostics[2] and "--grow-buffers" in diagnostics[2][0]["message"], diagnostics
        for profile in ("dev", "lsp"):
            assert [s["name"] for s in responses[profile]] == ["helper"], responses[profile]
        assert responses["release"] == []
        packages = responses[2]["packages"]
        assert {p["name"] for p in packages if p.get("grow_buffers")} == {"dev", "lsp"}
        print("C buffer growth follows the owning package's dev and LSP flags")


def check_occurrences():
    with tempfile.TemporaryDirectory(prefix="cf lsp xref ") as tmp:
        root = Path(tmp).resolve()
        uri, header = (root / "main.c").as_uri(), root / "inc.h"
        header.write_text("static int inc(int x) { return x + 1; }\n")
        other = (root / "other.c").as_uri()
        source = ("#include \"inc.h\"\n"
                  "#define ALIAS inc\n"
                  "static int same(int x) { return x; }\n"
                  "int call(void) { return same(1) + inc(2); }\n"
                  "int shadow(void) { int (*same)(int) = inc; return same(2); }\n"
                  "int macro(void) { return ALIAS(3); }\n"
                  "int unicode(void) { char *s = \"🍨\"; return same(3); }\n")
        lines = source.splitlines()
        def at(method, line, name, id, declaration=False, last=False):
            column = lines[line].rindex(name) if last else lines[line].index(name)
            column = len(lines[line][:column].encode("utf-16-le")) // 2
            return frame("textDocument/" + method, {**doc(uri),
                         "position": {"line": line, "character": column},
                         "context": {"includeDeclaration": declaration}}, id)
        msgs = [frame("initialize", {"rootUri": root.as_uri()}, 1), frame("initialized"),
                open_doc(uri, "c", source),
                open_doc(other, "c", "static int same(int x) { return x + 9; }\n"),
                at("definition", 3, "inc", 2), at("definition", 3, "same", 3),
                at("references", 3, "same", 4, True),
                at("definition", 4, "same", 5, last=True),
                at("definition", 5, "ALIAS", 6),
                at("definition", 6, "same", 7),
                change(uri, "int main(void) { return missing; }"),
                at("definition", 3, "same", 8), frame("shutdown", id=9), frame("exit")]
        responses = {m["id"]: m["result"] for m in run(msgs) if "id" in m}
        assert responses[2] == [{"uri": header.as_uri(), "range": {
            "start": {"line": 0, "character": 11}, "end": {"line": 0, "character": 14}}}], responses[2]
        assert responses[3] == responses[7] == [{"uri": uri, "range": {
            "start": {"line": 2, "character": 11}, "end": {"line": 2, "character": 15}}}], responses
        assert [r["range"]["start"]["line"] for r in responses[4]] == [2, 3, 6], responses[4]
        assert all(r["uri"] == uri for r in responses[4]), responses[4]
        assert responses[5] == responses[6] == responses[8] == [], responses
        print("C resolved function cross-references, headers, shadowing, macro omission and UTF-16 OK")


if __name__ == "__main__":
    enabled = set(sys.argv[1].split()) if len(sys.argv) > 1 else {"c", "ts"}
    check(enabled)
    if "c" in enabled:
        check_native_includes()
        check_buffer_growth()
        check_occurrences()
