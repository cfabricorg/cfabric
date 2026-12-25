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


def run(messages, command=None):
    p = subprocess.run(command or [CF, "lsp"], input=b"".join(messages),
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
        (root / "local.h").write_text("static int header_fn(void) { return 7; }\n")
        # Intentionally different on disk: the language server must use the overlay.
        src.write_text("invalid disk source\n")
        (root / "cfabric.toml").write_text(
            '[package]\nname="demo"\nversion="0.1.0"\nlanguage="c"\n'
            'kind="bin"\ntoolchain="make"\n[[bin]]\nname="demo"\npath="main.c"\n')
        (root / "Makefile").write_text("all:\n\ttouch ran-build\n")
        before = frame("textDocument/documentSymbol", doc(uri), 0)
        init = frame("initialize", {"rootUri": root.as_uri()}, "init-🍨")
        valid = '#include "local.h"\nint main(void)\n{ return header_fn(); }\n'
        msgs = [before, raw(b'{"broken":'), init, frame("initialized"),
                frame("cfabric/project", {}, 1),
                frame("initialize", {}, 8),
                frame("textDocument/didClose", doc(uri), 9),
                frame("exit", id=10),
                # Target language comes from cfpkg, not the editor's unknown ID.
                open_doc(uri, "plaintext", valid),
                frame("textDocument/documentSymbol", doc(uri), 2),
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
        assert run(msgs, [ROOT / "cflsp"]) == messages
        responses = {m["id"]: m for m in messages if "id" in m}
        assert responses[0]["error"]["code"] == -32002
        assert responses[None]["error"]["code"] == -32700
        assert responses["init-🍨"]["result"]["capabilities"]["textDocumentSync"]["change"] == 1
        project = responses[1]["result"]
        assert project["packages"][0]["targets"][0]["src_path"] == str(src)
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
            assert len(c) == 4 and c[0] == c[2] == c[3] == [], c
            assert "undeclared_name" in c[1][0]["message"], c
            symbols = responses[2]["result"]
            assert [s["name"] for s in symbols] == ["main"], symbols
            assert symbols[0]["range"]["start"]["line"] == 2, symbols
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


if __name__ == "__main__":
    check(set(sys.argv[1].split()) if len(sys.argv) > 1 else {"c", "ts"})
