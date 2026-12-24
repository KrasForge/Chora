"""Heat and sound on a grid: from a document to a verdict.

The grid gives the temperature of a component's body. A junction is hotter than its body. Where the document
states the thermal resistance between them, the junction is computed as mean body temperature plus
resistance times power, and the limit applies to it. Otherwise the limit applies to the hottest cell of the body,
and the report says so with ``"measured": "body"``.
"""

from dataclasses import dataclass, field
from typing import Any

import numpy as np

from chora import _engine, schema
from chora.canonical import digest, sha256
from chora.errors import ChoraError, engine_errors

SIDES = ("left", "right", "front", "back", "bottom", "top")
CEILING_C = 1000.0  # a part with leakage that passes this has run away


@dataclass
class Solution:
    report: dict[str, Any]
    size: tuple[int, int, int]
    values: np.ndarray  # temperature or pressure of each cell, x fastest; open air has NaN
    series: dict[str, np.ndarray] = field(default_factory=dict)  # pressure over time at each receiver

    @property
    def accepted(self) -> bool:
        return self.report["accepted"]

    def frame(self) -> bytes:
        """The layer with the largest value, as a canvas file."""
        cube = self.values.reshape(self.size[::-1])
        z = int(np.unravel_index(np.nanargmax(np.abs(cube)), cube.shape)[0])
        layer = np.nan_to_num(cube[z], nan=float(np.nanmin(cube))).astype("f4")
        return _engine.write_viewport("field", 0, "", [("field.value", layer.ravel()), ("field.size", np.array(self.size[:2], np.uint32))])


def _surface(s: dict[str, Any] | None, kind: str = "insulated") -> tuple[str, float, float]:
    s = s or {}
    return s.get("kind", kind), float(s.get("temperature", 0)), float(s.get("film", 0))


def heat(size: Any, cell: Any, material: np.ndarray, solids: list[dict[str, Any]], part: np.ndarray, parts: dict[str, Any], air: dict[str, Any] | None, sides: dict[str, Any], time: dict[str, Any] | None) -> Solution:
    names = list(parts)
    given = []
    for p in parts.values():
        leak = p.get("leakage", {"watts": 0, "at": 25, "doubles_every": 0})
        given.append((float(p["watts"]), float(leak["watts"]), float(leak["at"]), float(leak["doubles_every"])))
    with engine_errors():
        r = _engine.solve_heat(
            tuple(size), tuple(map(float, cell)), material, [(float(s["conductivity"]), float(s.get("capacity", 0)), float(s.get("through", 0))) for s in solids],
            [_surface(sides.get(s)) for s in SIDES], _surface(air, "convection" if air else "insulated"), part, given,
            ceiling=CEILING_C, **({"steps": time["steps"], "dt": float(time["dt"]), "start": float(time["start"])} if time else {}),
        )  # fmt: skip
    solved = r["status"] == "OK"
    verdicts: dict[str, Any] = {}
    for i, name in enumerate(names):
        p, watts, mean, peak = parts[name], r["part_watts"][i], r["part_mean"][i], r["part_peak"][i]
        entry: dict[str, Any] = {"watts": round(watts, 4), "body_mean_c": round(mean, 2), "body_hottest_c": round(peak, 2)}
        value, entry["measured"] = peak, "body"
        if "junction_resistance" in p:
            value, entry["measured"] = mean + p["junction_resistance"] * watts, "junction"
            entry["junction_c"] = round(value, 2)
        if "limit" in p:
            entry |= {"limit_c": p["limit"], "within": solved and value <= p["limit"]}
        verdicts[name] = entry if solved else {k: v for k, v in entry.items() if k in ("limit_c", "within")}
    report = {
        "status": r["status"],
        "accepted": solved and all(v.get("within", True) for v in verdicts.values()),
        "state": "after steps" if time else "steady",
        "parts": verdicts,
        "balance_error": r["balance"],
        "iterations": r["iterations"],
        "temperature_sha256": sha256(np.nan_to_num(r["temperature"], nan=0.0).tobytes()) if solved else None,
    }
    return Solution(report, tuple(size), r["temperature"])


def _index(size: Any, cell: Any, at: Any, what: str) -> int:
    i = [int(np.floor(a / c)) for a, c in zip(at, cell, strict=True)]
    if any(not 0 <= k < n for k, n in zip(i, size, strict=True)):
        raise ChoraError("field.outside", f"{what} lies outside the box")
    return i[0] + size[0] * (i[1] + size[1] * i[2])


def _only(document: dict[str, Any], solver: str, *names: str) -> None:
    for name in names:
        if name in document:
            raise ChoraError("field.unused", f"'{name}' has no meaning for {solver}")


def solve(document: dict[str, Any], threads: int = 1) -> Solution:
    schema.check("chora.field-v1", document)
    size, cell, wave = document["size"], document["cell"], document["solver"] == "fdtd_wave"
    if int(np.prod(size, dtype=object)) > 1 << 25:
        raise ChoraError("field.size", f"a grid has at most {1 << 25} cells")
    materials, parts = document["materials"], document.get("parts", {})
    numbers = {name: i + 1 for i, name in enumerate(materials)}
    for name, m in materials.items():
        if ("speed" in m) != wave:
            raise ChoraError("field.material", f"'{name}' needs {'density and speed' if wave else 'a conductivity'} for {document['solver']}")
    cube = np.zeros(size[::-1], np.uint8)
    owner = np.zeros(size[::-1], np.uint16)
    order = {name: i + 1 for i, name in enumerate(parts)}
    for k, s in enumerate(document["shapes"]):
        if s["material"] not in numbers:
            raise ChoraError("field.material", f"shape {k + 1} uses '{s['material']}', which is not in materials")
        if "part" in s and s["part"] not in order:
            raise ChoraError("field.part", f"shape {k + 1} belongs to '{s['part']}', which is not in parts")
        # A cell belongs to a shape when its middle does.
        lo, hi = ([max(0, int(np.ceil(round(v / c - 0.5, 9)))) for v, c in zip(s[end], cell, strict=True)] for end in ("from", "to"))
        where = tuple(slice(a, b) for a, b in zip(lo[::-1], hi[::-1], strict=True))
        if cube[where].size == 0:
            raise ChoraError("field.thin", f"shape {k + 1} covers no cell; use smaller cells")
        cube[where] = numbers[s["material"]]
        owner[where] = order.get(s.get("part"), 0)
    head = {"name": document["name"], "solver": document["solver"], "field_sha256": digest(document), "cells": int(cube.size)}
    if not wave:
        _only(document, "pcg_heat", "absorbing", "layer", "sources", "receivers", "duration")
        out = heat(size, cell, cube.ravel(), list(materials.values()), owner.ravel(), parts, document.get("air"), document.get("sides", {}), document.get("time"))
        out.report = head | out.report
        return out
    _only(document, "fdtd_wave", "parts", "sides", "air", "time")
    if "duration" not in document:
        raise ChoraError("field.step", "fdtd_wave needs a duration")
    receivers = document.get("receivers", {})
    with engine_errors():
        dt = 0.95 * _engine.longest_wave_step(tuple(size), tuple(map(float, cell)), max(float(m["speed"]) for m in materials.values()))
        if not dt > 0:
            raise ChoraError("field.size", "waves need at least two cells")
        sources = [(_index(size, cell, s["at"], "a source"), [s["flow"] * x for x in _engine.burst(float(s["frequency"]), float(s["cycles"]), dt)]) for s in document.get("sources", [])]
        r = _engine.run_wave(
            tuple(size), tuple(map(float, cell)), cube.ravel(), [(float(m["density"]), float(m["speed"])) for m in materials.values()], tuple(s in document.get("absorbing", []) for s in SIDES),
            document.get("layer", 10), sources, [_index(size, cell, v["at"], f"receiver {k}") for k, v in receivers.items()], int(np.ceil(document["duration"] / dt)), dt, threads,
        )  # fmt: skip
    series = {"time": dt * np.arange(1, 1 + int(np.ceil(document["duration"] / dt)))} | dict(zip(receivers, r["received"], strict=True))
    heard = {}
    solved = r["status"] == "OK"
    for name, v in receivers.items():
        p = series[name]
        if solved and len(p):
            tone = int(np.argmax(np.abs(np.fft.rfft(p * np.hanning(len(p)), 8 * len(p)))))
            heard[name] = {"peak_pa": float(np.abs(p).max()), "strongest_hz": round(tone / (8 * len(p) * dt), 2)}
        if "limit" in v:
            heard[name] = heard.get(name, {}) | {"limit_pa": v["limit"], "within": solved and float(np.abs(p).max()) <= v["limit"]}
    report = head | {
        "status": r["status"], "accepted": solved and all(h.get("within", True) for h in heard.values()), "dt": dt, "steps": len(series["time"]), "receivers": heard,
        "energy_in_j": r["in"], "energy_out_j": r["out"], "balance_error": r["balance"], "pressure_sha256": sha256(r["pressure"].tobytes()) if solved else None,
    }  # fmt: skip
    return Solution(report, tuple(size), r["pressure"], series)
