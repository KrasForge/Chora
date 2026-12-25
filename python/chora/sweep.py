"""Sweeps: many seeded runs, an explanation of the first failure, and a signed receipt.

A run folder holds ``receipt.json`` (written last, so its presence means complete), ``model.json``,
``sweep.json``, ``results.arrow`` with one row for each run and, after a failure, ``trace.arrow`` with the
ticks around it.
"""

import math
import os
from dataclasses import dataclass
from datetime import datetime
from pathlib import Path
from typing import Any

import pyarrow as pa
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from chora import _engine, schema
from chora.canonical import digest, dumps, sha256
from chora.errors import ChoraError, PiiViolation, ZeroSourceViolation, engine_errors
from chora.files import read_bytes, read_json
from chora.keys import Trusted, check_signature, sign
from chora.model import compile_model

WINDOW = 200
COMPACT_THREADS = 3
MAX_TRACE_COLUMNS = 400
STATUS = ("OK", "BREACH", "NUMERICAL_INSTABILITY", "MODEL_ERROR")  # of the column "status" in the results
SYSTEM_TEMPLATE_FILENAME = "chora-system.template.json"
MARKET_TEMPLATE_FILENAME = "chora-market.template.json"
MEV_TEMPLATE_FILENAME = "chora-mev.template.json"
PHYSICS_TEMPLATE_FILENAME = "chora-physics.template.json"
LIFE_TEMPLATE_FILENAME = "chora-life.template.json"


def threads() -> int:
    """CHORA_THREADS, or the three of the compact profile."""
    text = os.environ.get("CHORA_THREADS", "")
    if not text:
        return min(COMPACT_THREADS, os.cpu_count() or 1)
    if not text.isdecimal() or not 1 <= int(text) <= 256:
        raise ChoraError("sweep.threads", "CHORA_THREADS must be 1 to 256")
    return int(text)


def memory_limit() -> int:
    """Bytes that a sweep may plan for: CHORA_MEMORY_MB, or 1024 of the compact profile's 1536."""
    text = os.environ.get("CHORA_MEMORY_MB", "1024")
    if not text.isdecimal() or int(text) < 1:
        raise ChoraError("sweep.memory", "CHORA_MEMORY_MB must be a positive number")
    return int(text) << 20


def effective(model: dict[str, Any], spec: dict[str, Any]) -> dict[str, Any]:
    """The model with only the invariants that the sweep names, and with its limits."""
    chosen = spec.get("invariants")
    if chosen is None:
        return model
    known = {i["name"]: i for i in model.get("invariants", [])}
    out = []
    for name, limits in sorted(chosen.items()):
        if name not in known:
            raise ChoraError("sweep.invariant", f"the model has no invariant '{name}'")
        if len(limits) > 1 or any(side not in known[name] for side in limits):
            raise ChoraError("sweep.invariant", f"'{name}' can only get another value for the limit it has")
        out.append(known[name] | limits)
    return model | {"invariants": out}


@dataclass(frozen=True)
class Run:
    receipt: dict[str, Any]
    model: dict[str, Any]
    spec: dict[str, Any]
    results: pa.Table
    trace: bytes | None

    def save(self, folder: Path) -> None:
        folder.mkdir(parents=True, exist_ok=True)
        (folder / "receipt.json").unlink(missing_ok=True)
        (folder / "model.json").write_text(dumps(self.model), encoding="utf-8")
        (folder / "sweep.json").write_text(dumps(self.spec), encoding="utf-8")
        (folder / "results.arrow").write_bytes(arrow_bytes(self.results))
        if self.trace is not None:
            (folder / "trace.arrow").write_bytes(self.trace)
        (folder / "receipt.json").write_text(dumps(self.receipt), encoding="utf-8")


def arrow_bytes(table: Any) -> bytes:
    sink = pa.BufferOutputStream()
    table = pa.table(table)
    with pa.ipc.new_file(sink, table.schema) as writer:
        writer.write_table(table)
    return sink.getvalue().to_pybytes()


def _grid(spec: dict[str, Any]) -> list[tuple[str, list[float]]]:
    return [(name, [float(v) for v in values]) for name, values in sorted(spec.get("grid", {}).items())]


def parameters_of(spec: dict[str, Any], index: int) -> dict[str, float]:
    """The grid's values for a run, by its number in the results."""
    cell, out = index // spec["seeds"]["count"], {}
    for name, values in reversed(_grid(spec)):
        out[name] = values[cell % len(values)]
        cell //= len(values)
    return dict(sorted(out.items()))


def _finite(value: float) -> float | None:
    return value if math.isfinite(value) else None


def _columns(raw: bytes, name: str) -> bytes:
    """The table in a file, written again by this pyarrow, so that two versions of it can be compared."""
    try:
        return arrow_bytes(pa.ipc.open_file(raw).read_all().combine_chunks())
    except (pa.ArrowException, OSError, ValueError):
        raise ChoraError("receipt.artifact", f"{name} is not an Arrow file") from None


def _measure(model: dict[str, Any], spec: dict[str, Any], workers: int) -> tuple[dict[str, Any], _engine.Model, _engine.Columns]:
    """Everything in a receipt but the files and the signature."""
    schema.check("chora.sweep-v2", spec)
    compiled = compile_model(effective(model, spec))
    if not compiled.invariants():
        raise ChoraError("sweep.invariant", "the model has no invariant, so there is nothing to decide")
    grid, seeds = _grid(spec), spec["seeds"]
    with engine_errors():
        need = _engine.sweep_bytes(compiled, seeds["count"], grid, workers)
        if need > memory_limit():
            raise ChoraError("limit.memory", f"the sweep would need about {need >> 20} MB; {memory_limit() >> 20} MB are allowed")
        results, results_sha256, stopped = _engine.sweep(compiled, seeds.get("first", 0), seeds["count"], grid, workers)
        status = results["status"]
        breaches, invalid = int((status == 1).sum()), int((status > 1).sum())
        finding = None
        # Runs with untrustworthy numbers come first: they say that the model or its step is wrong.
        first = next((s for s in stopped if s["status"] != "BREACH"), stopped[0] if stopped else None)
        if invalid and first["status"] == "BREACH":  # it lies beyond the first thousand
            row = int((status > 1).argmax())
            first = {"index": row}
        if first is not None:
            finding = _finding(compiled, spec, first["index"])
    allowed = spec.get("allowed_breach_share", 0)
    body = {
        "schema": "chora.sim-receipt-v1",
        "engine": _engine.version(),
        "model_sha256": digest(model),
        "sweep_sha256": digest(spec),
        "results_sha256": results_sha256,
        "runs": len(status),
        "breaches": breaches,
        "invalid": invalid,
        "allowed_breach_share": allowed,
        "approved": not invalid and breaches <= allowed * len(status),
        "finding": finding,
    }
    return body, compiled, results


def _finding(compiled: _engine.Model, spec: dict[str, Any], index: int) -> dict[str, Any]:
    seed, parameters = spec["seeds"].get("first", 0) + index % spec["seeds"]["count"], parameters_of(spec, index)
    why = _engine.explain(compiled, seed, parameters, spec.get("window", WINDOW))
    single = [t["held"] for t in why["single"] if t["prevents"]]
    several = [t["held"] for t in why["several"] if t["prevents"]]
    return {
        **{k: why[k] for k in ("status", "reason", "where", "tick", "state_xxh64", "state_sha256", "window_start", "minimal")},
        "measured": _finite(why["measured"]),
        "limit": _finite(why["limit"]),
        "seed": seed,
        "parameters": parameters,
        "counterfactual": {"cause": "single" if single else "combination" if several else "none", "prevented_by": single or several, "tried": why["single"] + why["several"]},
    }


def _trace(compiled: _engine.Model, finding: dict[str, Any]) -> bytes:
    """All values from the start of the window to the breach. Large pools are left out, their sums stay."""
    with engine_errors():
        run = _engine.Session(compiled, seed=finding["seed"], parameters=finding["parameters"])
        run.forward(finding["tick"])
        watch, columns = [], 0
        for name, (_, count, _) in sorted(compiled.quantities().items()):
            if columns + count <= MAX_TRACE_COLUMNS:
                watch.append(name)
                columns += count
        return arrow_bytes(run.trace(watch, first=finding["window_start"]))


def _artifact(data: bytes) -> dict[str, str]:
    name = sha256(data)
    return {"uri": f"artifact://{name}.arrow", "sha256": name}


def run_sweep(
    model: dict[str, Any],
    spec: dict[str, Any],
    key: Ed25519PrivateKey | None = None,
    workers: int | None = None,
    *,
    signed_at: str | datetime | None = None,
) -> Run:
    body, compiled, results = _measure(model, spec, workers or threads())
    trace = _trace(compiled, body["finding"]) if body["finding"] else None
    table = pa.table(results)
    receipt = body | {"results": _artifact(arrow_bytes(table)), "trace": _artifact(trace) if trace else None}
    if key:
        receipt = sign(receipt, key, signed_at=signed_at)
    schema.check("chora.sim-receipt-v1", receipt)
    return Run(receipt, model, spec, table, trace)


def verify_run(folder: Path, trusted: Trusted, *, replay: bool = True, workers: int | None = None) -> dict[str, Any]:
    """Checks the signature, every file behind it and, with ``replay``, runs the sweep again. Raises on the
    first thing that does not hold; otherwise returns the receipt, whose ``approved`` may still be false."""
    receipt = read_json(folder / "receipt.json")
    schema.check("chora.sim-receipt-v1", receipt)
    check_signature(receipt, trusted)
    model, spec = read_json(folder / "model.json"), read_json(folder / "sweep.json")
    if digest(model) != receipt["model_sha256"] or digest(spec) != receipt["sweep_sha256"]:
        raise ChoraError("receipt.artifact", "the model or the sweep is not the one in the receipt")
    schema.check("chora.sweep-v2", spec)
    files = {name: read_bytes(folder / f"{name}.arrow", 1 << 30) for name in ("results", "trace") if receipt[name]}
    for name, raw in files.items():
        if sha256(raw) != receipt[name]["sha256"]:
            raise ChoraError("receipt.artifact", f"{name}.arrow is not the one in the receipt")
    allowed = spec.get("allowed_breach_share", 0)
    if receipt["allowed_breach_share"] != allowed or receipt["approved"] != (not receipt["invalid"] and receipt["breaches"] <= allowed * receipt["runs"]):
        raise ChoraError("receipt.verdict", "'approved' does not follow from the counts")
    if replay:
        if receipt["engine"] != _engine.version():
            raise ChoraError("replay.engine", f"the receipt was made by {receipt['engine']}, this is {_engine.version()}")
        body, compiled, results = _measure(model, spec, workers or threads())
        for name, value in body.items():
            if dumps(receipt[name]) != dumps(value):
                raise ChoraError("replay.differs", f"running the sweep again gives another '{name}'")
        if bool(receipt["trace"]) != bool(body["finding"]):
            raise ChoraError("replay.differs", "a trace belongs to a finding, and only to one")
        again = {"results": arrow_bytes(pa.table(results))} | ({"trace": _trace(compiled, body["finding"])} if body["finding"] else {})
        for name, raw in again.items():
            if _columns(files[name], name) != _columns(raw, name):
                raise ChoraError("replay.differs", f"running the sweep again gives another {name}.arrow")
    return receipt


def assert_zero_source(payload: Any) -> None:
    """Enforce zero-source isolation fail-closed (raises ``ZeroSourceViolation``)."""
    from chora.bridges.system_cascade import assert_zero_source as _assert_zero_source

    _assert_zero_source(payload)


def system_template(partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> dict[str, Any]:
    """Build a ``chora-system.template.json`` payload listing any missing required keys."""
    from chora.bridges.system_cascade import SYSTEM_SCHEMA, build_template

    return build_template(SYSTEM_SCHEMA, partial=partial, missing=missing)


def market_template(partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> dict[str, Any]:
    """Build a ``chora-market.template.json`` payload listing any missing required keys."""
    from chora.bridges.system_cascade import MARKET_SCHEMA, build_template

    return build_template(MARKET_SCHEMA, partial=partial, missing=missing)


def write_system_template(out_dir: Path, partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> Path:
    """Write ``chora-system.template.json`` into ``out_dir``."""
    from chora.bridges.system_cascade import SYSTEM_SCHEMA, write_template

    return write_template(out_dir, SYSTEM_SCHEMA, partial=partial, missing=missing, filename=SYSTEM_TEMPLATE_FILENAME)


def write_market_template(out_dir: Path, partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> Path:
    """Write ``chora-market.template.json`` into ``out_dir``."""
    from chora.bridges.system_cascade import MARKET_SCHEMA, write_template

    return write_template(out_dir, MARKET_SCHEMA, partial=partial, missing=missing, filename=MARKET_TEMPLATE_FILENAME)


def sweep_system(
    system: dict[str, Any],
    out: Path,
    *,
    execution_receipt: dict[str, Any] | None = None,
    key: Ed25519PrivateKey | None = None,
    runs: int | None = None,
) -> tuple[dict[str, Any], Run | None]:
    """Run a zero-source distributed system cascade sweep (ADR-0015 / BASANOS-248)."""
    from chora.bridges import system_cascade

    return system_cascade.hunt(
        system,
        out,
        execution_receipt=execution_receipt,
        key=key,
        runs=system_cascade.RUNS if runs is None else runs,
    )


def verify_system_reproduction(finding: dict[str, Any], execution_receipt: dict[str, Any]) -> dict[str, Any]:
    """Mark a ``model_result`` system cascade lead ``reproduced = True`` ONLY against a verified target receipt."""
    from chora.bridges.system_cascade import verify_reproduction

    return verify_reproduction(finding, execution_receipt)


def mev_template(partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> dict[str, Any]:
    """Build a ``chora-mev.template.json`` payload listing exact missing keys."""
    from chora.bridges.mev_sweep import build_template

    return build_template(partial=partial, missing=missing)


def write_mev_template(out_dir: Path, partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> Path:
    """Write ``chora-mev.template.json`` into ``out_dir``."""
    from chora.bridges.mev_sweep import write_template

    return write_template(out_dir, partial=partial, missing=missing, filename=MEV_TEMPLATE_FILENAME)


def chora_mev_route_closure(
    graph: Any,
    target_token: str,
    *,
    optimal_trade_size_usd: float,
    numeraires: tuple[str, ...] | list[str] | None = None,
    min_depth_multiplier: float = 3.0,
    as_of_block: int | None = None,
    observed_as_of_block: int | None = None,
    max_hops: int = 5,
) -> Any:
    """Domain I v3.0 MEV-106 Gate G3 bitemporal CSR flash-route closure query with CHORAVP1 viewport."""
    from chora.bridges import mev_routing

    return mev_routing.query_flash_route_closure(
        graph,
        target_token,
        optimal_trade_size_usd=optimal_trade_size_usd,
        numeraires=mev_routing.CANONICAL_NUMERAIRES if numeraires is None else numeraires,
        min_depth_multiplier=min_depth_multiplier,
        as_of_block=as_of_block,
        observed_as_of_block=observed_as_of_block,
        max_hops=max_hops,
    )


def chora_mev_sweep(
    mev: dict[str, Any],
    out: Path | None = None,
    *,
    seed: int = 0,
    trajectories: int | None = None,
) -> dict[str, Any]:
    """Domain I v3.0 MEV-108 zero-source ``chora-mev.template.json`` -> ``chora.witness-v1`` sweep."""
    from chora.bridges import mev_sweep

    return mev_sweep.sweep_mev(
        mev,
        out=out,
        seed=seed,
        trajectories=mev_sweep.DEFAULT_TRAJECTORIES if trajectories is None else trajectories,
    )


def physics_template(partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> dict[str, Any]:
    """Build a ``chora-physics.template.json`` payload listing exact missing physical keys (SAB-HW-05)."""
    from chora.bridges.physics_sweep import build_template

    return build_template(partial=partial, missing=missing)


def write_physics_template(out_dir: Path, partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> Path:
    """Write ``chora-physics.template.json`` into ``out_dir``."""
    from chora.bridges.physics_sweep import write_template

    return write_template(out_dir, partial=partial, missing=missing, filename=PHYSICS_TEMPLATE_FILENAME)


def chora_physics_sweep(
    physics: dict[str, Any],
    out: Path | None = None,
    *,
    seed: int | None = None,
    iterations: int | None = None,
) -> dict[str, Any]:
    """Domain IV ADR-0018 (MORPHE-110, 111, SAB-HW-05) zero-source multi-physics thermal & PDN droop sweep."""
    from chora.bridges import physics_sweep

    return physics_sweep.sweep_physics(
        physics,
        out=out,
        seed=seed,
        iterations=iterations,
    )


def life_template(partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> dict[str, Any]:
    """Build a ``chora-life.template.json`` payload listing exact missing milestone/runway keys."""
    from chora.bridges.life_sweep import build_template

    return build_template(partial=partial, missing=missing)


def write_life_template(out_dir: Path, partial: dict[str, Any] | None = None, missing: list[str] | None = None) -> Path:
    """Write ``chora-life.template.json`` into ``out_dir``."""
    from chora.bridges.life_sweep import write_template

    return write_template(out_dir, partial=partial, missing=missing, filename=LIFE_TEMPLATE_FILENAME)


def chora_life_sweep(
    life: dict[str, Any],
    out: Path | None = None,
    *,
    seed: int | None = None,
    iterations: int | None = None,
) -> dict[str, Any]:
    """Domain VI ADR-0019 (MODULO-203, 206) zero-PII stochastic milestone & financial runway sweep."""
    from chora.bridges import life_sweep

    return life_sweep.sweep_life(
        life,
        out=out,
        seed=seed,
        iterations=iterations,
    )


__all__ = [
    "COMPACT_THREADS",
    "LIFE_TEMPLATE_FILENAME",
    "MARKET_TEMPLATE_FILENAME",
    "MAX_TRACE_COLUMNS",
    "MEV_TEMPLATE_FILENAME",
    "PHYSICS_TEMPLATE_FILENAME",
    "STATUS",
    "SYSTEM_TEMPLATE_FILENAME",
    "WINDOW",
    "PiiViolation",
    "Run",
    "ZeroSourceViolation",
    "arrow_bytes",
    "assert_zero_source",
    "chora_life_sweep",
    "chora_mev_route_closure",
    "chora_mev_sweep",
    "chora_physics_sweep",
    "effective",
    "life_template",
    "market_template",
    "memory_limit",
    "mev_template",
    "parameters_of",
    "physics_template",
    "run_sweep",
    "sweep_system",
    "system_template",
    "threads",
    "verify_run",
    "verify_system_reproduction",
    "write_life_template",
    "write_market_template",
    "write_mev_template",
    "write_physics_template",
    "write_system_template",
]
