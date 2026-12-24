"""What the browser's module must reproduce. `python tests/determinism/browser.py` prints it; test_browser.py
compares the native engine with browser.json, web/test/kernel.test.js the WebAssembly module."""

import json
from pathlib import Path
from typing import Any

import pyarrow as pa

from chora import _engine, model
from chora.canonical import loads, sha256

ROOT = Path(__file__).resolve().parents[2]


def expected() -> dict[str, Any]:
    runs = []
    for name in ("coupled_tanks", "hares_and_lynxes", "lending_cascade", "logistic_map"):
        document = loads((ROOT / f"examples/models/{name}.json").read_text())
        for seed in (1, 2, 5):
            run = model.session(document, seed=seed)
            status = run.forward(document["ticks"])["status"]
            runs.append({"model": name, "seed": seed, "tick": run.tick, "status": status, "state_sha256": run.state_sha256})
    pairs = [(i, (i * i + 1) % 300) for i in range(300)] + [(i, (i + 1) % 300) for i in range(300)]
    pairs = [p for p in pairs if p[0] != p[1]]
    graph = _engine.Graph(pa.table({"source": [p[0] for p in pairs], "target": [p[1] for p in pairs]}))
    near = sorted({0} | {b for a, b in pairs if a == 0} | {a for a, b in pairs if b == 0})
    layout = {"nodes": 300, "pairs": pairs, "position_sha256": sha256(graph.layout()["position"].tobytes()), "clusters": graph.communities()[1], "near": near}
    sketches = {p.stem: json.loads(_engine.read_sketch(p.read_text())) for p in sorted((ROOT / "examples/sketches").glob("*.json"))}
    return {"engine": _engine.version(), "runs": runs, "layout": layout, "sketches": sketches}


if __name__ == "__main__":
    print(json.dumps(expected(), separators=(",", ":"), ensure_ascii=False))
