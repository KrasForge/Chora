import json
import struct
from pathlib import Path

import pytest
from chora.canonical import sha256

U = 10000


def glb(size=(0.6, 2.0, 0.45)) -> bytes:
    """A box in glTF axes: x, y up, z towards the viewer."""
    w, h, d = size
    points = [(w * (i & 1), h * (i >> 1 & 1), d * (i >> 2 & 1)) for i in range(8)]
    faces = [0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6, 0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5]
    data = b"".join(struct.pack("<3f", *p) for p in points) + bytes(faces)
    doc = {
        "asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}],
        "accessors": [{"bufferView": 0, "componentType": 5126, "count": 8, "type": "VEC3"}, {"bufferView": 1, "componentType": 5121, "count": 36, "type": "SCALAR"}],
        "bufferViews": [{"buffer": 0, "byteLength": 96}, {"buffer": 0, "byteOffset": 96, "byteLength": 36}], "buffers": [{"byteLength": 132}],
    }  # fmt: skip
    text = json.dumps(doc).encode()
    text += b" " * (-len(text) % 4)
    body = struct.pack("<II", len(text), 0x4E4F534A) + text + struct.pack("<II", len(data), 0x004E4942) + data
    return struct.pack("<III", 0x46546C67, 2, 12 + len(body)) + body


# 12 m x 8 m hall: 200 drawing units are 10 m. Two racks leave a 1.20 m aisle between them.
PLAN = """<svg xmlns="http://www.w3.org/2000/svg"><rect x="0" y="0" width="240" height="160"/>
<line class="door exit" x1="240" y1="68" x2="240" y2="92"/><line class="door exit" x1="0" y1="68" x2="0" y2="92"/></svg>"""


def manifest(folder: Path, cabinet_y: float | None = 6.0, **changes) -> Path:
    """Writes the hall with an optional cabinet whose lower edge is at ``cabinet_y``."""
    folder.mkdir(parents=True, exist_ok=True)
    (folder / "plan.svg").write_text(PLAN)
    (folder / "cabinet.glb").write_bytes(glb())
    obstacles = [
        {"id": "rack-south", "floor": "L0", "box": [2.5, 2.0, 9.5, 3.4], "z": [0, 2]},
        {"id": "rack-north", "floor": "L0", "box": [2.5, 4.6, 9.5, 5.6], "z": [0, 2]},
    ]
    if cabinet_y is not None:
        obstacles.append({"id": "cabinet", "floor": "L0", "path": "cabinet.glb", "sha256": sha256(glb()), "at": [6, cabinet_y + 0.45, 0]})
    doc = {
        "schema": "chora.import-v1", "frame": {"crs": "ENU"},
        "floors": [{"id": "L0", "z": 0, "height": 3, "plan": {"path": "plan.svg", "sha256": sha256(PLAN), "kind": "svg", "at": [0, 8], "anchor": {"from": [0, 0], "to": [200, 0], "metres": 10}}}],
        "corridors": [{"id": "aisle", "floor": "L0", "a": [2.5, 4], "b": [9.5, 4], "width": 1.2}],
        "obstacles": obstacles, **changes,
    }  # fmt: skip
    path = folder / "manifest.json"
    path.write_text(json.dumps(doc))
    return path


def scenario(**changes) -> dict:
    doc = {
        "schema": "chora.scenario-v1", "seed": 7, "dt_us": 50000, "max_ticks": 4000, "body_radius": 2500,
        "profiles": [{"id": "adult", "radius": 2300, "speed_mm_s": 1300, "stair_speed_mm_s": 700}],
        "groups": [{"id": "staff", "profile": "adult", "floor": "L0", "count": 20, "zone": [[5000, 5000], [115000, 5000], [115000, 18000], [5000, 18000]]}],
        "assertions": {"min_clearance": {"value": "1.00", "unit": "m", "kind": "project"}, "max_evacuation": {"value": "60", "unit": "s", "kind": "project"}},
    }  # fmt: skip
    return doc | changes


@pytest.fixture
def workspace(tmp_path):
    manifest(tmp_path / "in", 3.4)  # the cabinet stands in the aisle and leaves 0.75 m
    (tmp_path / "scenario.json").write_text(json.dumps(scenario()))
    return tmp_path
