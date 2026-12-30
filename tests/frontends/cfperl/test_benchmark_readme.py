"""Test README updates without timing a search or requiring other tools."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "bench"))
import cfperl_readme as bench


def result(cpu):
    return dict(cpu=cpu, system="Linux arm64", date="2026-01-01",
                logical_cpus=8, load_1m=[1, 2], corpus=bench.SHA,
                versions=dict.fromkeys(bench.TOOLS, "version"),
                jobs=bench.JOBS, runs=bench.RUNS,
                rows=[dict(pattern=p, matches=1,
                           ns={name: [1000000] * bench.RUNS for name in bench.TOOLS})
                      for p in bench.PATTERNS])


class BenchmarkReadme(unittest.TestCase):
    doc = f"intro\n{bench.BEGIN}\nold\n{bench.END}\nfooter"

    def test_merge_and_refresh(self):
        records = {"two": result("Second"), "one": result("First")}
        doc = bench.render(self.doc, records)
        self.assertLess(doc.index("First"), doc.index("Second"))
        self.assertEqual(doc, bench.render(doc, records))
        records["one"] = result("Updated")
        records["one"]["load_1m"] = [12, 3]
        updated = bench.render(doc, records)
        self.assertTrue(updated.startswith("intro\n"))
        self.assertTrue(updated.endswith("\nfooter"))
        self.assertNotIn("First", updated)
        self.assertIn("Updated", updated)
        self.assertEqual(updated.count("Second"), 1)
        self.assertEqual(updated.count("High system load"), 1)

    def test_refuse_ambiguous_or_incompatible_results(self):
        records = {"one": result("First"), "two": result("Second")}
        for doc in ("no markers", self.doc * 2, bench.END + bench.BEGIN):
            with self.assertRaises(SystemExit):
                bench.render(doc, records)
        records["two"]["rows"][0]["matches"] = 2
        with self.assertRaises(SystemExit):
            bench.render(self.doc, records)
        records["two"] = result("Second")
        records["two"]["rows"][0]["ns"]["CFgrep"].pop()
        with self.assertRaises(SystemExit):
            bench.render(self.doc, records)


if __name__ == "__main__":
    unittest.main()
