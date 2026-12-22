"""Builds a scene bundle from an import manifest. Every file is pinned by SHA-256, map layers by
snapshot ID as well, and nothing is fetched: the same inputs give the same scene digest offline."""

import io
import json
import math
from pathlib import Path
from typing import Any

import numpy as np

from chora import _engine, native, schema
from chora.bundle import SceneBundle, read_file
from chora.canonical import loads, sha256
from chora.errors import ChoraError
from chora.native import call
from chora.units import GRID

_EXIT = {True: "exit", False: "door"}


def _u(metres: float) -> int:
    if not math.isfinite(metres) or abs(metres) > 2e4:
        raise ChoraError("manifest.range", "a length is not finite or beyond 20 km")
    return math.floor(metres * GRID + 0.5)


def _pt(p: list[float]) -> list[int]:
    return [_u(p[0]), _u(p[1])]


def _cross(o: list[int], a: list[int], b: list[int]) -> int:
    return (a[0] - o[0]) * (b[1] - o[1]) - (a[1] - o[1]) * (b[0] - o[0])


def hull(points: list[list[int]]) -> list[list[int]]:
    """Convex hull, counter-clockwise from the lowest-left point."""
    pts = sorted({(p[0], p[1]) for p in points})
    halves = []
    for run in (pts, pts[::-1]):
        half: list[Any] = []
        for p in run:
            while len(half) >= 2 and _cross(half[-2], half[-1], p) <= 0:
                half.pop()
            half.append(p)
        halves.append(half[:-1])
    return [list(p) for p in halves[0] + halves[1]]


class _Files:
    def __init__(self, base: Path):
        self.base = base.resolve()

    def read(self, spec: dict[str, Any]) -> bytes:
        path = (self.base / spec["path"]).resolve()
        if not path.is_relative_to(self.base):
            raise ChoraError("manifest.path", f"{spec['path']} lies outside the manifest's folder")
        data = read_file(path)
        actual = sha256(data)
        if "sha256" not in spec:
            raise ChoraError("source.unpinned", f"{spec['path']} needs \"sha256\": \"{actual}\" in the manifest")
        if spec["sha256"] != actual:
            raise ChoraError("source.digest", f"{spec['path']} has digest {actual[:16]}…, not the pinned one")
        return data


def _frame(spec: dict[str, Any]) -> tuple[dict[str, Any], tuple[float, float, float], str]:
    crs = spec["crs"]
    if crs == "ENU":
        return {"crs": crs}, (0.0, 0.0, 0.0), crs
    names = ("lat", "lon", "height") if crs == "EPSG:4326" else ("easting", "northing", "height")
    if any(n not in spec for n in names):
        raise ChoraError("crs.unanchored", f"a {crs} frame needs {', '.join(names)}")
    a, b, h = (float(spec[n]) for n in names)
    if not all(map(math.isfinite, (a, b, h))):
        raise ChoraError("crs.not_finite", "the frame's origin is not finite")
    scale = 10**9 if crs == "EPSG:4326" else GRID
    origin = {names[0]: round(a * scale), names[1]: round(b * scale), "height": round(h * GRID)}
    return {"crs": crs, "origin": origin}, (a, b, h), crs


def _plan(floor: dict[str, Any], spec: dict[str, Any], data: bytes) -> tuple[dict[str, Any], dict[str, Any]]:
    if "anchor" not in spec:
        raise ChoraError("scale.unanchored", f"{spec['path']} needs a scale anchor")
    a = spec["anchor"]
    anchor = (*map(float, a["from"]), *map(float, a["to"]), float(a["metres"]))
    x, y = map(float, spec.get("at", [0, 0]))
    if spec["kind"] == "svg":
        try:
            drawing = data.decode("utf-8")
        except UnicodeDecodeError:
            raise ChoraError("plan.unsupported", "the drawing is not UTF-8") from None
        plan = json.loads(call(_engine.svg_plan, drawing, anchor, x, y))
    else:
        from PIL import Image, UnidentifiedImageError

        if not data.startswith(b"\x89PNG"):  # lossy decoders differ between versions
            raise ChoraError("sketch.format", "sketches must be PNG files")
        try:
            image = Image.open(io.BytesIO(data), formats=["PNG"])
            if max(image.size) > 4096:
                raise ChoraError("sketch.size", "sketch must be at most 4096 pixels a side")
            image = image.convert("RGB")
        except (UnidentifiedImageError, OSError, SyntaxError) as exc:
            raise ChoraError("sketch.format", "the PNG cannot be read") from exc
        pixels = np.frombuffer(image.tobytes(), np.uint8)
        plan = json.loads(call(_engine.sketch_plan, pixels, *image.size, 3, float(spec.get("grid_px", 10)), anchor, x, y))
    record = {"kind": spec["kind"], "sha256": sha256(data)}
    record["scale_anchor"] = {"from_milli": [round(v * 1000) for v in a["from"]], "to_milli": [round(v * 1000) for v in a["to"]], "length": _u(a["metres"])}
    return plan, record


def _drawn_floor(floor: dict[str, Any], spec: dict[str, Any], plan: dict[str, Any], scene: dict[str, Any]) -> list[list[int]]:
    height, names = _u(floor["height"]), []
    for (ax, ay), (bx, by) in plan["walls"]:
        names.append(f"wall:{floor['id']}:{ax}_{ay}_{bx}_{by}")
        scene["walls"].append({"id": names[-1], "floor": floor["id"], "a": [ax, ay], "b": [bx, by], "thickness": _u(spec.get("wall_thickness", 0.2)), "height": height})
    for d in plan["doors"]:
        (ax, ay), (bx, by) = plan["walls"][d["wall"]]
        t = d["offset"] / math.hypot(bx - ax, by - ay)
        ident = f"{_EXIT[d['exit']]}:{floor['id']}:{round(ax + t * (bx - ax))}_{round(ay + t * (by - ay))}"
        state = spec.get("door_states", {}).get(ident, "closed")
        scene["doors"].append({"id": ident, "wall": names[d["wall"]], "offset": d["offset"], "width": d["width"], "height": min(height, _u(spec.get("door_height", 2.1))), "state": state, "exit": d["exit"]})
    unknown = set(spec.get("door_states", {})) - {d["id"] for d in scene["doors"]}
    if unknown:
        raise ChoraError("manifest.door", f"door_states names unknown door '{min(unknown)}'")
    return plan["outline"]


def _written_floor(floor: dict[str, Any], scene: dict[str, Any]) -> list[list[int]]:
    for w in floor.get("walls", []):
        scene["walls"].append({"id": w["id"], "floor": floor["id"], "a": _pt(w["a"]), "b": _pt(w["b"]), "thickness": _u(w.get("thickness", 0.2)), "height": _u(w.get("height", floor["height"]))})
    for d in floor.get("doors", []):
        scene["doors"].append({"id": d["id"], "wall": d["wall"], "offset": _u(d["offset"]), "width": _u(d["width"]), "height": _u(d.get("height", 2.1)), "state": d.get("state", "closed"), "exit": d.get("exit", False)})
    return [_pt(p) for p in floor["outline"]]


def _obstacle(o: dict[str, Any], z: int, files: _Files, geometry: dict[str, str], sources: list[dict[str, Any]]) -> dict[str, Any]:
    if "box" in o:
        x0, y0, x1, y1 = map(_u, o["box"])
        lo, hi = map(_u, o["z"])
        return {"id": o["id"], "floor": o["floor"], "footprint": hull([[x0, y0], [x1, y0], [x1, y1], [x0, y1]]), "z0": z + lo, "z1": z + hi}
    data = files.read(o)
    x, y, up = map(float, o["at"])
    at, yaw = (x, y, up + z / GRID), float(o.get("yaw_deg", 0))
    suffix = Path(o["path"]).suffix.lower()
    if suffix in (".glb", ".gltf"):
        mesh, record = call(_engine.gltf_mesh, np.frombuffer(data, np.uint8), at, yaw), {"kind": "gltf"}
    elif suffix in (".step", ".stp"):
        from chora.ingest.step import tessellate

        v, t, how = tessellate(data)
        mesh, record = call(_engine.place_mesh, v, t, at, yaw), {"kind": "step", **{k: how[k] for k in ("kernel", "tolerance", "angle_mrad", "unit")}}
    else:
        raise ChoraError("source.format", f"{o['path']}: obstacles must be .glb, .gltf, .step or .stp")
    name = sha256(mesh)
    geometry[name] = mesh
    sources.append({"id": f"source:{o['id']}", "sha256": sha256(data), "mesh_sha256": name, **record})
    v = json.loads(mesh)["v"]
    heights = v[2::3]
    if min(heights) == max(heights):
        raise ChoraError("mesh.invalid", f"obstacle '{o['id']}' has no height")
    return {"id": o["id"], "floor": o["floor"], "footprint": hull([[a, b] for a, b in zip(v[0::3], v[1::3], strict=True)]), "z0": min(heights), "z1": max(heights), "mesh": name}


def build(manifest_path: Path) -> SceneBundle:
    m = loads(read_file(manifest_path), floats=True)
    schema.check("chora.import-v1", m)
    files = _Files(manifest_path.parent)
    frame, origin, crs = _frame(m["frame"])
    scene: dict[str, Any] = {"schema": "chora.scene-v1", "frame": frame, "sources": [], "floors": [], "walls": [], "doors": []}
    geometry: dict[str, str] = {}
    levels = {}
    for f in m["floors"]:
        levels[f["id"]] = _u(f["z"])
        if "plan" in f:
            plan, record = _plan(f, f["plan"], files.read(f["plan"]))
            scene["sources"].append({"id": f"source:{f['id']}", **record})
            outline = _drawn_floor(f, f["plan"], plan, scene)
        else:
            outline = _written_floor(f, scene)
        scene["floors"].append({"id": f["id"], "z": _u(f["z"]), "height": _u(f["height"]), "outline": outline})
    scene["stairs"] = [{"id": s["id"], "from_floor": s["from_floor"], "to_floor": s["to_floor"], "from": _pt(s["from"]), "to": _pt(s["to"]), "width": _u(s["width"]), "length": _u(s["length"]), "blocked": s.get("blocked", False)} for s in m.get("stairs", [])]
    scene["corridors"] = [{"id": c["id"], "floor": c["floor"], "a": _pt(c["a"]), "b": _pt(c["b"]), "width": _u(c["width"])} for c in m.get("corridors", [])]
    scene["obstacles"] = []
    for o in m.get("obstacles", []):
        if o["floor"] not in levels:
            raise ChoraError("manifest.floor", f"obstacle '{o['id']}' is on unknown floor '{o['floor']}'")
        scene["obstacles"].append(_obstacle(o, levels[o["floor"]], files, geometry, scene["sources"]))
    scene["buildings"], scene["terrain"] = [], []
    for kind in ("buildings", "terrain"):
        for n, layer in enumerate(m.get(kind, [])):
            from chora.ingest import geoparquet

            data = files.read(layer)
            record = {"id": f"source:{kind}:{n}", "kind": "geoparquet", "sha256": sha256(data), "snapshot_id": layer["snapshot_id"]}
            if kind == "buildings":
                rows, record["crs"] = geoparquet.buildings(data, layer, origin, crs)
                scene["buildings"] += rows
            else:
                mesh, name, record["crs"] = geoparquet.terrain(data, layer, origin, crs)
                geometry[name] = mesh
                record["mesh_sha256"] = name
                scene["terrain"].append({"mesh": name})
            scene["sources"].append(record)
    return seal(scene, geometry)


def seal(scene: dict[str, Any], geometry: dict[str, str]) -> SceneBundle:
    """Sorts every list by ID, so that the order of the input does not reach the digest."""
    for key, value in scene.items():
        if isinstance(value, list) and key != "terrain":
            scene[key] = sorted(value, key=lambda e: e["id"])
    scene["terrain"] = sorted(scene.get("terrain", []), key=lambda e: e["mesh"])
    bundle = SceneBundle(scene, geometry)
    native.check_scene(bundle)
    return bundle


def edit(bundle: SceneBundle, changes: list[dict[str, Any]]) -> SceneBundle:
    """A new revision with obstacles moved or removed. The given bundle stays as it is."""
    scene = loads(bundle.scene_json)
    geometry = dict(bundle.geometry)
    by_id = {o["id"]: o for o in scene["obstacles"]}
    for c in changes:
        o = by_id.get(c["id"])
        if o is None:
            raise ChoraError("edit.unknown", f"no obstacle '{c['id']}'")
        if c["op"] == "remove":
            scene["obstacles"].remove(by_id.pop(c["id"]))
            continue
        dx, dy = _pt(c["by"])
        o["footprint"] = [[x + dx, y + dy] for x, y in o["footprint"]]
        if "mesh" in o:
            mesh = json.loads(geometry[o["mesh"]])
            mesh["v"] = [v + (dx, dy, 0)[i % 3] for i, v in enumerate(mesh["v"])]
            body = json.dumps(mesh, sort_keys=True, separators=(",", ":"))
            o["mesh"] = sha256(body)
            geometry[o["mesh"]] = body
    used = {o["mesh"] for o in scene["obstacles"] if "mesh" in o} | {t["mesh"] for t in scene.get("terrain", [])}
    return seal(scene, {k: v for k, v in geometry.items() if k in used})
