"""Pack CFDoc's escaped module sections for offline, on-demand browsing."""
import argparse
import base64
import gzip
import html
import json
from pathlib import Path
import re
import subprocess
import tempfile


def compressed(text):
    data = gzip.compress(text.encode(), compresslevel=6, mtime=0)
    return base64.b64encode(data).decode("ascii")


def indexed_module(module, body):
    """Keep exact source spans, with literal fallbacks for normalized declarations."""
    api, _, listing = body.partition("<details>")
    if "<pre data-raw>" in listing:
        source = listing.split("<pre data-raw>\n", 1)[1].split("</pre>")[0]
    else:
        source = "\n".join(re.findall(r"</a>(.*?)</span>", listing, re.S))
    source = html.unescape(source)
    lines = [0] + [m.end() for m in re.finditer("\n", source)]

    def units(text):
        # String.slice uses UTF-16 code units, including for non-BMP characters.
        return len(text.encode("utf-16-le")) // 2

    def span(value, start):
        value = html.unescape(value)
        pos = source.find(value, start, start + 1024 + len(value))
        if pos < 0:
            pos = source.rfind(value, max(0, start - 16384), start + len(value))
        if pos < 0:
            return value
        offset = units(source[start:pos]) if pos >= start else -units(source[pos:start])
        return [offset, units(value)]

    articles = re.findall(r"<article [^>]+><a href='#m\d+L(\d+)'>[^<]+</a><em>(\w+)</em> "
                          r"<strong>(.*?)</strong><code>(.*?)</code>(?:<p>(.*?)</p>|(<div class='pod'>.*?</div>))?</article>", api, re.S)
    if len(articles) != api.count("<article "):
        raise ValueError(f"Missing declarations for {module}")
    symbols, records = [], []
    for line, kind, name, signature, comment, pod in articles:
        symbols.append([kind, html.unescape(name)])
        start = lines[int(line) - 1]
        record = [int(line), span(signature, start)]
        if pod:
            record.append({"pod": pod})
        elif comment:
            record.append(span(comment, start))
        records.append(record)
    language = api.split("<small>", 1)[1].split("</small>", 1)[0]
    return symbols, [module, language, records, source]


def pack(page, destination, single=False):
    destination.mkdir(parents=True, exist_ok=True)
    # Only the renderer emits actual section tags. Source text is HTML-escaped.
    sections = re.compile(r"<section id='(m\d+)'>(.*?)</section>", re.S)
    pending, chunks = [], []
    size = part = 0

    def flush():
        nonlocal part, size
        if not pending:
            return
        if single:
            chunks.append(compressed(json.dumps(pending, ensure_ascii=False, separators=(",", ":"))))
        else:
            encoded = compressed("".join(pending))
            (destination / f"part-{part}.js").write_text(f"cfdocPart({part},'{encoded}')\n")
        pending.clear()
        part += 1
        size = 0

    def placeholder(match):
        nonlocal size
        if size >= 256 * 1024:
            flush()
        module, body = match.groups()
        size += len(body)
        if single:
            symbols, record = indexed_module(module, body)
            pending.append(record)
            search = html.escape(json.dumps(symbols, ensure_ascii=False, separators=(",", ":")))
            return f"<section id='{module}' data-part='{part}' data-symbols='{search}'></section>"
        pending.append(match[0])
        api = body.partition("<details>")[0]
        # One token per article, in anchor order. Functions need no prefix.
        symbols = re.findall(r"<em>([a-z]+)</em> <strong>(.*?)</strong>", api)
        if len(symbols) != api.count("<article "):
            raise ValueError(f"Missing symbol metadata for {module}")
        if any(" " in name for _, name in symbols):
            pairs = [(kind, html.unescape(name)) for kind, name in symbols]
            search = html.escape(json.dumps(pairs, ensure_ascii=False))
            return f"<section id='{module}' data-part='{part}' data-symbols='{search}'></section>"
        names = " ".join(name if kind == "function" else f"{kind}:{name}"
                         for kind, name in symbols)
        search = html.escape(html.unescape(names), quote=True)
        return f"<section id='{module}' data-part='{part}' data-names='{search}'></section>"

    index, count = sections.subn(placeholder, page)
    if not count or count != page.partition("</nav>")[0].count("<a class='file'"):
        raise ValueError("CFDoc module index does not match the rendered sections")
    flush()
    if single:
        head, body = index.split("<body>", 1)
        navigation, script = body.split("<script>", 1)
        viewer, tail = script.rsplit("</script>", 1)
        index = (head + "<body><script>\n(async () => {\n"
                 f"const inlineParts = {json.dumps(chunks)};\n"
                 f"document.body.insertAdjacentHTML('afterbegin', await unpack('{compressed(navigation)}'));\n"
                 + viewer + "\n})().catch(() => { document.body.textContent = "
                 "'Cannot open documentation. Check browser gzip support.'; });</script>" + tail)
        (destination / "index.html").write_text(index, encoding="utf-8")
        print(f"{destination}/index.html ({count} modules, {part} embedded parts)")
        return
    (destination / "index.html").write_text(index, encoding="utf-8")
    for old in destination.glob("part-*.js"):
        if re.fullmatch(r"part-\d+\.js", old.name) and int(old.stem[5:]) >= part:
            old.unlink()
    print(f"{destination}/index.html ({count} modules, {part} compressed parts)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--single-file", action="store_true", help="embed indexed source and declarations")
    parser.add_argument("destination", type=Path)
    parser.add_argument("project", nargs="?", default=".")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        options = [] if args.single_file else ["--files0", "--outline"]
        subprocess.run(["./cfdoc", *options, "-o", tmp, args.project], check=True, stdout=subprocess.DEVNULL)
        pack((Path(tmp) / "index.html").read_text(encoding="utf-8"), args.destination, args.single_file)
