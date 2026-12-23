"""Layout of a graph with 100,000 nodes and 400,000 edges. CHORA-207 asks for under 1.8 s without a GPU and
under 350 MB of memory. The graph is made from a seed: groups of 100 nodes, 20 groups to a region."""

import json
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
from load_graph import cpu

CHILD = """
import json, sys
from pathlib import Path
from chora import _engine, table
import time
edges = table.read(Path(sys.argv[1]), ["source", "target"])
graph = _engine.Graph(edges)
times = []
for _ in range(3):
    start = time.perf_counter()
    laid = graph.layout(threads=3)
    times.append(time.perf_counter() - start)
peak = next(int(l.split()[1]) for l in open("/proc/self/status") if l.startswith("VmHWM")) / 1024
print(json.dumps({"nodes": graph.node_count, "edges": graph.edge_count, "median_s": round(sorted(times)[1], 2), "converged": laid["converged"], "iterations": laid["iterations"], "peak_mb": round(peak)}))
"""


def synthetic(nodes: int = 100_000, edges: int = 400_000, seed: int = 1) -> pa.Table:
    r = np.random.default_rng(seed)
    source, kind, near = r.integers(0, nodes, edges), r.random(edges), r.integers(0, 100, edges)
    group = source // 100
    region = (group // 20 * 20 + r.integers(0, 20, edges)) * 100 + near
    target = np.where(kind < 0.8, group * 100 + near, np.where(kind < 0.97, region % nodes, r.integers(0, nodes, edges)))
    return pa.table({"source": source, "target": target})


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "edges.parquet"
        pq.write_table(synthetic(), path)
        done = subprocess.run([sys.executable, "-c", CHILD, str(path)], capture_output=True, text=True, check=True)
    out = json.loads(done.stdout)
    print(json.dumps(out | {"threads": 3, "gpu": False, "cpu": cpu(), "limit_s": 1.8, "limit_mb": 350, "passed": out["median_s"] < 1.8 and out["peak_mb"] < 350 and out["converged"]}))


if __name__ == "__main__":
    main()
