import json
from pathlib import Path

import pytest

from chora import field, model, schema, sketch

ROOT = Path(__file__).parents[2] / "examples/sketches"


def drawn(tmp_path, *elements, **more):
    path = tmp_path / "sketch.json"
    path.write_text(json.dumps({"schema": "chora.sketch-v1", "elements": [dict(zip(("id", "shape", "points", "text"), e, strict=False)) for e in elements], **more}))
    return sketch.read(path)


@pytest.mark.parametrize("name", ["bathtub", "epidemic_by_hand", "machine"])
def test_a_drawing_runs_and_conserves(name):
    reading = sketch.read(ROOT / f"{name}.json")
    document = reading["document"]
    schema.check("chora.model-v2", document)
    assert not [p for p in reading["problems"] if p["code"] not in ("sketch.guess",)]
    run = model.session(document)
    assert run.forward(500)["status"] == "OK"
    if name != "bathtub":
        assert sum(run.value(s) for s in document["stocks"]) == pytest.approx(sum(s["initial"] for s in document["stocks"].values()))
    else:
        assert run.value("water") == pytest.approx(40, abs=0.1)  # inflow 2 against 5 % outflow


def test_the_hand_drawn_epidemic_is_recognized():
    reading = sketch.read(ROOT / "epidemic_by_hand.json")
    assert {e["read_as"] for e in reading["elements"]} == {"stock", "label", "flow", "arrow head", "parameter"}
    assert {(f["from"], f["to"]) for f in reading["document"]["flows"].values()} == {("healthy", "ill"), ("ill", "immune")}


def test_a_field_solves():
    reading = sketch.read(ROOT / "chip_on_board.json")
    schema.check("chora.field-v1", reading["document"])
    out = field.solve(reading["document"])
    assert reading["problems"] == [] and out.report["status"] == "OK" and 30 < out.report["parts"]["chip"]["body_hottest_c"] < 500


def test_what_is_guessed_is_said(tmp_path):
    box = [[0, 0], [100, 60]]
    reading = drawn(tmp_path, ("a", "box", box), ("b", "line", [[100, 30], [220, 30]]), ("c", "text", [[900, 900]], "hello"))
    assert {(p.get("element"), p["code"]) for p in reading["problems"]} == {("a", "sketch.guess"), ("b", "sketch.guess"), ("b", "sketch.direction"), ("c", "sketch.unused")}
    broken = drawn(tmp_path, ("a", "box", box, "Tank = 5"), ("b", "arrow", [[100, 30], [220, 30]], "out = leak*Tank"))
    assert any(p["code"].startswith("model.") for p in broken["problems"]) and broken["document"]["flows"]["out"]["rate"] == "1[1/s]*(leak*tank)"


def test_an_arrow_head_gives_the_direction(tmp_path):
    a, b = ("a", "box", [[0, 0], [100, 60]], "A = 1"), ("b", "box", [[300, 0], [400, 60]], "B = 1")
    line, head = ("l", "stroke", [[100, 30], [200, 31], [300, 30]], "5%"), ("h", "stroke", [[112, 22], [101, 30], [112, 38]])
    assert drawn(tmp_path, a, b, line)["document"]["flows"]["a_to_b"]["from"] == "a"
    assert drawn(tmp_path, a, b, line, head)["document"]["flows"]["b_to_a"]["from"] == "b"
