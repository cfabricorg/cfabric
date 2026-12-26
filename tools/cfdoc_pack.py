"""Pack CFDoc's escaped module sections for offline, on-demand browsing."""
import base64
import gzip
import html
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def pack(page, destination):
    destination.mkdir(parents=True, exist_ok=True)
    # Only the renderer emits actual section tags. Source text is HTML-escaped.
    sections = re.compile(r"<section id='(m\d+)'>(.*?)</section>", re.S)
    pending = []
    size = part = 0

    def flush():
        nonlocal part, size
        if not pending:
            return
        data = gzip.compress("".join(pending).encode(), compresslevel=6, mtime=0)
        encoded = base64.b64encode(data).decode("ascii")
        (destination / f"part-{part}.js").write_text(f"cfdocPart({part},'{encoded}')\n")
        pending.clear()
        part += 1
        size = 0

    def placeholder(match):
        nonlocal size
        if size >= 256 * 1024:
            flush()
        module, body = match.groups()
        pending.append(match[0])
        size += len(body)
        api = body.partition("<details>")[0]
        # One token per article, in anchor order. Functions need no prefix.
        symbols = re.findall(r"<em>([a-z]+)</em> <strong>(.*?)</strong>", api)
        if len(symbols) != api.count("<article "):
            raise ValueError(f"Missing symbol metadata for {module}")
        names = " ".join(name if kind == "function" else f"{kind}:{name}"
                         for kind, name in symbols)
        search = html.escape(html.unescape(names), quote=True)
        return f"<section id='{module}' data-part='{part}' data-names='{search}'></section>"

    index, count = sections.subn(placeholder, page)
    if not count or count != page.partition("</nav>")[0].count("<a class='file'"):
        raise ValueError("CFDoc module index does not match the rendered sections")
    flush()
    (destination / "index.html").write_text(index, encoding="utf-8")
    for old in destination.glob("part-*.js"):
        if re.fullmatch(r"part-\d+\.js", old.name) and int(old.stem[5:]) >= part:
            old.unlink()
    print(f"{destination}/index.html ({count} modules, {part} compressed parts)")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(["./cfdoc", "--files0", "--outline", "-o", tmp, "."], check=True,
                       stdout=subprocess.DEVNULL)
        pack((Path(tmp) / "index.html").read_text(encoding="utf-8"), Path(sys.argv[1]))
