import gc
import random

import duckdb
import numpy as np
import pyarrow as pa
import pyarrow.ipc
import pyarrow.parquet as pq
import pytest

from chora import _engine, schema, table
from chora.canonical import digest, dumps, loads
from chora.errors import ChoraError


def edges(n=1000, nodes=100):
    r = np.random.default_rng(1)
    return pa.table({"source": r.integers(0, nodes, n), "target": r.integers(0, nodes, n), "weight": r.random(n)})


def test_the_engine_reads_and_returns_buffers_in_place():
    t = edges()
    assert _engine.column_address(t, "weight") == t["weight"].chunk(0).buffers()[1].address
    g = _engine.Graph(t, weight="weight")
    out = pa.table(g.edges())
    view = g.edges()["target"]
    assert out["target"].chunk(0).buffers()[1].address == view.__array_interface__["data"][0]
    assert not view.flags.writeable and not view.flags.owndata


def test_buffers_outlive_their_table():
    g = _engine.Graph(edges(), weight="weight")
    view, out, expected = g.edges()["weight"], pa.table(g.edges()), g.edges()["weight"].copy()
    ids = g.node_ids()
    del g
    gc.collect()
    junk = [np.ones(1000) for _ in range(100)]  # would reuse freed memory
    assert (view == expected).all() and (out["weight"].to_numpy() == expected).all() and ids[0] == 0 and junk


def test_duckdb_and_numpy_read_the_graph():
    t = edges()
    columns = _engine.Graph(t).edges()
    with duckdb.connect() as db:
        db.register("graph", pa.table(columns))
        assert db.execute("select count(*), sum(target) from graph").fetchall() == [(1000, int(np.sum(t["target"].to_numpy())))]
    assert columns["row"].dtype == np.uint32 and len(columns) == 1000


@pytest.mark.parametrize("ids", [pa.int64(), pa.int32(), pa.string(), pa.large_string(), pa.dictionary(pa.int32(), pa.string())])
def test_graph_from_files(tmp_path, ids):
    t = edges()
    text = pa.types.is_dictionary(ids) or not pa.types.is_integer(ids)
    for i, name in enumerate(("source", "target")):
        c = t[name]
        if text:
            c = pa.chunked_array([[f"n{v:03}" for v in c.to_pylist()]])
        t = t.set_column(i, name, c.cast(ids))
    pq.write_table(t, tmp_path / "e.parquet", row_group_size=300)
    table.write(tmp_path / "e.arrow", t if not pa.types.is_dictionary(ids) else table.prepare(t))
    plain = _engine.Graph(edges())
    for name in ("e.parquet", "e.arrow"):
        g = _engine.Graph(table.read(tmp_path / name, ["source", "target"]))
        assert (g.offsets() == plain.offsets()).all() and (g.edges()["target"] == plain.edges()["target"]).all()
        assert g.node_ids()[7] == ("n007" if text else 7)


def test_order_of_the_table_does_not_matter():
    t = edges()
    shuffled = t.take(np.random.default_rng(2).permutation(1000))
    a, b = _engine.Graph(t), _engine.Graph(shuffled)
    assert (a.edges()["target"] == b.edges()["target"]).all() and (a.offsets() == b.offsets()).all()


def test_refusals(tmp_path):
    def code(call):
        with pytest.raises(ValueError) as e:
            call()
        return e.value.args[0] if isinstance(e.value, _engine.EngineError) else e.value.code

    (tmp_path / "x").write_bytes(b"hello world")
    assert code(lambda: table.read(tmp_path / "x")) == "table.format"
    assert code(lambda: table.read(tmp_path / "none")) == "file.missing"
    pq.write_table(edges(), tmp_path / "e.parquet")
    assert code(lambda: table.read(tmp_path / "e.parquet", ["from"])) == "table.columns"
    assert code(lambda: _engine.Graph(pa.table({"source": [1, None], "target": [1, 2]}))) == "graph.null"
    assert code(lambda: _engine.Graph(pa.table({"source": [1.5], "target": [2.5]}))) == "graph.id"
    assert code(lambda: _engine.Graph(pa.table({"source": [[1]], "target": [2]}))) == "arrow.type"
    assert code(lambda: _engine.Graph(5)) == "arrow.invalid"


def test_no_single_large_column_gets_past_the_limit(tmp_path, monkeypatch):
    pq.write_table(edges(), tmp_path / "e.parquet")
    monkeypatch.setattr(table, "MAX_BYTES", 10_000)
    with pytest.raises(ChoraError, match=r"table\.size"):
        table.read(tmp_path / "e.parquet")


@pytest.mark.parametrize("kind", ["parquet", "arrow"])
def test_damaged_files_are_refused(tmp_path, kind):
    t = edges(200).append_column("name", pa.array([f"node {i}" for i in range(200)]))
    path = tmp_path / f"good.{kind}"
    if kind == "parquet":
        pq.write_table(t, path)
    else:
        table.write(path, t)
    good, r, refused = path.read_bytes(), random.Random(3), 0
    bad = tmp_path / "bad"
    for _ in range(1500):
        data = bytearray(good)
        for _ in range(r.randint(1, 8)):
            data[r.randrange(8, len(data))] = r.randrange(256)
        bad.write_bytes(data[: r.randrange(len(data))] if r.random() < 0.2 else data)
        try:
            _engine.Graph(table.read(bad, ["source", "target"]))
        except ChoraError:
            refused += 1
        except _engine.EngineError:
            refused += 1
    assert refused > 100


def test_viewport_matches_its_schema():
    xy = np.array([[0, 0], [1, 1]], np.float32)
    data = _engine.write_viewport("graph", 3, "0123456789abcdef", [("node.position", xy), ("edge.nodes", np.array([[0, 1]], np.uint32))])
    header = loads(data[16 : 16 + int.from_bytes(data[8:12], "little")])
    schema.check("chora.viewport-v1", header)
    assert _engine.check_viewport(data) == [("node.position", 2), ("edge.nodes", 1)]
    with pytest.raises(_engine.EngineError, match=r"viewport\.edge"):
        _engine.write_viewport("graph", 0, "", [("edge.nodes", np.array([[0, 1]], np.uint32))])


def test_canonical_numbers():
    assert dumps({"b": 1.0, "a": [0.1, 1e300, -0.0, 5]}) == '{"a":[0.1,1e+300,0,5],"b":1}'
    assert digest({"x": 2.0}) == digest({"x": 2}) and loads('{"x": 2.50}') == {"x": 2.5}
    for bad in ('{"a":1,"a":2}', "[NaN]", "[1e999]", "[", str(2**60)):
        with pytest.raises(ChoraError):
            loads(bad)
