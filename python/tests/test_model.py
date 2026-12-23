import json
from pathlib import Path

import numpy as np
import pyarrow as pa
import pytest

from chora import model
from chora.canonical import loads
from chora.errors import ChoraError

MODELS = sorted((Path(__file__).parents[2] / "examples/models").glob("*.json"))


def example(name):
    return loads((MODELS[0].parent / f"{name}.json").read_text())


@pytest.mark.parametrize("path", MODELS, ids=lambda p: p.stem)
def test_examples_are_sound(path):
    report = model.validate(loads(path.read_text()))
    assert report["start"]["status"] == "OK" and report["warnings"] == []


def test_schema_and_engine_know_the_same_fields():
    """A field that only one of them knows would be refused or, worse, ignored."""
    properties = json.loads((MODELS[0].parents[2] / "schemas/chora.model-v2.json").read_text())["properties"]
    source = (MODELS[0].parents[2] / "src/dynamics/model.cpp").read_text()
    known = source.split('onlyKeys(d_, "model", {')[1].split("}")[0]
    assert {k.strip().strip('"') for k in known.split(",")} == set(properties)


def test_a_run_repeats_rewinds_and_forks():
    doc = example("coupled_tanks")
    a, b = model.session(doc, seed=5), model.session(doc, seed=5)
    a.forward(600), b.forward(300)
    middle = b.state_sha256
    b.forward(600)
    assert a.state_sha256 == b.state_sha256 and a.state_xxh64 == b.state_xxh64
    b.rewind(300)
    assert b.state_sha256 == middle and b.tick == 300
    calm = b.fork(300, seed=5, clamps=[("rain", 0, 600)])
    b.forward(600), calm.forward(600)
    assert b.state_sha256 == a.state_sha256 != calm.state_sha256


def test_trace_is_a_table():
    s = model.session(example("lending_cascade"), seed=3)
    s.forward(50)
    t = pa.table(s.trace(["price", "debt[2]", "collateral"]))
    assert t.column_names[:3] == ["tick", "price", "debt[2]"] and t.num_columns == 3 + 16 and t.num_rows == s.tick + 1
    assert t["price"][-1].as_py() == s.value("price") and np.isfinite(t["price"].to_numpy()).all()


def test_refusals_carry_a_code():
    doc = example("coupled_tanks")
    for change, code in [({"dt": 0}, "schema.invalid"), ({"stocks": {"upper": {"initial": 1}, "lower": {"initial": 1}}}, "model.unit"), ({"watts": 1}, "schema.invalid")]:
        with pytest.raises(ChoraError) as e:
            model.validate(doc | change)
        assert e.value.code == code
    with pytest.raises(ChoraError, match=r"model\.name"):
        model.session(doc, clamps=[("sun", 0, 1)])
