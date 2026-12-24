import json
import runpy
from pathlib import Path

HERE = Path(__file__).parents[2] / "tests/determinism"


def test_the_native_engine_gives_what_the_browser_is_compared_with():
    found = runpy.run_path(str(HERE / "browser.py"))["expected"]()
    assert json.loads(json.dumps(found)) == json.loads((HERE / "browser.json").read_text())
