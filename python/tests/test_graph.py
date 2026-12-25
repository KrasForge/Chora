import json

import numpy as np
import pyarrow as pa
import pyarrow.ipc
import pyarrow.parquet as pq
import pytest

from chora import _engine, cli


@pytest.fixture
def edges(tmp_path):
    r = np.random.default_rng(1)
    source = r.integers(0, 500, 3000)
    t = pa.table({"source": source, "target": source // 25 * 25 + r.integers(0, 25, 3000), "weight": r.random(3000), "time": np.arange(3000)})
    pq.write_table(t, tmp_path / "edges.parquet")
    return tmp_path / "edges.parquet"


def run(capsys, *arguments):
    status = cli.main(["layout-graph", *map(str, arguments)])
    out = capsys.readouterr()
    return status, json.loads(out.out or out.err)


def test_the_canvas_file_holds_the_graph(edges, tmp_path, capsys):
    status, report = run(capsys, edges, "--out", tmp_path / "g.viewport")
    assert status == 0 and report["converged"] and report["components"] == report["clusters"] == 20
    sections = [("node.position", 500), ("node.size", 500), ("node.cluster", 500), ("edge.nodes", 3000)]
    assert _engine.check_viewport((tmp_path / "g.viewport").read_bytes()) == sections


def test_threads_do_not_matter_and_the_seed_does(edges, capsys):
    one, many, other = (run(capsys, edges, *a)[1]["position_sha256"] for a in (("--threads", 1), ("--threads", 7), ("--seed", 1)))
    assert one == many != other


def test_three_dimensions_go_into_a_table(edges, tmp_path, capsys):
    assert run(capsys, edges, "--dimensions", 3, "--out", tmp_path / "n.arrow")[0] == 0
    with pyarrow.ipc.open_file(tmp_path / "n.arrow") as f:
        t = f.read_all()
    assert t.column_names == ["id", "x", "y", "z", "cluster", "pagerank"] and t["id"].to_pylist() == list(range(500))
    assert abs(sum(t["pagerank"].to_pylist()) - 1) < 1e-12
    status, report = run(capsys, edges, "--dimensions", 3, "--out", tmp_path / "n.viewport")
    assert status == 2 and report["error"] == "viewport.dimensions"


def test_filters(edges, capsys):
    assert run(capsys, edges, "--filter", "time >= 100 and time < 400")[1]["edges"] == 300
    for bad in ("__import__('os')", "weight", "nothing > 1"):
        assert run(capsys, edges, "--filter", bad)[0] == 2


def test_running_out_of_iterations_is_said(edges, capsys):
    status, report = run(capsys, edges, "--iterations", 2)
    assert status == 1 and not report["converged"] and report["iterations"] == 2


def test_the_other_kernels_from_python():
    path = _engine.Graph(pa.table({"source": [0, 1, 2], "target": [1, 2, 3], "weight": [5.0, 2.0, 4.0]}), weight="weight")
    nodes, cut = path.cuts()
    assert nodes.tolist() == [1, 2] and cut.tolist() == [0, 1, 2]
    weight, least = path.min_cut(0, 3)
    assert weight == 2 and least.tolist() == [1]
    amount, residual = path.spread([8.0, 0, 0, 0], 0.5, 3)
    assert abs(amount.sum() - 8) < 1e-12 and residual < 1e-12
    assert path.contagion([1.0, 1, 9, 9], [0])[2] == 2
    assert path.epidemic([0], 1.0, 0.0, 3)[0].tolist() == [0, 1, 2, 3]
    live = _engine.EditedGraph(path)
    live.remove(live.add(3, 0))
    live.remove(1)
    assert live.graph().pairs().tolist() == [[0, 1], [2, 3]]


def test_personalized_pagerank_and_subgraph_from_python():
    r = np.random.default_rng(42)
    n, m = 400, 2000
    src = r.integers(0, n, m)
    dst = r.integers(0, n, m)
    w = r.uniform(0.5, 5.0, m)
    g = _engine.Graph(pa.table({"source": src, "target": dst, "weight": w}), weight="weight")

    # Bit-identical across 1 vs 8 threads.
    seeds = np.zeros(g.node_count, dtype=np.float64)
    seeds[0], seeds[11], seeds[100] = 3.0, 1.5, 0.5
    ppr1 = g.personalized_pagerank(seeds.tolist(), alpha=0.85, tol=1e-7, max_iter=200, threads=1)
    ppr8 = g.personalized_pagerank(seeds.tolist(), alpha=0.85, tol=1e-7, max_iter=200, threads=8)
    assert ppr1.tobytes() == ppr8.tobytes()
    assert abs(float(ppr1.sum()) - 1.0) < 1e-12

    # Uniform seed_weights matches pagerank within 1e-12.
    pr = g.pagerank(0.85)
    ppr_uniform = g.personalized_pagerank([1.0] * g.node_count, alpha=0.85, tol=1e-12, max_iter=200, threads=8)
    assert float(np.abs(ppr_uniform - pr).max()) < 1e-12
    assert float(np.abs(ppr_uniform - pr).sum()) < 1e-12

    # Subgraph extraction by scores and by node list.
    sub_by_scores, orig_nodes, orig_edges = g.extract_subgraph(ppr1.tolist(), 25)
    assert sub_by_scores.node_count == 25 and len(orig_nodes) == 25 and len(orig_edges) == sub_by_scores.edge_count
    sub_by_nodes, orig_nodes2, orig_edges2 = g.extract_subgraph(orig_nodes.tolist()[::-1])
    assert orig_nodes.tolist() == orig_nodes2.tolist()
    assert orig_edges.tolist() == orig_edges2.tolist()
    assert sub_by_scores.pairs().tolist() == sub_by_nodes.pairs().tolist()

    # String-ID subgraph preserves names, edges, and weights.
    named = _engine.Graph(pa.table({"source": ["a", "b", "c", "b"], "target": ["b", "c", "a", "d"], "weight": [2.0, 3.0, 4.0, 9.0]}), weight="weight")
    sub, onodes, oedges = named.extract_subgraph([2, 0, 1])
    assert sub.node_ids() == ["a", "b", "c"]
    assert onodes.tolist() == [0, 1, 2]
    assert sub.edge_count == 3 and len(oedges) == 3

    # Invalid inputs rejected cleanly.
    with pytest.raises(_engine.EngineError, match="graph.seed"):
        named.personalized_pagerank([-1.0, 1.0, 0.0, 0.0])
    with pytest.raises(_engine.EngineError, match="graph.seed"):
        named.personalized_pagerank([0.0, 0.0, 0.0, 0.0])
    with pytest.raises(_engine.EngineError, match="graph.damping"):
        named.personalized_pagerank([1.0, 0.0, 0.0, 0.0], alpha=1.0)
    with pytest.raises(_engine.EngineError, match="graph.tolerance"):
        named.personalized_pagerank([1.0, 0.0, 0.0, 0.0], tol=0.0)
