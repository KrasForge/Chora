"""Metron GeoParquet layers. Coordinate columns go to the engine as Arrow buffers, without a copy."""

import io
import json
from typing import Any

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

from chora import _engine
from chora.canonical import sha256
from chora.errors import ChoraError
from chora.native import call


def _crs(column: dict[str, Any]) -> str:
    crs = column.get("crs")
    if not isinstance(crs, dict):  # the format defaults to WGS84, but a scene never relies on a default
        raise ChoraError("crs.unanchored", "the geometry column declares no coordinate reference system")
    ident = crs.get("id") or {}
    name = f"{ident.get('authority')}:{ident.get('code')}"
    return "EPSG:4326" if name == "OGC:CRS84" else name  # GeoParquet is always longitude first


def read_layer(data: bytes, snapshot_id: str, columns: list[str]) -> tuple[pa.Table, str, str]:
    try:
        file = pq.ParquetFile(io.BytesIO(data))
        meta = file.schema_arrow.metadata or {}
        geo = json.loads(meta.get(b"geo", b"null"))
    except (pa.ArrowException, ValueError, OSError) as exc:
        raise ChoraError("geoparquet.invalid", "not a readable GeoParquet file") from exc
    stated = meta.get(b"snapshot_id", b"").decode(errors="replace")
    if not stated:
        raise ChoraError("snapshot.missing", "the layer carries no snapshot_id")
    if stated != snapshot_id:
        raise ChoraError("snapshot.mismatch", f"the layer is snapshot '{stated[:80]}', not '{snapshot_id[:80]}'")
    try:
        name = geo["primary_column"]
        column = geo["columns"][name]
    except (KeyError, TypeError) as exc:
        raise ChoraError("geoparquet.invalid", "the file has no GeoParquet metadata") from exc
    if column.get("encoding") != "WKB":
        raise ChoraError("geoparquet.unsupported", "only WKB geometry is supported")
    missing = [c for c in [name, *columns] if c not in file.schema_arrow.names]
    if missing:
        raise ChoraError("geoparquet.column", f"the layer has no column '{missing[0]}'")
    return file.read(columns=[name, *columns]), name, _crs(column)


def _chunks(column: pa.ChunkedArray) -> Any:
    for chunk in column.chunks:
        if chunk.null_count:
            raise ChoraError("geoparquet.null", "a row has no geometry")
        large = pa.types.is_large_binary(chunk.type)
        if not large and not pa.types.is_binary(chunk.type):
            raise ChoraError("geoparquet.unsupported", "the geometry column is not binary")
        _, offsets, values = chunk.buffers()
        rows = np.frombuffer(offsets, np.int64 if large else np.int32)[chunk.offset : chunk.offset + len(chunk) + 1]
        yield np.frombuffer(values, np.uint8), rows.astype(np.int64)


def buildings(data: bytes, spec: dict[str, Any], origin: tuple[float, float, float], frame_crs: str) -> tuple[list[dict[str, Any]], str]:
    id_col, height_col = spec.get("id_column", "id"), spec.get("height_column", "height")
    table, geometry, crs = read_layer(data, spec["snapshot_id"], [id_col, height_col])
    _same_frame(crs, frame_crs)
    rows: list[Any] = []
    for values, offsets in _chunks(table[geometry]):
        rows += json.loads(call(_engine.project_polygons, values, offsets, crs, origin))
    skip = set(spec.get("exclude_ids", []))
    out = []
    for ident, height, polygons in zip(table[id_col].to_pylist(), table[height_col].to_pylist(), rows, strict=True):
        if str(ident) in skip:
            continue
        if ident is None or not isinstance(height, (int, float)) or not 0 < height < 2000:
            raise ChoraError("geoparquet.value", f"building '{ident}' has no usable ID or height")
        for n, rings in enumerate(polygons):  # courtyards are left solid, which only hides more
            out.append({"id": f"building:{ident}" + (f":{n}" if n else ""), "ring": rings[0], "z0": 0, "z1": round(height * 10000)})
    return out, crs


def terrain(data: bytes, spec: dict[str, Any], origin: tuple[float, float, float], frame_crs: str) -> tuple[str, str, str]:
    table, geometry, crs = read_layer(data, spec["snapshot_id"], [])
    _same_frame(crs, frame_crs)
    if table[geometry].num_chunks != 1:
        table = table.combine_chunks()
    ((values, offsets),) = _chunks(table[geometry])
    mesh = call(_engine.project_terrain, values, offsets, crs, origin)
    return mesh, sha256(mesh), crs


def _same_frame(layer: str, frame: str) -> None:
    if layer != frame:
        raise ChoraError("crs.mismatch", f"the layer is in {layer} but the scene origin is given in {frame}")
