"""Pictures are the same bytes everywhere. New ones: `python tests/golden/draw.py tests/golden`, then look at them."""

import importlib.util
from pathlib import Path

import numpy as np
import pytest
from test_mcp import needs_egl

from chora import _engine, pictures
from chora.errors import ChoraError

GOLDEN = Path(__file__).parents[2] / "tests/golden"


@needs_egl
def test_golden_pictures(tmp_path):
    spec = importlib.util.spec_from_file_location("golden_draw", GOLDEN / "draw.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    drawn = module.draw()
    assert {p.stem for p in GOLDEN.glob("*.png")} == set(drawn)
    different = [n for n, png in drawn.items() if png != (GOLDEN / f"{n}.png").read_bytes()]
    assert not different


def test_a_period_is_counted():
    ticks = np.arange(120)
    assert [pictures._periods((ticks % n).astype(float) + 1) for n in (1, 2, 3, 8, 9)] == [1, 2, 3, 8, 0]


@needs_egl
@pytest.mark.parametrize("values", [[np.nan] * 4, [1e308, -1e308, 0, 0], [5, 5, 5, 5], [0, np.inf, 1, 2]])
def test_odd_numbers_are_drawn_or_refused(values):
    x, y = np.arange(4.0), np.array(values, float)
    try:
        assert _engine.draw_chart(300, 200, "odd \x00 title ü", [("x", "y", x, y, True, [], 3)])[0][:4] == b"\x89PNG"
    except _engine.EngineError as exc:
        assert exc.args[0] == "render.range"


def test_arrays_that_do_not_fit_are_refused():
    position, edges = np.zeros((3, 2), "f4"), np.array([[0, 3]], np.uint32)
    for arguments in ({"edges": edges}, {"edges": edges[:, :1]}, {"edges": edges, "focus": 0}, {"edges": edges, "cluster": np.array([0, 0, 9], np.uint32)}):
        with pytest.raises(_engine.EngineError, match="render"):
            _engine.draw_graph(300, 200, "", position, **arguments)
    with pytest.raises(ChoraError):
        pictures.of_viewport(_engine.write_viewport("field", 0, "", [("field.value", np.zeros(4, "f4")), ("field.size", np.array([2, 2], np.uint32))]), "auto", "", 300, 200)
