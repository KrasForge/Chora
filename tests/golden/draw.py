"""Draws the reference pictures. `python tests/golden/draw.py FOLDER` writes them; the test compares every byte."""

import json
import shutil
import sys
import tempfile
from pathlib import Path

import numpy as np
import pyarrow as pa

from chora import service, table
from chora.workspace import ARTIFACTS, Workspace

ROOT = Path(__file__).resolve().parents[2]


def edges(path: Path) -> None:
    """Four rings of 40 nodes with chords, joined by three bridges."""
    ring = [(40 * c + i, 40 * c + (i + step) % 40) for c in range(4) for step in (1, 7) for i in range(40)]
    pairs = np.array([*ring, (0, 40), (45, 80), (85, 120)], np.int64)
    table.write(path, pa.table({"source": pairs[:, 0], "target": pairs[:, 1]}))


def draw() -> dict[str, bytes]:
    with tempfile.TemporaryDirectory() as tmp:
        shutil.copytree(ROOT / "examples", Path(tmp) / "examples")
        edges(Path(tmp) / "edges.arrow")
        ws = Workspace(Path(tmp))

        def look(uri: str, preset: str, tick: int | None = None) -> bytes:
            answer = json.loads(service.render_frame(ws, uri, tick, preset))
            return (ws.path(ARTIFACTS) / answer["image"].removeprefix("artifact://")).read_bytes()

        def solved(name: str) -> str:
            return json.loads(service.solve_field(ws, f"examples/fields/{name}.json"))["grid"]

        graph = json.loads(service.layout_graph(ws, "edges.arrow"))["canvas"]
        return {
            "heat": look(solved("cooled_board"), "slice-y"),
            "sound": look(solved("pipe"), "slice"),
            "cascade": look("examples/models/lending_cascade.json#seed=2", "timeline:oracle,pool_eth,liquidator_usd"),
            "limit_cycle": look("examples/models/hares_and_lynxes.json", "phase:hares,lynxes"),
            "bifurcation": look("examples/models/logistic_map.json", "bifurcation:growth=2.8..4,share"),
            "graph": look(graph, "graph"),
        }


if __name__ == "__main__":
    for name, png in draw().items():
        (Path(sys.argv[1]) / f"{name}.png").write_bytes(png)
