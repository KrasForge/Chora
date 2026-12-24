"""Pictures of runs, models, fields and graphs. ``preset`` says what the camera looks at:

    timeline, timeline:a,b       values over time, one panel each         runs, traces, models
    phase:x,y                    one value against another                runs, traces, models
    bifurcation:p=low..high,x    where x settles for each value of p      models
    slice, slice-x, slice-z=3    a layer of cells                         results of chora_solve_field
    graph, cluster=3             everything, or one cluster               results of chora_layout_graph
"""

import json
import re
from dataclasses import dataclass
from typing import Any

import numpy as np
import pyarrow as pa

from chora import _engine
from chora.errors import ChoraError, engine_errors
from chora.model import compile_model

GRID = b"chora.grid"
COLUMNS, KEPT = 240, 120  # of a bifurcation diagram: parameter values, and ticks drawn for each
MAX_STEPS = 20_000_000


@dataclass(frozen=True)
class Picture:
    png: bytes
    pixels: str
    renderer: str
    shows: dict[str, Any]


def _done(drawn: tuple[bytes, str, str], **shows: Any) -> Picture:
    return Picture(*drawn, shows)


def _names(text: str) -> list[str]:
    return [n.strip() for n in text.split(",") if n.strip()]


def of_trace(table: pa.Table, tick: int, preset: str, title: str, marks: list[int], width: int, height: int) -> Picture:
    """A table with a column ``tick`` and one for each value."""
    kind, _, rest = preset.partition(":")
    have = [n for n in table.column_names if n != "tick"]
    ticks = table["tick"].to_numpy().astype(float)
    if not len(ticks) or not have:
        raise ChoraError("render.data", "the trace is empty")
    at = int(np.searchsorted(ticks, tick, side="right")) - 1
    if not ticks[0] <= tick <= ticks[-1]:
        raise ChoraError("render.tick", f"the trace has ticks {int(ticks[0])} to {int(ticks[-1])}")

    def column(name: str) -> np.ndarray:
        if name not in have:
            raise ChoraError("render.name", f"the trace has no '{name[:60]}'; there is {', '.join(have)[:300]}")
        return table[name].to_numpy().astype(float)

    if kind == "phase":
        names = _names(rest)
        if len(names) != 2:
            raise ChoraError("render.preset", "phase needs two names, as in phase:prey,predators")
        x, y = map(column, names)
        with engine_errors():
            return _done(_engine.draw_chart(width, height, title, [(names[0], names[1], x, y, True, [], at)]), names=names, tick=int(ticks[at]))
    if kind not in ("timeline", "auto"):
        raise ChoraError("render.preset", "a run is drawn with timeline, timeline:a,b or phase:x,y")
    names = _names(rest) or [n for n in have if "[" not in n and np.ptp(column(n)) > 0][:4] or have[:1]
    if len(names) > 6:
        raise ChoraError("render.preset", "a timeline has at most 6 panels")
    with engine_errors():
        return _done(_engine.draw_chart(width, height, title, [("tick", n, ticks, column(n), True, [float(m) for m in marks], at) for n in names]), names=names, tick=int(ticks[at]))


def _periods(tail: np.ndarray) -> int:
    """How many different values a settled run takes; 0 for more than eight. ``tail`` has one row for each tick."""
    scale = max(float(np.abs(tail).max()), 1e-300)
    for n in (1, 2, 3, 4, 5, 6, 7, 8):
        if float(np.abs(tail[n:] - tail[:-n]).max()) <= 1e-4 * scale:
            return n
    return 0


def bifurcation(document: dict[str, Any], preset: str, skip: int, seed: int, parameters: dict[str, float], width: int, height: int) -> Picture:
    """Runs the model once for each value of the parameter and draws where the value goes after ``skip`` ticks."""
    found = re.fullmatch(r"bifurcation:\s*([^=,]+?)\s*=\s*([^,]+?)\s*\.\.\s*([^,]+?)\s*,\s*(\S+)\s*", preset)
    try:
        if not found:
            raise ValueError
        parameter, low, high, name = found[1], float(found[2]), float(found[3]), found[4]
        if not (np.isfinite([low, high]).all() and low < high):
            raise ValueError
    except ValueError:
        raise ChoraError("render.preset", "write bifurcation:<parameter>=<low>..<high>,<value>") from None
    model = compile_model(document | {"ticks": max(document["ticks"], skip + KEPT)} if isinstance(document.get("ticks"), int) else document)
    if parameter not in model.parameters():
        raise ChoraError("render.name", f"the model has no parameter '{parameter[:60]}'")
    end = skip + KEPT
    if end * COLUMNS > MAX_STEPS:
        raise ChoraError("render.tick", f"at most {MAX_STEPS // COLUMNS - KEPT} ticks may pass before the picture starts")
    xs, ys, changes, stopped, before = [], [], [], 0, None
    for value in np.linspace(low, high, COLUMNS):
        with engine_errors():
            run = _engine.Session(model, seed=seed, parameters=parameters | {parameter: float(value)}, history=1 << 20)
            if run.forward(end)["status"] != "OK" or run.tick < end:
                stopped += 1
                before = None
                continue
            tail = run.trace([name], first=skip + 1)
        if len(tail.names()) != 2:
            raise ChoraError("render.name", f"'{name[:60]}' is a pool; name one of it, as in {name[:60]}[0]")
        y = np.array(tail[tail.names()[1]])
        xs.append(np.full(len(y), value))
        ys.append(y)
        now = _periods(y)
        if before is not None and now != before[1]:
            changes.append({"between": [round(before[0], 6), round(float(value), 6)], "from": before[1] or "many", "to": now or "many"})
        before = (float(value), now)
    if not xs:
        raise ChoraError("render.data", "no run lasted until the picture starts")
    # Marks only while the changes stay few: inside a chaotic range they are noise.
    marks = [sum(c["between"]) / 2 for c in changes[:3]]
    title = f"{model.name}: {name} from tick {skip + 1} on"
    with engine_errors():
        drawn = _engine.draw_chart(width, height, title, [(parameter, name, np.concatenate(xs), np.concatenate(ys), False, marks, -1)])
    return _done(drawn, changes=changes[:3], change_count=len(changes), runs_stopped=stopped)


def grid_table(values: np.ndarray, size: tuple[int, int, int], cell: Any, solver: str, name: str) -> pa.Table:
    about = {"name": name, "size": [int(n) for n in size], "cell": [float(c) for c in cell], "solver": solver}
    return pa.table({"value": np.ascontiguousarray(values)}).replace_schema_metadata({GRID: json.dumps(about).encode()})


def of_grid(table: pa.Table, preset: str, width: int, height: int) -> Picture:
    try:
        about = json.loads(table.schema.metadata[GRID])
        size, cell, solver = [int(n) for n in about["size"]], [float(c) for c in about["cell"]], str(about["solver"])
        title = str(about["name"])
        cube = table["value"].to_numpy().astype(float).reshape(size[::-1])
        if len(size) != 3 or len(cell) != 3 or min(size) < 1:
            raise ValueError
    except (KeyError, TypeError, ValueError):
        raise ChoraError("render.data", "the grid's description does not fit its values") from None
    found = re.fullmatch(r"(?:auto|slice(?:-([xyz]))?(?:=(\d{1,5}))?)", preset)
    if not found:
        raise ChoraError("render.preset", "a field is drawn with slice, slice-x, slice-y or slice-z, and =<layer>")
    if not np.isfinite(cube).any():
        raise ChoraError("render.data", "the field holds no value")
    axis = 2 - "xyz".index(found[1] or "z")
    peak = np.unravel_index(int(np.where(np.isfinite(cube), np.abs(cube), -1.0).argmax()), cube.shape)
    layer = int(found[2]) if found[2] else int(peak[axis])
    if layer >= cube.shape[axis]:
        raise ChoraError("render.preset", f"there are layers 0 to {cube.shape[axis] - 1}")
    names = [n for n in "zyx" if n != "zyx"[axis]]  # rows, columns
    across, up = cell["xyz".index(names[1])], cell["xyz".index(names[0])]
    finite = cube[np.isfinite(cube)]
    wave = solver == "fdtd_wave"
    most = float(np.abs(finite).max())
    limits = (-most, most) if wave else (float(finite.min()), float(finite.max()))
    if limits[0] == limits[1]:
        limits = (limits[0] - 0.5, limits[1] + 0.5)
    where = f"layer {'zyx'[axis]}={layer}"
    values = np.ascontiguousarray(np.take(cube, layer, axis))
    with engine_errors():
        drawn = _engine.draw_slice(width, height, f"{title}, {where}", values, (across, up), limits, wave, names[1], names[0], "Pa" if wave else "deg C")
    return _done(drawn, layer=where, low=limits[0], high=limits[1])


def of_viewport(data: bytes, preset: str, title: str, width: int, height: int) -> Picture:
    """A canvas file that holds a graph."""
    with engine_errors():
        sections = _engine.read_viewport(data)
        if "node.position" not in sections or sections["node.position"].shape[1] != 2:
            raise ChoraError("render.data", "the canvas file holds no flat graph")
        found = re.fullmatch(r"auto|graph|cluster=(\d{1,9})", preset)
        if not found:
            raise ChoraError("render.preset", "a graph is drawn with graph or cluster=<number>")
        edges = sections.get("edge.nodes", np.zeros((0, 2), np.uint32))
        nodes = len(sections["node.position"])
        drawn = _engine.draw_graph(width, height, f"{title}: {nodes} nodes, {len(edges)} edges", sections["node.position"], edges, sections.get("node.size"), sections.get("node.cluster"), int(found[1]) if found[1] else -1)
    return _done(drawn, nodes=nodes, edges=len(edges))
