"""Load the Swift fixture corpus extracted from the inline test programs."""
import json
from pathlib import Path

FIXTURE_DIR = Path(__file__).resolve().parent / "fixtures"


def fixture_path(name):
    return FIXTURE_DIR / (name + ".swift")


def load_s2_cases():
    expected = json.loads((FIXTURE_DIR / "expected.json").read_text())
    cases = {}
    for name, want in expected.items():
        cases[name] = (fixture_path(name).read_text(), want)
    return cases
