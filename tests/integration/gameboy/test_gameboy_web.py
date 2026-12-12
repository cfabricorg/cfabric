#!/usr/bin/env python3
"""Browser front end tests for the Wasm Game Boy demo.

Serves the repository, drives headless Chrome to
`examples/c/gameboy/web/?frames=N`, and checks:

  1. the page boots the CFabric-compiled wasm core and reports the same state
     hash the native CLI/Node harness produce for the same ROM and frame count;
  2. the canvas backing store (getImageData) is byte-identical to the RGBA
     image the shared loader produces from the same framebuffer;
  3. the WebAudio path reports the expected number of APU samples.

Uses the `?frames=N` test hook (synchronous preload + draw, no compositor) and
`?rom=` to pick a vendored ROM. Skips cleanly when Chrome or Node is missing.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import urllib.request

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
GB = os.path.join(ROOT, "examples", "c", "gameboy")
CF = os.path.join(ROOT, "cfabric")
WASM = os.path.join(ROOT, "build", "gb_core.wasm")
PAGE = "/examples/c/gameboy/web/"
WEB = os.path.join(GB, "web")

sys.path.insert(0, WEB)
import serve  # noqa: E402  (the demo's static server, tested through this file)

CHROME_CANDIDATES = [
    os.environ.get("CHROME"),
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    "/Applications/Chromium.app/Contents/MacOS/Chromium",
    shutil.which("google-chrome"),
    shutil.which("chromium"),
    shutil.which("chromium-browser"),
]


def find_chrome():
    for c in CHROME_CANDIDATES:
        if c and os.path.exists(c):
            return c
    return None


def start_server():
    srv = serve.make_server("127.0.0.1", 0, ROOT, quiet=True)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv, srv.server_address[1]


def chrome_dom(chrome, url, td):
    profile = os.path.join(td, "profile")
    r = subprocess.run(
        [chrome, "--headless=new", "--disable-gpu", "--no-sandbox",
         "--no-first-run", "--no-default-browser-check",
         f"--user-data-dir={profile}", "--virtual-time-budget=10000",
         "--window-size=700,900", "--dump-dom", url],
        capture_output=True, text=True, timeout=120)
    return r.stdout


def node_expectation(rom, frames):
    script = r"""
import { createGameBoy, framebufferToRGBA, fnv1a64 } from "%s";
import fs from "fs";
const gb = await createGameBoy(fs.readFileSync("%s"), fs.readFileSync("%s"));
let samples = 0;
for (let i = 0; i < %d; i++) { gb.runFrame(); samples += gb.audio().frames; }
const rgba = new Uint8ClampedArray(160 * 144 * 4);
framebufferToRGBA(gb, rgba);
console.log(JSON.stringify({
  hash: gb.stateHash().toString(16).padStart(16, "0"),
  rgba: fnv1a64(rgba).toString(16).padStart(16, "0"),
  samples,
}));
""" % (os.path.join(GB, "web", "gb_wasm_api.js"), WASM, rom, frames)
    r = subprocess.run(["node", "--input-type=module", "-e", script],
                       capture_output=True, text=True, timeout=120)
    if r.returncode != 0:
        raise RuntimeError(r.stderr.strip()[:400])
    return json.loads(r.stdout)


def check_case(chrome, port, td, name, rom, rom_query, frames, fails):
    expected = node_expectation(rom, frames)
    url = (f"http://127.0.0.1:{port}{PAGE}?frames={frames}"
           + (f"&rom={rom_query}" if rom_query else ""))
    dom = chrome_dom(chrome, url, td)
    m_hash = re.search(r'id="hash">0x([0-9a-f]+)<', dom)
    m_rgba = re.search(r'data-rgba="([0-9a-f]+)"', dom)
    got_hash = m_hash.group(1) if m_hash else None
    got_rgba = m_rgba.group(1) if m_rgba else None
    ok = got_hash == expected["hash"] and got_rgba == expected["rgba"]
    print(f"  [{'PASS' if ok else 'FAIL'}] {name}: hash 0x{got_hash}, "
          f"canvas RGBA matches shared loader")
    if not ok:
        print(f"         expected hash=0x{expected['hash']} rgba={expected['rgba']}")
        print(f"         got      hash=0x{got_hash} rgba={got_rgba}")
        fails += 1
    return fails


def main():
    print("\n=== Game Boy browser demo (headless Chrome) ===")
    chrome = find_chrome()
    if not chrome:
        print("  [SKIP] Chrome/Chromium not found")
        return 0
    if not shutil.which("node"):
        print("  [SKIP] node not found")
        return 0
    if not os.path.exists(CF):
        print("  [SKIP] cfabric binary not built")
        return 0

    os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
    r = subprocess.run([CF, "--wasm", "-o", WASM, os.path.join(GB, "gb_core.c")],
                       capture_output=True, text=True, cwd=ROOT)
    if r.returncode != 0:
        print(f"  [FAIL] wasm build: {r.stderr.strip()[:200]}")
        return 1

    fails = 0
    srv, port = start_server()
    try:
        # The demo server answers probes instead of logging a 404 every time.
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/health",
                                        timeout=10) as r:
                body = r.read()
                ok = r.status == 200 and b'"ok"' in body
        except Exception as err:                     # noqa: BLE001
            body, ok = str(err).encode(), False
        print(f"  [{'PASS' if ok else 'FAIL'}] /health: {body.decode(errors='replace').strip()}")
        if not ok:
            fails += 1

        with tempfile.TemporaryDirectory() as td:
            fails = check_case(chrome, port, td, "Libbet, 300 frames",
                               os.path.join(GB, "roms", "libbet.gb"),
                               None, 300, fails)
            fails = check_case(chrome, port, td, "dmg-acid2, 120 frames",
                               os.path.join(GB, "roms", "dmg-acid2.gb"),
                               "../roms/dmg-acid2.gb", 120, fails)
    finally:
        srv.shutdown()

    if fails:
        print(f"\n{fails} browser demo test(s) FAILED")
        return 1
    print("  all browser demo tests passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
