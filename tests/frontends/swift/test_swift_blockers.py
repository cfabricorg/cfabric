"""Integration checks for the macOS Swift diagnostic probe."""
from pathlib import Path
import sys
import tempfile
import unittest

import swift_blockers as probe


@unittest.skipUnless(sys.platform == "darwin", "needs Xcode SwiftSyntax")
class Recovery(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.index = probe.build_indexer(Path(tmp.name))

    def scan(self, source, limit=10):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            files = [Path("A.swift"), Path("B.swift")]
            (root / files[0]).write_bytes(source)
            (root / files[1]).write_text("struct Shared { let n: Int }\n")
            report = probe.inventory(probe.COMPILER, self.index, root, files, root / "probe", limit)
            self.assertEqual((root / files[0]).read_bytes(), source)
            self.assertFalse((root / "probe.o").exists())
            return report

    def test_multiple_phases(self):
        source = """// 🐈
func bad(
    _ x: Missing
) {}
func later() -> Int {
    missing()
}
func valid(_ x: Shared) -> Int { x.n }
"""
        report = self.scan(source.replace("\n", "\r\n").encode())
        self.assertEqual(report["stop"], "reduced target compiled")
        self.assertEqual([(r["line"], r["phase"]) for r in report["diagnostics"]],
                         [(3, "signatures"), (6, "bodies")])

    def test_boundaries(self):
        self.assertEqual(self.scan(b"func ok() {}")["stop"], "target compiled")
        self.assertEqual(self.scan(b"func bad(_ x: Missing) {}", 1)["stop"], "limit")
        self.assertEqual(self.scan(b"func a(_ x: Missing) {}; func b() {}")["stop"],
                         "ambiguous declaration")
        self.assertEqual(self.scan(b"import MissingModule")["stop"], "outside indexed declarations")


if __name__ == "__main__":
    unittest.main()
