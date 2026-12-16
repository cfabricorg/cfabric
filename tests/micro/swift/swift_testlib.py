"""Shared cache/parallel helpers for the tiered Swift test runner."""
import hashlib
import json
import os
import shutil
import subprocess
import threading
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"


def _cmd_version(exe, args):
    if not shutil.which(exe):
        return ""
    try:
        r = subprocess.run([exe, *args], capture_output=True, text=True, timeout=30)
        return (r.stdout or r.stderr or "").splitlines()[0].strip()
    except Exception:
        return ""


class TestCache:
    """Content-addressed pass cache for expensive RTL/synthesis jobs."""

    def __init__(self, refresh=False):
        self.root = ROOT / "build" / "test-cache" / "swift"
        self.refresh = refresh
        self._lock = threading.Lock()
        if CFABRIC.exists():
            st = CFABRIC.stat()
            cstamp = f"{st.st_mtime_ns}:{st.st_size}"
        else:
            cstamp = "missing"
        if (ROOT / "VERSION").exists():
            cstamp += ":" + (ROOT / "VERSION").read_text().strip()
        tools = "|".join((
            _cmd_version("verilator", ["--version"]),
            _cmd_version("yosys", ["-V"]),
        ))
        self.stamp = cstamp + "|" + tools

    def key(self, kind, *parts):
        h = hashlib.sha256()
        h.update(self.stamp.encode())
        h.update(b"\0")
        h.update(kind.encode())
        for p in parts:
            h.update(b"\0")
            h.update(repr(p).encode())
        return h.hexdigest()

    def _path(self, key):
        return self.root / key[:2] / (key + ".json")

    def is_ok(self, key):
        if self.refresh:
            return False
        path = self._path(key)
        try:
            return json.loads(path.read_text()).get("ok") is True
        except Exception:
            return False

    def mark_ok(self, key, extra=None):
        path = self._path(key)
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(path.name + f".tmp.{os.getpid()}.{threading.get_ident()}")
        tmp.write_text(json.dumps({"ok": True, "extra": extra or {}}, sort_keys=True))
        os.replace(tmp, path)


class JobPool:
    """Thread pool that records job names so failures identify the case."""

    def __init__(self, jobs=4):
        self.jobs = max(1, int(jobs))
        self.pool = ThreadPoolExecutor(max_workers=self.jobs)
        self.futures = []

    def submit(self, desc, fn):
        self.futures.append((desc, self.pool.submit(fn)))

    def wait(self):
        failed = None
        for desc, fut in self.futures:
            try:
                fut.result()
            except BaseException as exc:
                if failed is None:
                    failed = (desc, exc)
        self.pool.shutdown(wait=True)
        self.futures = []
        if failed:
            desc, exc = failed
            raise AssertionError(f"{desc} failed: {exc}") from exc


def cached_job(pool, cache, kind, desc, key_parts, fn):
    key = cache.key(kind, *key_parts)
    if cache.is_ok(key):
        return
    tag = key[:12]

    def run():
        fn(key, tag)
        cache.mark_ok(key)
    pool.submit(desc, run)
