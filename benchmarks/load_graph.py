"""How long it takes to load a graph with 1M edges from Parquet into CSR memory. CHORA-203 asks for under 150 ms."""

import json
import platform
import tempfile
import time
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

from chora import _engine, table


def cpu() -> str:
    try:
        return next(line.split(":")[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines() if line.startswith("model name"))
    except (OSError, StopIteration):
        return platform.processor()


def main() -> None:
    r = np.random.default_rng(1)
    t = pa.table({"source": r.integers(0, 100_000, 1_000_000), "target": r.integers(0, 100_000, 1_000_000), "weight": r.random(1_000_000)})
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "edges.parquet"
        pq.write_table(t, path)
        path.read_bytes()  # the file is in the page cache from here on
        times = []
        for _ in range(9):
            start = time.perf_counter()
            decoded = table.read(path, ["source", "target", "weight"])
            middle = time.perf_counter()
            graph = _engine.Graph(decoded, weight="weight")
            times.append((time.perf_counter() - start, middle - start))
    total, decode = sorted(times)[len(times) // 2]
    print(json.dumps({"edges": graph.edge_count, "nodes": graph.node_count, "median_ms": round(total * 1000, 1), "decode_ms": round(decode * 1000, 1),
                      "file": "cached", "cpu": cpu(), "arrow_threads": pa.cpu_count(), "limit_ms": 150, "passed": total < 0.15}))


if __name__ == "__main__":
    main()
