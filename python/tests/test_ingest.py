import json
import shutil
import struct
import subprocess
import sys

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import pytest
from chora import native
from chora.bundle import SceneBundle
from chora.canonical import dumps, loads, sha256
from chora.errors import ChoraError
from chora.ingest.build import build, edit
from conftest import PLAN, glb, manifest


def rejected(fn, *args) -> str:
    with pytest.raises(ChoraError) as caught:
        fn(*args)
    return caught.value.code


def test_rebuild_offline_gives_the_same_digest(tmp_path):
    path = manifest(tmp_path / "a")
    first = build(path)
    script = f"from pathlib import Path; from chora.ingest.build import build; print(build(Path({str(path)!r})).sha256)"
    argv = [sys.executable, "-c", script]
    if shutil.which("unshare") and subprocess.run(["unshare", "-rn", "true"], check=False).returncode == 0:
        argv = ["unshare", "-rn", *argv]  # a network namespace without any interface
    assert subprocess.run(argv, capture_output=True, text=True, check=True).stdout.strip() == first.sha256
    pinned = {s["id"]: s["sha256"] for s in first.scene["sources"]}
    assert pinned == {"source:L0": sha256(PLAN), "source:cabinet": sha256(glb())}
    cabinet = next(o for o in first.scene["obstacles"] if o["id"] == "cabinet")
    assert set(first.geometry) == {cabinet["mesh"]}


def test_input_order_does_not_matter(tmp_path):
    path = manifest(tmp_path / "a")
    doc = json.loads(path.read_text())
    doc["obstacles"].reverse()
    other = tmp_path / "a" / "other.json"
    other.write_text(json.dumps(doc))
    assert build(path).sha256 == build(other).sha256


def test_drawn_doors_and_rooms_have_stable_ids(tmp_path):
    full, empty = build(manifest(tmp_path / "a")), build(manifest(tmp_path / "b", None))
    assert [d["id"] for d in full.scene["doors"]] == ["exit:L0:0_40000", "exit:L0:120000_40000"]
    rooms = [native.room_solids(b) for b in (full, empty)]
    assert [r["id"] for r in rooms[0]] == [r["id"] for r in rooms[1]] == ["room:L0:1000_1000"]
    assert rooms[0][0]["mesh"] == rooms[1][0]["mesh"]


def test_saved_bundle_round_trips_and_detects_changes(tmp_path):
    bundle = build(manifest(tmp_path / "a"))
    bundle.save(tmp_path / "s")
    assert SceneBundle.load(tmp_path / "s").sha256 == bundle.sha256
    mesh = next((tmp_path / "s" / "geometry").iterdir())
    mesh.write_text(mesh.read_text().replace("[0", "[1", 1))
    assert rejected(SceneBundle.load, tmp_path / "s") == "bundle.digest"
    mesh.unlink()
    assert rejected(SceneBundle.load, tmp_path / "s") == "file.unreadable"


@pytest.mark.parametrize(
    ("change", "code"),
    [
        (lambda d: d["floors"][0]["plan"].pop("anchor"), "scale.unanchored"),
        (lambda d: d["floors"][0]["plan"].pop("sha256"), "source.unpinned"),
        (lambda d: d["floors"][0]["plan"].update(sha256="0" * 64), "source.digest"),
        (lambda d: d["floors"][0]["plan"].update(path="../../etc/passwd"), "manifest.path"),
        (lambda d: d["frame"].update(crs="EPSG:4326"), "crs.unanchored"),
        (lambda d: d["obstacles"].append(d["obstacles"][0]), "scene.invalid"),
        (lambda d: d.update(extra=1), "schema.invalid"),
    ],
)
def test_bad_manifests_are_refused(tmp_path, change, code):
    path = manifest(tmp_path / "a")
    doc = json.loads(path.read_text())
    change(doc)
    path.write_text(json.dumps(doc))
    assert rejected(build, path) == code


def test_edit_makes_a_new_revision(tmp_path):
    bundle = build(manifest(tmp_path / "a"))
    before = bundle.sha256
    moved = edit(bundle, [{"op": "move", "id": "cabinet", "by": [0.5, 0]}])
    assert moved.sha256 != before == bundle.sha256
    assert edit(moved, [{"op": "move", "id": "cabinet", "by": [-0.5, 0]}]).sha256 == before
    assert edit(bundle, [{"op": "remove", "id": "cabinet"}]).geometry == {}
    assert rejected(edit, bundle, [{"op": "remove", "id": "nope"}]) == "edit.unknown"


def test_canonical_json_is_strict():
    assert dumps({"b": 1, "a": "é"}) == '{"a":"é","b":1}'
    for text, code in (('{"a":1,"a":2}', "json.duplicate_key"), ("[1.5]", "json.number"), ("[NaN]", "json.number"), ("[" * 9000, "json.invalid")):
        assert rejected(loads, text) == code


# ---- map layers ----


def ring(points) -> bytes:
    dim = len(points[0])
    out = struct.pack("<BIII", 1, 3 + (1000 if dim == 3 else 0), 1, len(points) + 1)
    return out + b"".join(struct.pack(f"<{dim}d", *p) for p in [*points, points[0]])


def layer(path, geometry, crs="EPSG", code=4326, snapshot="metron-2026-05-01", **columns):
    table = pa.table({"geometry": pa.array(geometry, pa.binary()), **columns})
    column = {"encoding": "WKB", "geometry_types": []} | ({"crs": {"id": {"authority": crs, "code": code}}} if crs else {})
    meta = {"geo": json.dumps({"version": "1.1.0", "primary_column": "geometry", "columns": {"geometry": column}})}
    if snapshot:
        meta["snapshot_id"] = snapshot
    pq.write_table(table.replace_schema_metadata(meta), path)
    return sha256(path.read_bytes())


BERLIN = {"crs": "EPSG:4326", "lat": 52.52, "lon": 13.405, "height": 34}


def city(tmp_path, dx=0.0, **options):
    path = manifest(tmp_path / "a", frame=BERLIN)
    lon, lat, d = 13.4055 + dx, 52.5201, 0.0001
    block = ring([(lon, lat), (lon + d, lat), (lon + d, lat + d), (lon, lat + d)])
    digest = layer(tmp_path / "a" / "b.parquet", [block, block], id=["own", "next-door"], height=[9.0, 12.5], **options)
    doc = json.loads(path.read_text())
    doc["buildings"] = [{"path": "b.parquet", "sha256": digest, "snapshot_id": "metron-2026-05-01", "exclude_ids": ["own"]}]
    path.write_text(json.dumps(doc))
    return path


def test_geoparquet_buildings_and_terrain(tmp_path):
    path = city(tmp_path)
    e = 0.001
    tri = ring([(13.405, 52.52, 34.0), (13.405 + e, 52.52, 34.0), (13.405, 52.52 + e, 36.0)])
    digest = layer(tmp_path / "a" / "t.parquet", [tri])
    doc = json.loads(path.read_text())
    doc["terrain"] = [{"path": "t.parquet", "sha256": digest, "snapshot_id": "metron-2026-05-01"}]
    path.write_text(json.dumps(doc))
    bundle = build(path)
    (house,) = bundle.scene["buildings"]
    assert house["id"] == "building:next-door" and house["z1"] == 125000
    xs, ys = zip(*house["ring"], strict=True)
    assert abs((max(xs) - min(xs)) / 1e4 - 6.79) < 0.02 and abs((max(ys) - min(ys)) / 1e4 - 11.13) < 0.02
    assert {s["snapshot_id"] for s in bundle.scene["sources"] if s["kind"] == "geoparquet"} == {"metron-2026-05-01"}
    mesh = json.loads(bundle.geometry[bundle.scene["terrain"][0]["mesh"]])
    assert mesh["t"] == [0, 1, 2] and abs(mesh["v"][8] - 20000) < 15  # 2 m up, less a little curvature
    assert build(path).sha256 == bundle.sha256


@pytest.mark.parametrize(
    ("options", "code"),
    [
        ({"snapshot": None}, "snapshot.missing"),
        ({"snapshot": "metron-2026-04-01"}, "snapshot.mismatch"),
        ({"crs": None}, "crs.unanchored"),
        ({"code": 25833}, "crs.mismatch"),
        ({"dx": 300.0}, "crs.metres_as_degrees"),
        ({"dx": 5.0}, "crs.far_from_origin"),
    ],
)
def test_bad_layers_are_refused(tmp_path, options, code):
    assert rejected(build, city(tmp_path, **options)) == code


def test_degrees_labelled_as_metres(tmp_path):
    path = city(tmp_path, code=25833)
    doc = json.loads(path.read_text())
    doc["frame"] = {"crs": "EPSG:25833", "easting": 391000, "northing": 5820000, "height": 34}
    path.write_text(json.dumps(doc))
    assert rejected(build, path) == "crs.degrees_as_metres"


# ---- STEP ----


def step_box(path, size_mm, unit="MM"):
    pytest.importorskip("OCP")
    from OCP.BRepPrimAPI import BRepPrimAPI_MakeBox
    from OCP.Interface import Interface_Static
    from OCP.STEPControl import STEPControl_AsIs, STEPControl_Writer

    writer = STEPControl_Writer()
    Interface_Static.SetCVal_s("write.step.unit", unit)
    writer.Transfer(BRepPrimAPI_MakeBox(*size_mm).Shape(), STEPControl_AsIs)
    writer.Write(str(path))
    return path.read_bytes()


def test_step_matches_gltf_in_every_unit(tmp_path):
    sizes = {}
    for unit in ("MM", "M", "INCH"):
        folder = tmp_path / unit
        path = manifest(folder)
        data = step_box(folder / "cabinet.step", (600.0, 450.0, 2000.0), unit)
        doc = json.loads(path.read_text())
        doc["obstacles"].append({"id": "solid", "floor": "L0", "path": "cabinet.step", "sha256": sha256(data), "at": [2, 7, 0]})
        path.write_text(json.dumps(doc))
        bundle = build(path)
        for o in bundle.scene["obstacles"]:
            if o["id"] in ("solid", "cabinet"):
                xs, ys = zip(*o["footprint"], strict=True)
                sizes[unit, o["id"]] = (max(xs) - min(xs), max(ys) - min(ys), o["z1"] - o["z0"])
        (source,) = (s for s in bundle.scene["sources"] if s["kind"] == "step")
        assert source["tolerance"] == 1 and source["mesh_sha256"] in bundle.geometry
    assert len(sizes) == 6
    assert np.ptp(np.array(list(sizes.values())), axis=0).max() <= 1  # 0.1 mm, the tessellation tolerance


def test_step_without_a_unit_is_refused(tmp_path):
    path = manifest(tmp_path / "a")
    data = step_box(tmp_path / "a" / "c.step", (600.0, 450.0, 2000.0))
    text = data.decode()
    start = text.index("LENGTH_UNIT")
    begin, end = text.rindex("(", 0, start), text.index(";", start)
    broken = (text[:begin] + "( NAMED_UNIT(*) PLANE_ANGLE_UNIT() SI_UNIT($,.RADIAN.) )" + text[end:]).encode()
    (tmp_path / "a" / "c.step").write_bytes(broken)
    doc = json.loads(path.read_text())
    doc["obstacles"].append({"id": "solid", "floor": "L0", "path": "c.step", "sha256": sha256(broken), "at": [2, 7, 0]})
    path.write_text(json.dumps(doc))
    assert rejected(build, path) == "step.unit"
