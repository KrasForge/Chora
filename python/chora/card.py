"""Cards for Modulo's inbox. Chora has no way out to the network, so a card is a folder: ``card.json``
(chora.sim-card-v1), a still picture and, for a field, its canvas file. A script of Modulo sends it."""

from pathlib import Path
from typing import Any

import pyarrow as pa

from chora import _engine, field, pictures, schema
from chora.canonical import digest, dumps, sha256
from chora.errors import ChoraError
from chora.files import read_json
from chora.model import compile_model, session, watched
from chora.sweep import MAX_TRACE_COLUMNS, effective

MODEL_SCOPE = "This says what the model does. It does not say that the model describes the world."
FIELD_SCOPE = "This says what the heat equation gives on this grid with these powers. It is no measurement."
SIZE = (960, 540)
CARDS = ".chora/cards"  # in the workspace, one folder for each failure, named after what failed


def _number(value: float | None) -> str:
    return "not a number" if value is None else f"{value:.6g}"


def _still(draw: Any) -> bytes | None:
    """A picture helps, but a machine without a renderer must still deliver the card."""
    try:
        return draw().png
    except ChoraError as exc:
        if exc.code != "render.unavailable":
            raise
        return None


def of_run(folder: Path, kind: str, reason: str) -> tuple[dict[str, Any], dict[str, bytes]]:
    """From the folder of a sweep that was verified. Without a failure the card shows the first run."""
    receipt, spec = read_json(folder / "receipt.json"), read_json(folder / "sweep.json")
    model = effective(read_json(folder / "model.json"), spec)
    found = receipt["finding"]
    seed, parameters = (found["seed"], found["parameters"]) if found else (spec["seeds"].get("first", 0), {})
    run = session(model, seed=seed, parameters=parameters)
    run.forward(found["tick"] if found else model["ticks"])
    if found and run.state_sha256 != found["state_sha256"]:
        raise ChoraError("replay.differs", "this engine does not get the state that the receipt names")
    summary = [("Runs", f"{receipt['runs']}, of which {receipt['breaches']} broke a limit and {receipt['invalid']} have numbers that cannot be trusted")]
    if found:
        cause = found["counterfactual"]
        summary += [
            ("First failure", f"'{found['where']}' does not hold" if found["reason"] == "INVARIANT" else f"{found['where']}: {found['reason']}"),
            ("Measured", f"{_number(found['measured'])}, limit {_number(found['limit'])}"),
            ("When", f"tick {found['tick']}, {_number(found['tick'] * model['dt'])} {model.get('time_unit', 's')}"),
            ("Which run", ", ".join([f"seed {seed}", *(f"{k} = {_number(v)}" for k, v in parameters.items())])),
            ("Would prevent it", "; ".join(" and ".join(c) for c in cause["prevented_by"][:6]) or "nothing that was tried"),
        ]
    trace = pa.table(run.trace(watched(compile_model(model), MAX_TRACE_COLUMNS), first=found["window_start"] if found else 0))
    png = _still(lambda: pictures.of_trace(trace, run.tick, "timeline", model["name"], [run.tick] if found else [], *SIZE))
    card = {
        "schema": "chora.sim-card-v1",
        "kind": kind,
        "name": model["name"],
        "approved": receipt["approved"],
        "reason": reason,
        "summary": [{"label": a, "value": b[:600]} for a, b in summary],
        "scope": MODEL_SCOPE,
        "run": {"model": model, "seed": seed, "parameters": parameters, "tick": run.tick, "window_start": found["window_start"] if found else 0, "state_sha256": run.state_sha256, "engine": _engine.version()},
        "frame": None,
        "picture": sha256(png) if png else None,
        "receipt_sha256": digest(receipt),
    }
    return card, {f"{card['picture']}.png": png} if png else {}


def of_board(solved: field.Solution, cell: list[float], reason: str) -> tuple[dict[str, Any], dict[str, bytes]]:
    report = solved.report
    # Without a steady state the numbers are where the solver gave up, so none of them is shown.
    settled = report["status"] == "OK"
    frame = solved.frame() if settled else None
    summary = []
    for name, part in report["parts"].items():
        junction, limit = part.get("junction_c"), part.get("limit_c")
        hottest = junction if junction is not None else part.get("body_hottest_c")
        summary.append((name, (f"{_number(hottest)} °C" if settled else "no steady temperature") + (f", limit {_number(limit)} °C" if limit is not None else "")))
    summary = [("Result", report["status"]), *summary]
    summary += [(w["code"], w["detail"]) for w in report.get("warnings", [])]
    png = _still(lambda: pictures.of_grid(pictures.grid_table(solved.values, solved.size, cell, "pcg_heat", report["name"]), "slice", *SIZE)) if settled else None
    card = {
        "schema": "chora.sim-card-v1",
        "kind": "board",
        "name": report["name"],
        "approved": solved.accepted,
        "reason": reason,
        "summary": [{"label": a, "value": b[:600]} for a, b in summary[:40]],
        "scope": FIELD_SCOPE,
        "run": None,
        "frame": sha256(frame) if frame else None,
        "picture": sha256(png) if png else None,
        "receipt_sha256": None,
    }
    return card, ({f"{card['frame']}.viewport": frame} if frame else {}) | ({f"{card['picture']}.png": png} if png else {})


def write(made: tuple[dict[str, Any], dict[str, bytes]], folder: Path) -> dict[str, Any]:
    card, files = made
    schema.check("chora.sim-card-v1", card)
    folder.mkdir(parents=True, exist_ok=True)
    for name, data in files.items():
        (folder / name).write_bytes(data)
    (folder / "card.json").write_text(dumps(card), encoding="utf-8")
    return card
