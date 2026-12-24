"""Heat on a populated circuit board: a STEP assembly from Morphe or KiCad, and the power of each component.

Neither file says how much power a component turns into heat, so the board document states it. A component
without a solid, and a solid without a material, are refused by name; nothing is filled in.
"""

from pathlib import Path
from typing import Any

import numpy as np

from chora import _engine, field, schema, step
from chora.canonical import digest, sha256
from chora.errors import ChoraError, engine_errors
from chora.files import read_bytes, read_document

MAX_STEP = 64 << 20


def _match(patterns: dict[str, str], path: str) -> str | None:
    """The longest pattern that fits the name of the solid or one of the assemblies around it."""
    fits = [p for p in patterns for name in (path, *path.split("/")) if p == name or (p.endswith("*") and name.startswith(p[:-1]))]
    return patterns[max(fits, key=lambda p: (len(p), p))] if fits else None


def check(document: dict[str, Any], solids: list[tuple[str, np.ndarray, np.ndarray]]) -> field.Solution:
    schema.check("chora.board-v1", document)
    materials, power, cell = document["materials"], document["power"], np.array(document["cell"], float)
    chosen = {path: _match(document["solids"], path) for path, _, _ in solids}
    if missing := sorted(p for p, m in chosen.items() if m is None):
        raise ChoraError("board.material", f"no material for {', '.join(missing)[:300]}")
    if unknown := sorted({m for m in chosen.values() if m not in materials}):
        raise ChoraError("board.material", f"not in materials: {', '.join(unknown)[:300]}")
    owner = {path: next((n for n in path.split("/") if n in power), None) for path, _, _ in solids}
    if absent := sorted(set(power) - set(owner.values())):
        raise ChoraError("board.part", f"no solid is named {', '.join(absent)[:300]}")

    # One cell of open air around everything.
    low = np.min([v.min(0) for _, v, _ in solids], 0)
    high = np.max([v.max(0) for _, v, _ in solids], 0)
    size = np.ceil(np.round((high - low) / cell, 6)).astype(int) + 2
    if (size > 4096).any() or int(np.prod(size, dtype=object)) > 1 << 25:
        raise ChoraError("field.size", f"{' x '.join(map(str, size))} cells are too many; use larger ones")
    origin = low - cell
    shape = tuple(int(n) for n in size)
    numbers, order = {n: i + 1 for i, n in enumerate(materials)}, {n: i + 1 for i, n in enumerate(power)}
    material, part = np.zeros(int(np.prod(size)), np.uint8), np.zeros(int(np.prod(size)), np.uint16)
    thin = []
    # Components last, so that where solids overlap the component keeps its cells.
    for path, corners, triangles in sorted(solids, key=lambda s: owner[s[0]] is not None):
        with engine_errors():
            inside = _engine.voxelize(shape, tuple(cell), tuple(origin), corners.ravel(), triangles.ravel()).astype(bool)
        if not inside.any():
            thin.append(path)
            continue
        material[inside] = numbers[chosen[path]]
        part[inside] = order.get(owner[path], 0)
    if empty := [n for n, i in order.items() if not (part == i).any()]:
        raise ChoraError("field.thin", f"{', '.join(empty)[:300]}: thinner than a cell; use smaller cells")

    out = field.heat(shape, cell, material, list(materials.values()), part, power, document["air"], {}, document.get("time"))
    warnings = [{"code": "SOLID_LOST", "detail": f"{p} is thinner than a cell and is left out"} for p in thin]
    cube, solid = part.reshape(shape[::-1]), material.reshape(shape[::-1]) > 0
    for name, i in order.items():
        mine = cube == i
        touches = any((np.take(mine, range(a, mine.shape[ax] - 1 + a), ax) & np.take(solid & ~mine, range(1 - a, mine.shape[ax] - a), ax)).any() for ax in range(3) for a in (0, 1))
        if not touches:
            warnings.append({"code": "NOT_IN_CONTACT", "detail": f"{name} touches no other solid on this grid, so it cools only through the air"})
    out.report = {"name": document["name"], "solver": "pcg_heat", "board_sha256": digest(document), "cells": int(material.size)} | out.report | {"warnings": warnings}
    return out


def check_file(path: Path) -> field.Solution:
    document = read_document(path)
    schema.check("chora.board-v1", document)
    source = (path.parent / document["step"]).resolve()
    if not source.is_relative_to(path.parent.resolve()):
        raise ChoraError("file.outside", "the STEP file must lie beside the board document or below it")
    data = read_bytes(source, MAX_STEP)
    out = check(document, step.solids(data))
    out.report["step_sha256"] = sha256(data)
    return out
