"""ADR-0021 (`LOGOS-230`) Bidirectional ``Logos`` <-> ``Chora`` Symbolic/Numerical Seam.

Implements both halves of the ``Logos`` (:8300) <-> ``Chora`` (:8200) co-verification contract
while keeping ``src/core/`` 100% pure and zero-sibling:

1. **Pre-Proof Fast ``boundary_hunt`` Falsification (``fast_boundary_hunt_for_logos``)**:
   Accepts a bounded ``chora.model-v1`` lowered from ``Logos``, runs strictly on the Fast Lane
   (``<= 64 MiB`` arena, ``< 100 ms`` wall budget, ``sampler: "boundary_hunt"``, zero
   ``heavy_solver.flock`` acquisition), and returns a compact ``< 2 KiB`` response carrying
   ``falsified: bool``, ``elapsed_ms < 100``, a ``logos.witness-v1``-compatible counterexample
   when falsified, and a schema-valid ``chora.receipt-v1`` so ``Logos`` can return ``REFUTED``
   without acquiring ``heavy_solver.flock``.

2. **``logos.envelope-v1`` Polytope Consumer (``apply_logos_envelope_to_model``,
   ``run_sweep_under_logos_envelope``)**:
   Validates canonical ``logos.envelope-v1`` envelopes fail-closed (raising
   ``EnvelopeRejectionError`` on ``VACUOUS_SPEC_ERROR``, ``REFUTED``,
   ``non_vacuous_covers_hit == 0``, or any clamp with ``proven == False``), binds proven
   ``max_sustained_toggle_alpha``, ``max_burst_toggle_alpha``, ``max_burst_window_cycles``,
   ``legal_power_states``, and proven ``parameter_clamps[]`` into ``chora.model-v1`` (or
   ``chora.physics-v1``) with ``source_kind`` in ``{"morphe_lumped", "noesis_cited"}`` bound
   to ``source_receipt_id`` (zero ``caller_assumed``), and executes deterministic Chora sweeps
   strictly within the proven polytope.
"""

from __future__ import annotations

import ast
import copy
import math
import time
from collections.abc import Mapping
from pathlib import Path
from typing import Any

from chora import kernel_v1, schema
from chora.bridges import physics_sweep
from chora.canonical import digest, dumps
from chora.errors import ChoraError, EnvelopeRejectionError
from chora.workspace import LIMIT, Workspace

LOGOS_ENVELOPE_SCHEMA = "logos.envelope-v1"
LOGOS_WITNESS_SCHEMA = "logos.witness-v1"
BOUNDARY_HUNT_RESPONSE_SCHEMA = "chora.logos_boundary_hunt-v1"
ENVELOPE_SWEEP_RESPONSE_SCHEMA = "chora.logos_envelope_sweep-v1"

LOGOS_FAST_LANE_ARENA_BYTES = kernel_v1.FAST_LANE_ARENA_BYTES  # 64 MiB
LOGOS_FAST_LANE_WALL_MS = 100.0
LOGOS_FAST_LANE_MAX_TRAJECTORIES = kernel_v1.FAST_LANE_MAX_TRAJECTORIES  # 256

PROVEN_PROOF_STATUSES = frozenset({"PROVEN_UNBOUNDED", "VERIFIED_BOUNDED"})
ALLOWED_ENVELOPE_SOURCE_KINDS = frozenset({"noesis_cited", "morphe_lumped"})
HARDWARE_BOUND_KEYS = frozenset(
    {
        "max_sustained_toggle_alpha",
        "max_burst_toggle_alpha",
        "max_burst_window_cycles",
        "legal_power_states",
    }
)
PHYSICS_SCHEMAS = frozenset({physics_sweep.PHYSICS_SCHEMA, physics_sweep.PHYSICS_TEMPLATE_SCHEMA})


def _to_finite_float(val: Any, label: str) -> float:
    if isinstance(val, bool) or not isinstance(val, (int, float)):
        raise EnvelopeRejectionError(f"{label} must be a finite number")
    out = float(val)
    if not math.isfinite(out):
        raise EnvelopeRejectionError(f"{label} must be finite")
    return out


def _param_interval(spec: Mapping[str, Any]) -> tuple[float, float] | None:
    """Return numeric interval ``(lo, hi)`` of a ``chora.model-v1`` parameter, if bound."""
    raw_range = spec.get("range")
    if isinstance(raw_range, list) and len(raw_range) == 2:
        lo, hi = float(raw_range[0]), float(raw_range[1])
        if math.isfinite(lo) and math.isfinite(hi):
            return (min(lo, hi), max(lo, hi))
    raw_val = spec.get("value")
    if isinstance(raw_val, list) and len(raw_val) == 2:
        lo, hi = float(raw_val[0]), float(raw_val[1])
        if math.isfinite(lo) and math.isfinite(hi):
            return (min(lo, hi), max(lo, hi))
    if not isinstance(raw_val, bool) and isinstance(raw_val, (int, float)):
        v = float(raw_val)
        if math.isfinite(v):
            return (v, v)
    return None


def _eval_interval_expr(node: ast.AST, params: Mapping[str, Mapping[str, Any]]) -> tuple[float, float] | None:
    """Safely evaluate an arithmetic AST expression to an interval ``(lo, hi)`` over bound parameters."""
    if isinstance(node, ast.Constant) and not isinstance(node.value, bool) and isinstance(node.value, (int, float)):
        v = float(node.value)
        return (v, v) if math.isfinite(v) else None
    if isinstance(node, ast.Name):
        spec = params.get(node.id)
        if spec is None:
            return None
        return _param_interval(spec)
    if isinstance(node, ast.UnaryOp):
        inner = _eval_interval_expr(node.operand, params)
        if inner is None:
            return None
        if isinstance(node.op, ast.UAdd):
            return inner
        if isinstance(node.op, ast.USub):
            return (-inner[1], -inner[0])
        return None
    if isinstance(node, ast.BinOp):
        left = _eval_interval_expr(node.left, params)
        right = _eval_interval_expr(node.right, params)
        if left is None or right is None:
            return None
        a0, a1 = left
        b0, b1 = right
        if isinstance(node.op, ast.Add):
            return (a0 + b0, a1 + b1)
        if isinstance(node.op, ast.Sub):
            return (a0 - b1, a1 - b0)
        if isinstance(node.op, ast.Mult):
            prods = (a0 * b0, a0 * b1, a1 * b0, a1 * b1)
            return (min(prods), max(prods))
        if isinstance(node.op, ast.Div):
            if b0 <= 0.0 <= b1:
                return None
            inv = (1.0 / b1, 1.0 / b0)
            prods = (a0 * inv[0], a0 * inv[1], a1 * inv[0], a1 * inv[1])
            return (min(prods), max(prods))
        return None
    if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id in ("min", "max") and len(node.args) >= 2:
        evaluated = [_eval_interval_expr(arg, params) for arg in node.args]
        if any(item is None for item in evaluated):
            return None
        bounds = [item for item in evaluated if item is not None]
        if node.func.id == "min":
            return (min(b[0] for b in bounds), min(b[1] for b in bounds))
        return (max(b[0] for b in bounds), max(b[1] for b in bounds))
    return None


def _collect_identifiers(node: ast.AST) -> set[str]:
    names: set[str] = set()
    for child in ast.walk(node):
        if isinstance(child, ast.Name):
            names.add(child.id)
    return names


def _clamp_parameter_spec(
    params: dict[str, dict[str, Any]],
    param_name: str,
    *,
    lo: float | None = None,
    hi: float | None = None,
    param_type: str = "f64",
    source_kind: str,
    source_ref: str,
    source_digest: str,
    clamp_label: str,
) -> bool:
    """Tighten or bind ``params[param_name]`` into ``[lo, hi]`` with Logos provenance.

    Fails closed with ``EnvelopeRejectionError`` if the intersection with an existing range
    is empty (infeasible polytope).
    """
    if lo is not None and hi is not None and lo > hi + 1e-12:
        raise EnvelopeRejectionError(
            f"infeasible polytope for {param_name!r} under {clamp_label}: lower bound {lo} exceeds upper bound {hi}",
            reason="infeasible_polytope",
        )

    existing = params.get(param_name)
    if existing is None:
        if lo is not None and hi is not None:
            mid = 0.5 * (lo + hi)
            spec: dict[str, Any] = {
                "type": param_type,
                "value": round(mid) if param_type in ("u64", "i64") else mid,
                "status": "bound",
                "source_kind": source_kind,
                "source_ref": source_ref,
                "source_digest": source_digest,
            }
            if hi > lo:
                spec["range"] = [lo, hi]
        else:
            bound_val = lo if lo is not None else hi
            assert bound_val is not None
            spec = {
                "type": param_type,
                "value": round(bound_val) if param_type in ("u64", "i64") else bound_val,
                "status": "bound",
                "source_kind": source_kind,
                "source_ref": source_ref,
                "source_digest": source_digest,
            }
        params[param_name] = spec
        return True

    target_type = str(existing.get("type", param_type))
    cur_range = existing.get("range")
    if isinstance(cur_range, list) and len(cur_range) == 2:
        new_lo = float(cur_range[0])
        new_hi = float(cur_range[1])
        if lo is not None:
            new_lo = max(new_lo, lo)
        if hi is not None:
            new_hi = min(new_hi, hi)
        if new_lo > new_hi + 1e-12:
            raise EnvelopeRejectionError(
                f"infeasible polytope for {param_name!r} under {clamp_label}: range [{cur_range[0]}, {cur_range[1]}] "
                f"has empty intersection with [{lo}, {hi}]",
                reason="infeasible_polytope",
            )
        new_lo = min(new_lo, new_hi)
        existing["range"] = [new_lo, new_hi]
        cur_val = existing.get("value")
        if cur_val is None or isinstance(cur_val, bool) or not isinstance(cur_val, (int, float)):
            clamped_val = 0.5 * (new_lo + new_hi)
        else:
            clamped_val = min(max(float(cur_val), new_lo), new_hi)
        existing["value"] = round(clamped_val) if target_type in ("u64", "i64") else clamped_val
    else:
        cur_val = existing.get("value")
        if cur_val is None or isinstance(cur_val, bool) or not isinstance(cur_val, (int, float)):
            if lo is not None and hi is not None:
                clamped_val = 0.5 * (lo + hi)
                if hi > lo:
                    existing["range"] = [lo, hi]
            else:
                clamped_val = lo if lo is not None else (hi if hi is not None else 0.0)
        else:
            clamped_val = float(cur_val)
            if lo is not None:
                clamped_val = max(clamped_val, lo)
            if hi is not None:
                clamped_val = min(clamped_val, hi)
            if lo is not None and hi is not None and hi > lo and existing.get("status") == "unbound":
                existing["range"] = [lo, hi]
        existing["value"] = round(clamped_val) if target_type in ("u64", "i64") else clamped_val

    existing["status"] = "bound"
    existing["source_kind"] = source_kind
    existing["source_ref"] = source_ref
    existing["source_digest"] = source_digest
    return True


def _apply_parsed_clamp_expr(
    expr: str,
    params: dict[str, dict[str, Any]],
    *,
    source_kind: str,
    source_ref: str,
    source_digest: str,
) -> list[str]:
    """Parse a proven comparison expression (e.g. ``lease_timeout_ms >= 3 * max_fsync_stall_ms``)
    and tighten affected parameter ranges/values in ``params``.

    Returns the list of parameter names updated.
    """
    try:
        parsed = ast.parse(expr, mode="eval")
    except SyntaxError:
        return []
    body = parsed.body
    if not isinstance(body, ast.Compare) or not body.ops or len(body.ops) > 2:
        return []

    updated: list[str] = []
    operands: list[ast.AST] = [body.left, *body.comparators]
    for op, lhs, rhs in zip(body.ops, operands[:-1], operands[1:], strict=True):
        if isinstance(lhs, ast.Name) and lhs.id not in _collect_identifiers(rhs):
            rhs_iv = _eval_interval_expr(rhs, params)
            if rhs_iv is not None:
                rhs_lo, rhs_hi = rhs_iv
                if isinstance(op, (ast.GtE, ast.Gt)):
                    _clamp_parameter_spec(
                        params,
                        lhs.id,
                        lo=rhs_hi,
                        source_kind=source_kind,
                        source_ref=source_ref,
                        source_digest=source_digest,
                        clamp_label=expr,
                    )
                    updated.append(lhs.id)
                elif isinstance(op, (ast.LtE, ast.Lt)):
                    _clamp_parameter_spec(
                        params,
                        lhs.id,
                        hi=rhs_lo,
                        source_kind=source_kind,
                        source_ref=source_ref,
                        source_digest=source_digest,
                        clamp_label=expr,
                    )
                    updated.append(lhs.id)
                elif isinstance(op, ast.Eq) and math.isclose(rhs_lo, rhs_hi, rel_tol=1e-12, abs_tol=1e-12):
                    _clamp_parameter_spec(
                        params,
                        lhs.id,
                        lo=rhs_lo,
                        hi=rhs_hi,
                        source_kind=source_kind,
                        source_ref=source_ref,
                        source_digest=source_digest,
                        clamp_label=expr,
                    )
                    updated.append(lhs.id)
                continue

        if isinstance(rhs, ast.Name) and rhs.id not in _collect_identifiers(lhs):
            lhs_iv = _eval_interval_expr(lhs, params)
            if lhs_iv is not None:
                lhs_lo, lhs_hi = lhs_iv
                if isinstance(op, (ast.LtE, ast.Lt)):
                    # lhs <= rhs  ==>  rhs >= lhs_hi
                    _clamp_parameter_spec(
                        params,
                        rhs.id,
                        lo=lhs_hi,
                        source_kind=source_kind,
                        source_ref=source_ref,
                        source_digest=source_digest,
                        clamp_label=expr,
                    )
                    updated.append(rhs.id)
                elif isinstance(op, (ast.GtE, ast.Gt)):
                    # lhs >= rhs  ==>  rhs <= lhs_lo
                    _clamp_parameter_spec(
                        params,
                        rhs.id,
                        hi=lhs_lo,
                        source_kind=source_kind,
                        source_ref=source_ref,
                        source_digest=source_digest,
                        clamp_label=expr,
                    )
                    updated.append(rhs.id)
                elif isinstance(op, ast.Eq) and math.isclose(lhs_lo, lhs_hi, rel_tol=1e-12, abs_tol=1e-12):
                    _clamp_parameter_spec(
                        params,
                        rhs.id,
                        lo=lhs_lo,
                        hi=lhs_hi,
                        source_kind=source_kind,
                        source_ref=source_ref,
                        source_digest=source_digest,
                        clamp_label=expr,
                    )
                    updated.append(rhs.id)
    return updated


def validate_logos_envelope(envelope: Mapping[str, Any]) -> tuple[dict[str, Any], str]:
    """Validate canonical ``logos.envelope-v1`` fail-closed.

    Raises ``EnvelopeRejectionError`` on:
    - schema violation (wrong ``schema``, missing ``source_receipt_id`` or ``operating_bounds``, etc.)
    - ``proof_status`` not in ``("PROVEN_UNBOUNDED", "VERIFIED_BOUNDED")`` (e.g. ``VACUOUS_SPEC_ERROR``, ``REFUTED``)
    - ``non_vacuous_covers_hit == 0`` (or ``< 1``)
    - inconsistent toggle bounds (``max_sustained_toggle_alpha > max_burst_toggle_alpha``)
    - any clamp in ``operating_bounds.parameter_clamps`` with ``proven != True``
    """
    if not isinstance(envelope, Mapping):
        raise EnvelopeRejectionError("logos.envelope-v1 must be a JSON object", reason="invalid_envelope")

    env_copy = copy.deepcopy(dict(envelope))
    try:
        schema.check(LOGOS_ENVELOPE_SCHEMA, env_copy)
    except ChoraError as exc:
        raise EnvelopeRejectionError(exc.detail, reason="schema_invalid") from exc

    source_receipt_id = str(env_copy.get("source_receipt_id", "")).strip()
    if not source_receipt_id:
        raise EnvelopeRejectionError("logos.envelope-v1 requires a non-empty source_receipt_id", reason="missing_receipt_id")

    proof_status = str(env_copy.get("proof_status", ""))
    if proof_status == "VACUOUS_SPEC_ERROR":
        raise EnvelopeRejectionError(
            f"rejected logos.envelope-v1 ({source_receipt_id}): VACUOUS_SPEC_ERROR cannot drive Chora sweeps",
            reason="vacuous_spec",
        )
    if proof_status == "REFUTED":
        raise EnvelopeRejectionError(
            f"rejected logos.envelope-v1 ({source_receipt_id}): REFUTED proof cannot drive Chora sweeps",
            reason="refuted_spec",
        )
    if proof_status not in PROVEN_PROOF_STATUSES:
        raise EnvelopeRejectionError(
            f"rejected logos.envelope-v1 ({source_receipt_id}): proof_status={proof_status!r} is not in {sorted(PROVEN_PROOF_STATUSES)}",
            reason="unproven_status",
        )

    covers = env_copy.get("non_vacuous_covers_hit")
    if isinstance(covers, bool) or not isinstance(covers, int) or covers < 1:
        raise EnvelopeRejectionError(
            f"rejected vacuous logos.envelope-v1 ({source_receipt_id}): non_vacuous_covers_hit={covers!r} (must be >= 1)",
            reason="vacuous_covers",
        )

    bounds = env_copy.get("operating_bounds")
    if not isinstance(bounds, Mapping):
        raise EnvelopeRejectionError("logos.envelope-v1 requires operating_bounds object", reason="missing_bounds")

    sustained = bounds.get("max_sustained_toggle_alpha")
    burst = bounds.get("max_burst_toggle_alpha")
    if sustained is not None:
        sustained_f = _to_finite_float(sustained, "operating_bounds.max_sustained_toggle_alpha")
        if not 0.0 <= sustained_f <= 1.0:
            raise EnvelopeRejectionError("max_sustained_toggle_alpha must lie in [0, 1]", reason="invalid_bounds")
    if burst is not None:
        burst_f = _to_finite_float(burst, "operating_bounds.max_burst_toggle_alpha")
        if not 0.0 <= burst_f <= 1.0:
            raise EnvelopeRejectionError("max_burst_toggle_alpha must lie in [0, 1]", reason="invalid_bounds")
    if sustained is not None and burst is not None and float(sustained) > float(burst):
        raise EnvelopeRejectionError(
            f"invalid toggle envelope: max_sustained_toggle_alpha ({sustained}) > max_burst_toggle_alpha ({burst})",
            reason="invalid_bounds",
        )

    clamps = bounds.get("parameter_clamps") or []
    for idx, clamp in enumerate(clamps):
        if not isinstance(clamp, Mapping):
            raise EnvelopeRejectionError(f"parameter_clamps[{idx}] must be an object", reason="invalid_clamp")
        if clamp.get("proven") is not True:
            raise EnvelopeRejectionError(
                f"unverified parameter clamp rejected fail-closed: {clamp.get('expr')!r} (proven={clamp.get('proven')!r})",
                reason="unproven_clamp",
            )
        if not str(clamp.get("expr", "")).strip():
            raise EnvelopeRejectionError(f"parameter_clamps[{idx}] requires a non-empty expr", reason="invalid_clamp")
        c_min = clamp.get("min")
        c_max = clamp.get("max")
        if c_min is not None and c_max is not None and float(c_min) > float(c_max):
            raise EnvelopeRejectionError(
                f"parameter_clamps[{idx}] ({clamp.get('expr')!r}) has min ({c_min}) > max ({c_max})",
                reason="invalid_clamp",
            )

    envelope_sha256 = digest(env_copy)
    return env_copy, envelope_sha256


def _resolve_envelope_source_kind(operating_bounds: Mapping[str, Any], source_kind: str | None) -> str:
    if source_kind is not None:
        if source_kind not in ALLOWED_ENVELOPE_SOURCE_KINDS:
            raise EnvelopeRejectionError(
                f"invalid provenance source_kind={source_kind!r}; logos.envelope-v1 bindings must use one of {sorted(ALLOWED_ENVELOPE_SOURCE_KINDS)} (zero caller_assumed)",
                reason="invalid_provenance",
            )
        return source_kind
    if any(k in operating_bounds for k in HARDWARE_BOUND_KEYS):
        return "morphe_lumped"
    return "noesis_cited"


def build_logos_witness(receipt: Mapping[str, Any], chora_witness: Mapping[str, Any]) -> dict[str, Any]:
    """Translate a Chora ``kernel_v1`` ``min_violating_witness`` into a ``logos.witness-v1`` payload."""
    ordered = chora_witness.get("ordered_events") or []
    trace = [
        {
            "step": int(ev["step_or_time_ns"]),
            "transition": str(ev["transition_id"]),
            "state": {str(k): float(v) for k, v in (ev.get("state_snapshot") or {}).items()},
        }
        for ev in ordered
    ]
    witness_body: dict[str, Any] = {
        "schema": LOGOS_WITNESS_SCHEMA,
        "witness_kind": "state_trace" if trace else "input_assignment",
        "source": "chora.boundary_hunt",
        "model_id": str(receipt["model_id"]),
        "model_sha256": str(receipt["model_sha256"]),
        "invariant_id": str(chora_witness["invariant_id"]),
        "margin": float(chora_witness["margin"]),
        "violation_step_or_time_ns": int(chora_witness.get("violation_step_or_time_ns", 0)),
        "trajectory_id": int(chora_witness["trajectory_id"]),
        "master_seed": int(chora_witness["master_seed"]),
        "input_assignment": {str(k): float(v) for k, v in (chora_witness.get("parameter_point") or {}).items()},
        "trace": trace,
        "chora_witness_sha256": str(chora_witness["witness_sha256"]),
    }
    witness_body["witness_sha256"] = digest(witness_body)
    return witness_body


def _compact_boundary_hunt_result(
    payload: dict[str, Any],
    *,
    ws: Workspace | None = None,
) -> dict[str, Any]:
    """Ensure the boundary-hunt payload fits strictly within ``< 2 KiB`` while retaining
    ``falsified``, ``elapsed_ms``, ``logos.witness-v1``, and a schema-valid ``chora.receipt-v1``.
    """
    compact = copy.deepcopy(payload)
    if ws is not None:
        compact["spill_uri"] = ws.artifact(dumps(payload).encode("utf-8"), "json")
        if payload.get("witness") is not None:
            compact["witness_uri"] = ws.artifact(dumps(payload["witness"]).encode("utf-8"), "json")

    if len(dumps(compact).encode("utf-8")) < LIMIT:
        return compact

    # Avoid duplicating min_violating_witness inside receipt when logos.witness-v1 is already present
    receipt = compact.get("receipt")
    if isinstance(receipt, dict):
        receipt["min_violating_witness"] = None
        if len(dumps(compact).encode("utf-8")) < LIMIT:
            return compact
        receipt.pop("summary", None)
        if len(dumps(compact).encode("utf-8")) < LIMIT:
            return compact

    # Trim trace to first and violating step if the counterexample trajectory is long
    witness = compact.get("witness")
    if isinstance(witness, dict) and isinstance(witness.get("trace"), list) and len(witness["trace"]) > 2:
        total = len(witness["trace"])
        witness["trace"] = [witness["trace"][0], witness["trace"][-1]]
        witness["trace_truncated"] = True
        witness["trace_total_steps"] = total
        if len(dumps(compact).encode("utf-8")) < LIMIT:
            return compact
        witness["trace"] = [witness["trace"][-1]]
        if len(dumps(compact).encode("utf-8")) < LIMIT:
            return compact
        witness["trace"] = []
        if len(dumps(compact).encode("utf-8")) < LIMIT:
            return compact

    # Drop secondary diagnostic keys before shrinking input_assignment
    for opt_key in ("arena_estimate_bytes", "wall_budget_ms", "witness_uri"):
        compact.pop(opt_key, None)
        if len(dumps(compact).encode("utf-8")) < LIMIT:
            return compact

    if isinstance(witness, dict) and isinstance(witness.get("input_assignment"), dict) and len(witness["input_assignment"]) > 4:
        items = list(witness["input_assignment"].items())[:4]
        witness["input_assignment"] = dict(items)
        witness["input_assignment_truncated"] = True
        if len(dumps(compact).encode("utf-8")) < LIMIT:
            return compact

    if isinstance(receipt, dict):
        receipt.pop("missing_parameters", None)
        receipt.pop("rejected_parameters", None)
    return compact


def fast_boundary_hunt_for_logos(
    model: Mapping[str, Any],
    *,
    max_wall_ms: float = LOGOS_FAST_LANE_WALL_MS,
    max_trajectories: int = LOGOS_FAST_LANE_MAX_TRAJECTORIES,
    threads: int | None = None,
    ws: Workspace | None = None,
) -> dict[str, Any]:
    """ADR-0021 pre-proof fast ``boundary_hunt`` falsification for ``Logos`` (:8300).

    Executes strictly on the Fast Lane (``<= 64 MiB`` arena, ``< 100 ms`` wall budget,
    ``sampler: "boundary_hunt"``, zero ``heavy_solver.flock`` acquisition) and returns a
    compact ``< 2 KiB`` response containing ``falsified``, ``elapsed_ms``, a
    ``logos.witness-v1`` counterexample payload (when falsified), and a schema-valid
    ``chora.receipt-v1``.
    """
    t0 = time.perf_counter_ns()
    if isinstance(max_wall_ms, bool) or not isinstance(max_wall_ms, (int, float)) or not (0.0 < float(max_wall_ms) <= LOGOS_FAST_LANE_WALL_MS):
        raise ChoraError("request.invalid", f"max_wall_ms must lie in (0, {LOGOS_FAST_LANE_WALL_MS}]")
    if isinstance(max_trajectories, bool) or not isinstance(max_trajectories, int) or not (1 <= max_trajectories <= LOGOS_FAST_LANE_MAX_TRAJECTORIES):
        raise ChoraError("request.invalid", f"max_trajectories must be an integer in [1, {LOGOS_FAST_LANE_MAX_TRAJECTORIES}]")

    candidate = copy.deepcopy(dict(model))
    schema.check("chora.model-v1", candidate)

    # Enforce boundary_hunt sampler and witness emission
    candidate["sampler"] = "boundary_hunt"
    outputs = list(candidate.get("outputs") or [])
    for required_out in ("receipt", "min_violating_witness"):
        if required_out not in outputs:
            outputs.append(required_out)
    candidate["outputs"] = outputs

    det = candidate["determinism"]
    trajs = int(det.get("trajectories", 1))
    est_bytes = kernel_v1.estimate_model_arena_bytes(candidate)
    if est_bytes > LOGOS_FAST_LANE_ARENA_BYTES or trajs > max_trajectories:
        raise ChoraError(
            "logos.fast_lane_budget",
            f"model exceeds Logos Fast Lane boundary_hunt budget (arena={est_bytes} B > {LOGOS_FAST_LANE_ARENA_BYTES} B "
            f"or trajectories={trajs} > {max_trajectories})",
        )

    eff_threads = min(kernel_v1.FAST_LANE_THREADS, max(1, int(threads or det.get("threads", kernel_v1.FAST_LANE_THREADS))))

    # < 1 ms provenance pre-flight (fail closed before launching C++17 chora-cli)
    preflight = kernel_v1.validate_provenance(candidate)
    if preflight.status != "ok":
        receipt = kernel_v1.validate_model(candidate)
        elapsed_ms = (time.perf_counter_ns() - t0) / 1e6
        payload: dict[str, Any] = {
            "schema": BOUNDARY_HUNT_RESPONSE_SCHEMA,
            "ok": True,
            "approved": False,
            "mode": "boundary_hunt",
            "lane": "fast",
            "flock_acquired": False,
            "flock_wait_ms": 0.0,
            "arena_estimate_bytes": est_bytes,
            "elapsed_ms": round(elapsed_ms, 3),
            "wall_budget_ms": float(max_wall_ms),
            "falsified": False,
            "logos_verdict": receipt["status"],
            "skip_heavy_solver": False,
            "witness": None,
            "receipt": receipt,
        }
        return _compact_boundary_hunt_result(payload, ws=ws)

    canonical_str = dumps(candidate)
    pre_ms = (time.perf_counter_ns() - t0) / 1e6
    remaining_s = max(0.005, (float(max_wall_ms) - pre_ms) / 1000.0)
    # Fast Lane execution: NEVER acquires heavy_solver.flock!
    receipt = kernel_v1._run_cli(["run-sweep", "-", "--threads", str(eff_threads)], canonical_str, timeout_s=remaining_s)
    receipt["lane"] = "fast"
    receipt["flock_wait_ms"] = 0.0
    schema.check("chora.receipt-v1", receipt)

    elapsed_ms = (time.perf_counter_ns() - t0) / 1e6
    falsified = receipt["status"] == "invariant_violated"
    logos_witness: dict[str, Any] | None = None
    if falsified and receipt.get("min_violating_witness") is not None:
        schema.check("chora.witness-v1", receipt["min_violating_witness"])
        logos_witness = build_logos_witness(receipt, receipt["min_violating_witness"])

    payload = {
        "schema": BOUNDARY_HUNT_RESPONSE_SCHEMA,
        "ok": True,
        "approved": not falsified and receipt["status"] == "verified_envelope",
        "mode": "boundary_hunt",
        "lane": "fast",
        "flock_acquired": False,
        "flock_wait_ms": 0.0,
        "arena_estimate_bytes": est_bytes,
        "elapsed_ms": round(elapsed_ms, 3),
        "wall_budget_ms": float(max_wall_ms),
        "falsified": falsified,
        "logos_verdict": "REFUTED" if falsified else "INCONCLUSIVE_FAST_PASS",
        "skip_heavy_solver": falsified,
        "witness": logos_witness,
        "receipt": receipt,
    }
    return _compact_boundary_hunt_result(payload, ws=ws)


def bind_logos_envelope(
    model: Mapping[str, Any],
    envelope: Mapping[str, Any],
    *,
    source_kind: str | None = None,
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Validate ``logos.envelope-v1`` and bind its proven polytope into a ``chora.model-v1``.

    Returns ``(bound_model, binding_metadata)``. Fails closed with ``EnvelopeRejectionError`` on
    vacuous, refuted, or unproven clamps, and guarantees zero ``caller_assumed`` provenance.
    """
    validated_env, envelope_sha256 = validate_logos_envelope(envelope)
    bound_model = copy.deepcopy(dict(model))
    schema.check("chora.model-v1", bound_model)

    source_receipt_id = str(validated_env["source_receipt_id"])
    bounds = validated_env["operating_bounds"]
    resolved_source_kind = _resolve_envelope_source_kind(bounds, source_kind)
    source_ref = f"logos://receipt/{source_receipt_id}"
    source_digest = f"sha256:{envelope_sha256}"

    # Enforce strict provenance policy: zero caller_assumed!
    policy = bound_model.setdefault("provenance_policy", {})
    policy["allow_caller_assumed"] = False
    policy["halt_on_unbound"] = True

    params: dict[str, dict[str, Any]] = bound_model.setdefault("parameters", {})
    bound_param_names: set[str] = set()
    applied_clamps: list[str] = []

    sustained_alpha = bounds.get("max_sustained_toggle_alpha")
    if sustained_alpha is not None:
        alpha_val = float(sustained_alpha)
        _clamp_parameter_spec(
            params,
            "max_sustained_toggle_alpha",
            lo=alpha_val,
            hi=alpha_val,
            param_type="f64",
            source_kind=resolved_source_kind,
            source_ref=source_ref,
            source_digest=source_digest,
            clamp_label="operating_bounds.max_sustained_toggle_alpha",
        )
        bound_param_names.add("max_sustained_toggle_alpha")
        for alias in ("sustained_toggle_alpha", "toggle_alpha"):
            if alias in params:
                _clamp_parameter_spec(
                    params,
                    alias,
                    hi=alpha_val if alias == "sustained_toggle_alpha" else float(bounds.get("max_burst_toggle_alpha", alpha_val)),
                    param_type="f64",
                    source_kind=resolved_source_kind,
                    source_ref=source_ref,
                    source_digest=source_digest,
                    clamp_label="operating_bounds.max_sustained_toggle_alpha",
                )
                bound_param_names.add(alias)

    burst_alpha = bounds.get("max_burst_toggle_alpha")
    if burst_alpha is not None:
        burst_val = float(burst_alpha)
        _clamp_parameter_spec(
            params,
            "max_burst_toggle_alpha",
            lo=burst_val,
            hi=burst_val,
            param_type="f64",
            source_kind=resolved_source_kind,
            source_ref=source_ref,
            source_digest=source_digest,
            clamp_label="operating_bounds.max_burst_toggle_alpha",
        )
        bound_param_names.add("max_burst_toggle_alpha")
        for alias in ("burst_toggle_alpha", "toggle_alpha"):
            if alias in params:
                _clamp_parameter_spec(
                    params,
                    alias,
                    hi=burst_val,
                    param_type="f64",
                    source_kind=resolved_source_kind,
                    source_ref=source_ref,
                    source_digest=source_digest,
                    clamp_label="operating_bounds.max_burst_toggle_alpha",
                )
                bound_param_names.add(alias)

    burst_cycles = bounds.get("max_burst_window_cycles")
    if burst_cycles is not None:
        cycles_int = int(burst_cycles)
        _clamp_parameter_spec(
            params,
            "max_burst_window_cycles",
            lo=float(cycles_int),
            hi=float(cycles_int),
            param_type="u64",
            source_kind=resolved_source_kind,
            source_ref=source_ref,
            source_digest=source_digest,
            clamp_label="operating_bounds.max_burst_window_cycles",
        )
        bound_param_names.add("max_burst_window_cycles")
        for alias in ("burst_window_cycles", "burst_duration_cycles"):
            if alias in params:
                _clamp_parameter_spec(
                    params,
                    alias,
                    hi=float(cycles_int),
                    param_type="u64",
                    source_kind=resolved_source_kind,
                    source_ref=source_ref,
                    source_digest=source_digest,
                    clamp_label="operating_bounds.max_burst_window_cycles",
                )
                bound_param_names.add(alias)

    legal_power_states: list[str] = list(bounds.get("legal_power_states") or [])
    if legal_power_states:
        state_count = len(legal_power_states)
        max_idx = state_count - 1
        _clamp_parameter_spec(
            params,
            "legal_power_state_count",
            lo=float(state_count),
            hi=float(state_count),
            param_type="u64",
            source_kind=resolved_source_kind,
            source_ref=source_ref,
            source_digest=source_digest,
            clamp_label="operating_bounds.legal_power_states",
        )
        _clamp_parameter_spec(
            params,
            "legal_power_state_max_idx",
            lo=float(max_idx),
            hi=float(max_idx),
            param_type="u64",
            source_kind=resolved_source_kind,
            source_ref=source_ref,
            source_digest=source_digest,
            clamp_label="operating_bounds.legal_power_states",
        )
        bound_param_names.update({"legal_power_state_count", "legal_power_state_max_idx"})
        for alias in ("power_state_idx", "power_state"):
            if alias in params:
                _clamp_parameter_spec(
                    params,
                    alias,
                    lo=0.0,
                    hi=float(max_idx),
                    param_type="u64",
                    source_kind=resolved_source_kind,
                    source_ref=source_ref,
                    source_digest=source_digest,
                    clamp_label="operating_bounds.legal_power_states",
                )
                bound_param_names.add(alias)

        state_vars = bound_model.get("state") or {}
        invariants = bound_model.setdefault("invariants", [])
        existing_inv_ids = {str(inv.get("id")) for inv in invariants}
        for state_name in ("power_state", "power_state_idx"):
            inv_id = f"logos_legal_{state_name}"
            if state_name in state_vars and inv_id not in existing_inv_ids:
                invariants.append(
                    {
                        "id": inv_id,
                        "expr": f"{state_name} >= 0 && {state_name} <= legal_power_state_max_idx",
                        "margin_expr": f"legal_power_state_max_idx - {state_name}",
                    }
                )
                existing_inv_ids.add(inv_id)

    # Apply proven parameter_clamps[]
    known_state = set((bound_model.get("state") or {}).keys())
    invariants = bound_model.setdefault("invariants", [])
    existing_inv_ids = {str(inv.get("id")) for inv in invariants}

    for idx, clamp in enumerate(bounds.get("parameter_clamps") or []):
        expr = str(clamp["expr"]).strip()
        applied_clamps.append(expr)

        # 1. Explicit parameter/min/max bounds if supplied
        explicit_param = clamp.get("parameter")
        c_min = clamp.get("min")
        c_max = clamp.get("max")
        if explicit_param is not None and (c_min is not None or c_max is not None):
            _clamp_parameter_spec(
                params,
                str(explicit_param),
                lo=float(c_min) if c_min is not None else None,
                hi=float(c_max) if c_max is not None else None,
                source_kind=resolved_source_kind,
                source_ref=source_ref,
                source_digest=source_digest,
                clamp_label=expr,
            )
            bound_param_names.add(str(explicit_param))

        # 2. AST-parsed inequality tightening (e.g., "lease_timeout_ms >= 3 * max_fsync_stall_ms")
        updated = _apply_parsed_clamp_expr(
            expr,
            params,
            source_kind=resolved_source_kind,
            source_ref=source_ref,
            source_digest=source_digest,
        )
        bound_param_names.update(updated)

        # 3. If all referenced identifiers exist in model parameters/state, register a proven runtime guard invariant
        try:
            ast_node = ast.parse(expr, mode="eval").body
        except SyntaxError:
            ast_node = None
        if ast_node is not None and isinstance(ast_node, ast.Compare) and len(ast_node.ops) == 1:
            ids = _collect_identifiers(ast_node)
            known_symbols = set(params.keys()) | known_state
            inv_id = f"logos_clamp_{idx}"
            if ids and ids.issubset(known_symbols) and inv_id not in existing_inv_ids:
                invariants.append({"id": inv_id, "expr": expr})
                existing_inv_ids.add(inv_id)

    # Verify zero caller_assumed parameters were introduced by the envelope
    for name in bound_param_names:
        if params[name].get("source_kind") == "caller_assumed":
            raise EnvelopeRejectionError(f"internal provenance violation: {name} marked caller_assumed", reason="invalid_provenance")

    schema.check("chora.model-v1", bound_model)

    binding_meta: dict[str, Any] = {
        "schema": LOGOS_ENVELOPE_SCHEMA,
        "source_receipt_id": source_receipt_id,
        "solver": validated_env.get("solver"),
        "proof_status": validated_env["proof_status"],
        "non_vacuous_covers_hit": validated_env["non_vacuous_covers_hit"],
        "envelope_sha256": envelope_sha256,
        "source_kind": resolved_source_kind,
        "source_ref": source_ref,
        "bound_parameters": sorted(bound_param_names),
        "applied_clamps": applied_clamps,
        "legal_power_states": legal_power_states,
    }
    return bound_model, binding_meta


def apply_logos_envelope_to_model(
    model: Mapping[str, Any],
    envelope: Mapping[str, Any],
    *,
    source_kind: str | None = None,
) -> dict[str, Any]:
    """Validate ``logos.envelope-v1`` and return a new ``chora.model-v1`` bound to the proven polytope."""
    bound_model, _ = bind_logos_envelope(model, envelope, source_kind=source_kind)
    return bound_model


def apply_logos_envelope_to_physics(
    physics_doc: Mapping[str, Any],
    envelope: Mapping[str, Any],
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Validate ``logos.envelope-v1`` and bind its proven switching bounds into a ``chora.physics-v1`` document."""
    validated_env, envelope_sha256 = validate_logos_envelope(envelope)
    bound_doc = copy.deepcopy(dict(physics_doc))
    physics_sweep.assert_zero_source(bound_doc)

    bounds = validated_env["operating_bounds"]
    source_receipt_id = str(validated_env["source_receipt_id"])
    bound_doc["logos_envelope_ref"] = f"sha256:{envelope_sha256}"

    clock_domain = bound_doc.setdefault("clock_domain", {})
    bound_fields: list[str] = ["logos_envelope_ref"]
    if "max_burst_toggle_alpha" in bounds:
        burst_alpha = float(bounds["max_burst_toggle_alpha"])
        existing_alpha = clock_domain.get("max_burst_toggle_alpha")
        clock_domain["max_burst_toggle_alpha"] = min(float(existing_alpha), burst_alpha) if isinstance(existing_alpha, (int, float)) and not isinstance(existing_alpha, bool) else burst_alpha
        bound_fields.append("clock_domain.max_burst_toggle_alpha")
    if "max_burst_window_cycles" in bounds:
        burst_cycles = int(bounds["max_burst_window_cycles"])
        existing_cycles = clock_domain.get("burst_duration_cycles")
        clock_domain["burst_duration_cycles"] = min(int(existing_cycles), burst_cycles) if isinstance(existing_cycles, int) and not isinstance(existing_cycles, bool) else burst_cycles
        bound_fields.append("clock_domain.burst_duration_cycles")

    binding_meta: dict[str, Any] = {
        "schema": LOGOS_ENVELOPE_SCHEMA,
        "source_receipt_id": source_receipt_id,
        "solver": validated_env.get("solver"),
        "proof_status": validated_env["proof_status"],
        "non_vacuous_covers_hit": validated_env["non_vacuous_covers_hit"],
        "envelope_sha256": envelope_sha256,
        "source_kind": "morphe_lumped",
        "source_ref": f"logos://receipt/{source_receipt_id}",
        "bound_parameters": sorted(bound_fields),
        "applied_clamps": [str(c["expr"]) for c in (bounds.get("parameter_clamps") or [])],
        "legal_power_states": list(bounds.get("legal_power_states") or []),
    }
    return bound_doc, binding_meta


def run_sweep_under_logos_envelope(
    model: Mapping[str, Any],
    envelope: Mapping[str, Any],
    *,
    source_kind: str | None = None,
    threads: int | None = None,
    flock_path: Path | str | None = None,
    fallback_dir: Path | None = None,
    force_lane: str | None = None,
) -> dict[str, Any]:
    """Validate ``logos.envelope-v1``, bind the proven polytope into ``model``, and run a deterministic Chora sweep.

    Supports both ``chora.model-v1`` (queue / dynamical / multi-physics ODE models via C++17 ``kernel_v1``)
    and ``chora.physics-v1`` / ``aristoteles.chora.physics_template-v1`` (Domain IV RC thermal + PDN droop
    sweeps via ``physics_sweep``).
    """
    model_schema = str(model.get("schema", ""))
    if model_schema in PHYSICS_SCHEMAS:
        bound_physics, binding_meta = apply_logos_envelope_to_physics(model, envelope)
        witness = physics_sweep.sweep_physics(bound_physics, out=None)
        return {
            "schema": ENVELOPE_SWEEP_RESPONSE_SCHEMA,
            "ok": True,
            "approved": bool(witness["approved"]),
            "status": str(witness["status"]),
            "model_schema": model_schema,
            "lane": "fast",
            "flock_wait_ms": 0.0,
            "envelope_binding": binding_meta,
            "witness": witness,
            "receipt": None,
        }

    bound_model, binding_meta = bind_logos_envelope(model, envelope, source_kind=source_kind)
    receipt = kernel_v1.run_sweep(
        bound_model,
        threads=threads,
        flock_path=flock_path,
        fallback_dir=fallback_dir,
        force_lane=force_lane,
    )
    return {
        "schema": ENVELOPE_SWEEP_RESPONSE_SCHEMA,
        "ok": True,
        "approved": receipt["status"] == "verified_envelope",
        "status": str(receipt["status"]),
        "model_schema": "chora.model-v1",
        "lane": str(receipt.get("lane", "fast")),
        "flock_wait_ms": float(receipt.get("flock_wait_ms", 0.0)),
        "bound_model_sha256": str(receipt["model_sha256"]),
        "envelope_binding": binding_meta,
        "receipt": receipt,
        "witness": receipt.get("min_violating_witness"),
    }


def fast_boundary_hunt_service(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    *,
    max_wall_ms: float = LOGOS_FAST_LANE_WALL_MS,
    threads: int | None = None,
) -> str:
    """Workspace-backed ``< 2 KiB`` service wrapper for ``fast_boundary_hunt_for_logos``."""
    doc = ws.document(model_uri)
    result = fast_boundary_hunt_for_logos(doc, max_wall_ms=max_wall_ms, threads=threads, ws=ws)
    text = dumps(result)
    if len(text.encode("utf-8")) < LIMIT:
        return text
    return ws.fit(result, ("arena_estimate_bytes", "wall_budget_ms", "witness_uri", "witness"))


def envelope_sweep_service(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    envelope_uri: str | dict[str, Any],
    *,
    source_kind: str | None = None,
    threads: int | None = None,
    flock_path: Path | str | None = None,
) -> str:
    """Workspace-backed ``< 2 KiB`` service wrapper for ``run_sweep_under_logos_envelope``."""
    model_doc = ws.document(model_uri)
    envelope_doc = ws.document(envelope_uri)
    result = run_sweep_under_logos_envelope(
        model_doc,
        envelope_doc,
        source_kind=source_kind,
        threads=threads,
        flock_path=flock_path,
        fallback_dir=ws.root / ".chora",
    )
    full_uri = ws.artifact(dumps(result).encode("utf-8"), "json")
    compact: dict[str, Any] = {
        "schema": result["schema"],
        "ok": True,
        "approved": result["approved"],
        "status": result["status"],
        "model_schema": result["model_schema"],
        "lane": result["lane"],
        "flock_wait_ms": result["flock_wait_ms"],
        "source_receipt_id": result["envelope_binding"]["source_receipt_id"],
        "envelope_sha256": result["envelope_binding"]["envelope_sha256"],
        "proof_status": result["envelope_binding"]["proof_status"],
        "non_vacuous_covers_hit": result["envelope_binding"]["non_vacuous_covers_hit"],
        "source_kind": result["envelope_binding"]["source_kind"],
        "bound_parameters": result["envelope_binding"]["bound_parameters"],
        "spill_uri": full_uri,
    }
    if result.get("receipt") is not None:
        rec = result["receipt"]
        compact["model_sha256"] = rec["model_sha256"]
        compact["input_provenance_merkle_root"] = rec["input_provenance_merkle_root"]
        compact["output_sha256"] = rec["output_sha256"]
        compact["trajectories_executed"] = rec["trajectories_executed"]
        compact["violations_count"] = rec["violations_count"]
    if result.get("witness") is not None:
        compact["witness_uri"] = ws.artifact(dumps(result["witness"]).encode("utf-8"), "json")
        if result["model_schema"] in PHYSICS_SCHEMAS:
            w = result["witness"]
            compact["pass_signoff"] = w.get("pass_signoff")
            compact["worst_droop_mv"] = w.get("worst_droop_mv")
            compact["peak_junction_c"] = w.get("peak_junction_c")
            compact["witness_sha256"] = w.get("witness_sha256")
    return ws.fit(
        compact,
        ("bound_parameters", "witness_uri", "worst_droop_mv", "peak_junction_c", "input_provenance_merkle_root"),
    )
