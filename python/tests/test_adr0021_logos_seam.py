"""ADR-0021 (`LOGOS-230`) Bidirectional ``Logos`` <-> ``Chora`` Seam Verification Suite.

Verifies:
1. Pre-proof fast ``boundary_hunt`` falsification (``fast_boundary_hunt_for_logos``):
   - `< 100 ms` Fast Lane execution (`<= 64 MiB`, zero `heavy_solver.flock` acquisition) on a
     broken bounded `chora.model-v1`, returning `< 2 KiB` response with `falsified=True`,
     `skip_heavy_solver=True`, `logos.witness-v1`-compatible counterexample, and `chora.receipt-v1`.
   - Clean non-falsified pass on a safe bounded model (`falsified=False`, `approved=True`, `< 100 ms`).
   - Fast Lane budget enforcement (`> 256` trajectories rejected fail-closed).
2. ``logos.envelope-v1`` polytope consumer (``apply_logos_envelope_to_model`` &
   ``run_sweep_under_logos_envelope``):
   - Application of proven `max_sustained_toggle_alpha`, `max_burst_toggle_alpha`,
     `max_burst_window_cycles`, `legal_power_states`, and proven `parameter_clamps[]` into
     multi-physics (`chora.model-v1` thermal/PDN & `chora.physics-v1`) and queue (`chora.model-v1`
     DES) sweeps with `source_kind` in `{"morphe_lumped", "noesis_cited"}` bound to
     `source_receipt_id` and zero `caller_assumed`.
   - Fail-closed `EnvelopeRejectionError` on `VACUOUS_SPEC_ERROR`, `REFUTED`,
     `non_vacuous_covers_hit == 0`, unproven parameter clamps (`proven == False`), infeasible
     polytope intersections, and `caller_assumed` provenance attempts.
3. End-to-end MCP tools (`chora_logos_boundary_hunt`, `chora_sweep_with_logos_envelope`) and
   HTTP routes (`/v2/logos/boundary-hunt`, `/v2/logos/envelope-sweep`) with `< 2 KiB` responses
   and ADR-0014 W3C `_meta.traceparent` zero-content span propagation.
4. `src/core/` remains pure and zero-sibling (`check_pure_core_firewall() == []`).
"""

from __future__ import annotations

import fcntl
import json
import os
import socket
import threading
import time
from pathlib import Path
from typing import Any, Self

import anyio
import httpx2
import pytest
import uvicorn
from mcp.client.session import ClientSession
from mcp.client.streamable_http import streamable_http_client
from mcp.types import TextContent

from chora import kernel_v1, schema
from chora.bridges import logos_seam
from chora.canonical import dumps
from chora.errors import ChoraError, EnvelopeRejectionError
from chora.mcp.server import make_http_app
from chora.mcp.tracing import FORBIDDEN_CONTENT_ATTRIBUTES, InMemorySpanExporter
from chora.workspace import LIMIT

REPO_ROOT = Path(__file__).resolve().parents[2]
PARENT_TRACE_ID = "4bf92f3577b34da6a3ce929d0e0e4736"
PARENT_SPAN_ID = "00f067aa0ba902b7"
PARENT_TRACEPARENT = f"00-{PARENT_TRACE_ID}-{PARENT_SPAN_ID}-01"


def _free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


class _LiveHttpServer:
    def __init__(self, app: Any) -> None:
        self.port = _free_port()
        self.base_url = f"http://127.0.0.1:{self.port}"
        self.mcp_url = f"{self.base_url}/mcp"
        self._config = uvicorn.Config(app, host="127.0.0.1", port=self.port, log_level="error", lifespan="on")
        self._server = uvicorn.Server(self._config)
        self._thread = threading.Thread(target=self._server.run, daemon=True)

    def __enter__(self) -> Self:
        self._thread.start()
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            if self._server.started:
                return self
            time.sleep(0.02)
        raise AssertionError("in-process server did not start")

    def __exit__(self, *_: object) -> None:
        self._server.should_exit = True
        self._thread.join(timeout=10.0)


def _broken_bounded_model(*, trajectories: int = 32) -> dict[str, Any]:
    """Bounded discrete-step model lowered from Logos whose invariant breaks in the upper corner."""
    return {
        "schema": "chora.model-v1",
        "model_id": "logos_lowered_credit_drain_broken",
        "mode": "discrete_step",
        "sampler": "monte_carlo",  # fast_boundary_hunt_for_logos must force boundary_hunt
        "numeric_domain": "f64",
        "determinism": {
            "master_seed": 20261226,
            "trajectories": trajectories,
            "steps": 16,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {
            "allow_caller_assumed": False,
            "halt_on_unbound": True,
        },
        "parameters": {
            "drain_rate": {
                "type": "f64",
                "value": 1.0,
                "range": [0.25, 2.0],
                "source_kind": "noesis_cited",
                "source_ref": "logos://spec/credit_drain_v1",
            },
            "refill_rate": {
                "type": "f64",
                "value": 0.5,
                "source_kind": "ast_extracted",
                "source_ref": "repo://Logos/models/credit.tla#L19",
            },
        },
        "state": {
            "credits": {"type": "f64", "init": 10.0},
        },
        "transitions": [
            {
                "id": "tick",
                "expr": "credits' = credits + refill_rate - drain_rate",
            }
        ],
        "invariants": [
            {
                "id": "inv_non_negative_credits",
                "expr": "credits >= 0.0",
                "margin_expr": "credits",
            }
        ],
        "outputs": ["receipt", "min_violating_witness"],
    }


def _safe_bounded_model(*, trajectories: int = 32) -> dict[str, Any]:
    """Bounded discrete-step model whose invariant holds across the entire parameter box."""
    model = _broken_bounded_model(trajectories=trajectories)
    model["model_id"] = "logos_lowered_credit_drain_safe"
    model["parameters"]["drain_rate"]["range"] = [0.1, 0.45]
    model["parameters"]["drain_rate"]["value"] = 0.25
    return model


def _canonical_hardware_envelope() -> dict[str, Any]:
    """ADR-0021 §3.3 canonical proven hardware & clamp logos.envelope-v1."""
    return {
        "schema": "logos.envelope-v1",
        "source_receipt_id": "rcpt_logos_01JG9HW001",
        "solver": "bitwuzla-0.11.1+sby",
        "proof_status": "PROVEN_UNBOUNDED",
        "non_vacuous_covers_hit": 14,
        "operating_bounds": {
            "max_sustained_toggle_alpha": 0.27,
            "max_burst_toggle_alpha": 0.42,
            "max_burst_window_cycles": 64,
            "legal_power_states": ["RETENTION", "NOMINAL_1V8", "TURBO_1V95"],
            "parameter_clamps": [
                {"expr": "lease_timeout_ms >= 3 * max_fsync_stall_ms", "proven": True},
            ],
        },
    }


def _multiphysics_thermal_model() -> dict[str, Any]:
    """Multi-physics thermal/power chora.model-v1 whose toggle_alpha range gets clamped by Logos."""
    return {
        "schema": "chora.model-v1",
        "model_id": "morphe_rc_thermal_envelope_sweep",
        "mode": "discrete_step",
        "sampler": "lhs",
        "numeric_domain": "f64",
        "determinism": {
            "master_seed": 77,
            "trajectories": 48,
            "steps": 25,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {
            "allow_caller_assumed": False,
            "halt_on_unbound": True,
        },
        "parameters": {
            "toggle_alpha": {
                "type": "f64",
                "value": 0.60,
                "range": [0.10, 0.90],
                "source_kind": "morphe_lumped",
                "source_ref": "morphe://rtl/wide_box",
            },
            "burst_duration_cycles": {
                "type": "u64",
                "value": 128,
                "range": [16.0, 256.0],
                "source_kind": "morphe_lumped",
            },
            "ambient_c": {
                "type": "f64",
                "value": 45.0,
                "source_kind": "morphe_lumped",
            },
            "power_gain_c": {
                "type": "f64",
                "value": 100.0,
                "source_kind": "morphe_lumped",
            },
            "max_fsync_stall_ms": {
                "type": "f64",
                "value": 10.0,
                "source_kind": "metron_attested",
            },
            "lease_timeout_ms": {
                "type": "f64",
                "value": 15.0,
                "range": [10.0, 60.0],
                "source_kind": "ast_extracted",
            },
        },
        "state": {
            "tj_c": {"type": "f64", "init": 45.0},
            "power_state": {"type": "u64", "init": 1},
        },
        "transitions": [
            {
                "id": "rc_heat_step",
                "expr": "tj_c' = tj_c + 0.15 * ((ambient_c + toggle_alpha * power_gain_c) - tj_c)",
            }
        ],
        "invariants": [
            {
                "id": "inv_thermal_signoff",
                "expr": "tj_c <= 95.0",
                "margin_expr": "95.0 - tj_c",
            }
        ],
        "outputs": ["receipt", "min_violating_witness", "quantiles"],
    }


def _queue_model_for_envelope() -> dict[str, Any]:
    """Bounded DES queue model whose arrival_rate & lease_timeout_ms are clamped by logos.envelope-v1."""
    return {
        "schema": "chora.model-v1",
        "model_id": "praxis_queue_under_logos_polytope",
        "mode": "des_calendar",
        "sampler": "lhs",
        "numeric_domain": "f64",
        "determinism": {
            "master_seed": 20261226,
            "trajectories": 64,
            "horizon_ns": 2_000_000_000,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {
            "allow_caller_assumed": False,
            "halt_on_unbound": True,
        },
        "parameters": {
            "arrival_rate": {
                "type": "f64",
                "value": 8.0,
                "range": [1.0, 12.0],
                "source_kind": "metron_attested",
            },
            "service_rate": {
                "type": "f64",
                "value": 10.0,
                "source_kind": "ast_extracted",
            },
            "max_fsync_stall_ms": {
                "type": "f64",
                "value": 12.0,
                "source_kind": "metron_attested",
            },
            "lease_timeout_ms": {
                "type": "f64",
                "value": 20.0,
                "range": [15.0, 80.0],
                "source_kind": "ast_extracted",
            },
            "max_queue": {
                "type": "u64",
                "value": 24,
                "source_kind": "noesis_cited",
            },
        },
        "state": {
            "q": {"type": "u64", "init": 0},
        },
        "transitions": [
            {
                "id": "arrival",
                "trigger": "poisson_rate(arrival_rate)",
                "priority": 1,
                "expr": "q' = q + 1",
            },
            {
                "id": "departure",
                "trigger": "poisson_rate(service_rate)",
                "priority": 2,
                "guard": "q > 0",
                "expr": "q' = q - 1",
            },
        ],
        "invariants": [
            {
                "id": "inv_queue_bound",
                "expr": "q <= max_queue",
                "margin_expr": "max_queue - q",
            }
        ],
        "outputs": ["receipt", "min_violating_witness"],
    }


def _sample_physics_v1_doc() -> dict[str, Any]:
    """Valid Domain IV chora.physics-v1 template for envelope binding integration."""
    return {
        "schema": "chora.physics-v1",
        "design_id": "morphe_soc_tile_01",
        "pdk_corner_set": ["TT_25C", "SS_125C"],
        "logos_envelope_ref": "sha256:0000000000000000000000000000000000000000000000000000000000000000",
        "clock_domain": {
            "name": "core_clk",
            "target_freq_mhz": 800.0,
            "max_burst_toggle_alpha": 0.85,
            "burst_duration_cycles": 256,
        },
        "pdn_network": {
            "vdd_nominal_v": 1.8,
            "package_inductance_nh": 0.45,
            "grid_sheet_resistance_mohm_sq": 12.0,
            "on_die_decap_pf": 8500.0,
            "max_allowable_droop_mv": 90.0,
        },
        "thermal_rc_model": {
            "ambient_temp_c": 40.0,
            "theta_jc_c_per_w": 0.8,
            "theta_ca_c_per_w": 6.5,
            "die_area_mm2": 16.0,
            "tile_power_density_map_mw_mm2": [180.0, 210.0, 195.0, 175.0],
            "max_junction_temp_c": 115.0,
        },
        "sweep_policy": {
            "iterations": 120,
            "seed": 42,
            "require_explicit_params": True,
        },
    }


# ---------------------------------------------------------------------------
# 1. Pre-Proof Fast boundary_hunt Falsification (< 100 ms, Fast Lane, < 2 KiB)
# ---------------------------------------------------------------------------
def test_fast_boundary_hunt_falsifies_broken_model_under_100ms(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    # Hold heavy_solver.flock externally to prove fast_boundary_hunt_for_logos NEVER blocks on it!
    flock_file = tmp_path / "held_heavy_solver.flock"
    monkeypatch.setenv("CHORA_HEAVY_FLOCK_PATH", str(flock_file))
    lock_fd = os.open(str(flock_file), os.O_CREAT | os.O_RDWR, 0o600)
    fcntl.flock(lock_fd, fcntl.LOCK_EX)
    try:
        res = logos_seam.fast_boundary_hunt_for_logos(_broken_bounded_model())
    finally:
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)

    assert res["ok"] is True
    assert res["mode"] == "boundary_hunt"
    assert res["lane"] == "fast"
    assert res["flock_acquired"] is False
    assert res["flock_wait_ms"] == 0.0
    assert res["falsified"] is True
    assert res["skip_heavy_solver"] is True
    assert res["logos_verdict"] == "REFUTED"
    assert res["elapsed_ms"] < 100.0
    assert len(dumps(res).encode("utf-8")) < LIMIT

    # Verify logos.witness-v1 counterexample structure
    witness = res["witness"]
    assert witness is not None
    assert witness["schema"] == "logos.witness-v1"
    assert witness["witness_kind"] == "state_trace"
    assert witness["source"] == "chora.boundary_hunt"
    assert witness["invariant_id"] == "inv_non_negative_credits"
    assert witness["margin"] < 0.0
    assert witness["input_assignment"]["drain_rate"] > 1.0
    assert len(witness["trace"]) >= 1
    assert len(witness["witness_sha256"]) == 64

    # Verify embedded chora.receipt-v1 is schema-valid
    receipt = res["receipt"]
    schema.check("chora.receipt-v1", receipt)
    assert receipt["status"] == "invariant_violated"
    assert receipt["lane"] == "fast"
    assert receipt["flock_wait_ms"] == 0.0
    assert receipt["violations_count"] >= 1


def test_fast_boundary_hunt_passes_cleanly_on_safe_model() -> None:
    res = logos_seam.fast_boundary_hunt_for_logos(_safe_bounded_model())
    assert res["ok"] is True
    assert res["approved"] is True
    assert res["mode"] == "boundary_hunt"
    assert res["lane"] == "fast"
    assert res["flock_acquired"] is False
    assert res["falsified"] is False
    assert res["skip_heavy_solver"] is False
    assert res["logos_verdict"] == "INCONCLUSIVE_FAST_PASS"
    assert res["witness"] is None
    assert res["elapsed_ms"] < 100.0
    assert len(dumps(res).encode("utf-8")) < LIMIT
    schema.check("chora.receipt-v1", res["receipt"])
    assert res["receipt"]["status"] == "verified_envelope"


def test_fast_boundary_hunt_rejects_heavy_lane_budget() -> None:
    oversized = _broken_bounded_model(trajectories=512)
    with pytest.raises(ChoraError) as exc_info:
        logos_seam.fast_boundary_hunt_for_logos(oversized)
    assert exc_info.value.code == "logos.fast_lane_budget"


# ---------------------------------------------------------------------------
# 2. logos.envelope-v1 Polytope Consumer (Multi-Physics & Queue Sweeps)
# ---------------------------------------------------------------------------
def test_logos_envelope_binds_into_multiphysics_model_and_sweeps() -> None:
    env = _canonical_hardware_envelope()
    schema.check("logos.envelope-v1", env)

    raw_model = _multiphysics_thermal_model()
    # Without envelope clamping, toggle_alpha goes up to 0.90 -> tj_c exceeds 95C (violated)
    unclamped_receipt = kernel_v1.run_sweep(raw_model, force_lane="fast")
    assert unclamped_receipt["status"] == "invariant_violated"

    # Apply proven logos.envelope-v1 polytope
    bound_model = logos_seam.apply_logos_envelope_to_model(raw_model, env)
    schema.check("chora.model-v1", bound_model)
    assert bound_model["provenance_policy"]["allow_caller_assumed"] is False

    params = bound_model["parameters"]
    assert params["max_sustained_toggle_alpha"]["value"] == pytest.approx(0.27)
    assert params["max_burst_toggle_alpha"]["value"] == pytest.approx(0.42)
    assert params["max_burst_window_cycles"]["value"] == 64
    assert params["legal_power_state_count"]["value"] == 3
    assert params["legal_power_state_max_idx"]["value"] == 2
    assert params["toggle_alpha"]["range"] == [0.10, 0.42]
    assert params["burst_duration_cycles"]["range"] == [16.0, 64.0]
    # Relational clamp "lease_timeout_ms >= 3 * max_fsync_stall_ms" (3 * 10.0 = 30.0) tightened range [10, 60] -> [30, 60]
    assert params["lease_timeout_ms"]["range"] == [30.0, 60.0]
    assert params["lease_timeout_ms"]["value"] >= 30.0

    # Verify strict provenance binding to source_receipt_id and zero caller_assumed
    for pname in (
        "max_sustained_toggle_alpha",
        "max_burst_toggle_alpha",
        "max_burst_window_cycles",
        "legal_power_state_count",
        "toggle_alpha",
        "lease_timeout_ms",
    ):
        assert params[pname]["source_kind"] == "morphe_lumped"
        assert params[pname]["source_ref"] == "logos://receipt/rcpt_logos_01JG9HW001"
        assert params[pname]["source_digest"].startswith("sha256:")
    assert all(p["source_kind"] != "caller_assumed" for p in params.values())

    # Deterministic Chora sweep within proven polytope now passes thermal signoff!
    sweep_a = logos_seam.run_sweep_under_logos_envelope(raw_model, env, force_lane="fast")
    sweep_b = logos_seam.run_sweep_under_logos_envelope(raw_model, env, force_lane="fast")
    assert sweep_a["approved"] is True
    assert sweep_a["status"] == "verified_envelope"
    assert sweep_a["receipt"]["output_sha256"] == sweep_b["receipt"]["output_sha256"]
    assert sweep_a["envelope_binding"]["legal_power_states"] == ["RETENTION", "NOMINAL_1V8", "TURBO_1V95"]


def test_logos_envelope_binds_into_domain_iv_physics_v1_sweep() -> None:
    env = _canonical_hardware_envelope()
    physics_doc = _sample_physics_v1_doc()

    bound_doc, meta = logos_seam.apply_logos_envelope_to_physics(physics_doc, env)
    assert bound_doc["logos_envelope_ref"] == f"sha256:{meta['envelope_sha256']}"
    assert bound_doc["clock_domain"]["max_burst_toggle_alpha"] == pytest.approx(0.42)
    assert bound_doc["clock_domain"]["burst_duration_cycles"] == 64

    res1 = logos_seam.run_sweep_under_logos_envelope(physics_doc, env)
    res2 = logos_seam.run_sweep_under_logos_envelope(physics_doc, env)
    assert res1["ok"] is True
    assert res1["model_schema"] == "chora.physics-v1"
    assert res1["witness"]["status"] == "ok"
    assert res1["witness"]["logos_envelope_ref"] == f"sha256:{meta['envelope_sha256']}"
    assert res1["witness"]["witness_sha256"] == res2["witness"]["witness_sha256"]


def test_logos_envelope_binds_into_queue_des_sweep() -> None:
    queue_env: dict[str, Any] = {
        "schema": "logos.envelope-v1",
        "source_receipt_id": "rcpt_logos_01JG9Q002",
        "solver": "z3-5.5.0",
        "proof_status": "VERIFIED_BOUNDED",
        "non_vacuous_covers_hit": 5,
        "operating_bounds": {
            "parameter_clamps": [
                {"expr": "arrival_rate <= 0.4 * service_rate", "proven": True},
                {"expr": "lease_timeout_ms >= 3 * max_fsync_stall_ms", "proven": True},
            ]
        },
    }
    raw_q = _queue_model_for_envelope()
    bound_q = logos_seam.apply_logos_envelope_to_model(raw_q, queue_env)
    assert bound_q["parameters"]["arrival_rate"]["range"] == [1.0, 4.0]
    assert bound_q["parameters"]["arrival_rate"]["source_kind"] == "noesis_cited"
    assert bound_q["parameters"]["arrival_rate"]["source_ref"] == "logos://receipt/rcpt_logos_01JG9Q002"
    assert bound_q["parameters"]["lease_timeout_ms"]["range"] == [36.0, 80.0]

    out = logos_seam.run_sweep_under_logos_envelope(raw_q, queue_env, force_lane="fast")
    assert out["ok"] is True
    assert out["approved"] is True
    assert out["status"] == "verified_envelope"
    assert out["envelope_binding"]["source_kind"] == "noesis_cited"
    schema.check("chora.receipt-v1", out["receipt"])


# ---------------------------------------------------------------------------
# 3. Fail-Closed Envelope Rejection Gates (Vacuous, Refuted, Unproven Clamps)
# ---------------------------------------------------------------------------
def test_logos_envelope_fail_closed_rejections() -> None:
    model = _multiphysics_thermal_model()

    # 3a. VACUOUS_SPEC_ERROR -> EnvelopeRejectionError
    vacuous_status = _canonical_hardware_envelope()
    vacuous_status["proof_status"] = "VACUOUS_SPEC_ERROR"
    with pytest.raises(EnvelopeRejectionError, match="VACUOUS_SPEC_ERROR"):
        logos_seam.apply_logos_envelope_to_model(model, vacuous_status)

    # 3b. REFUTED -> EnvelopeRejectionError
    refuted = _canonical_hardware_envelope()
    refuted["proof_status"] = "REFUTED"
    with pytest.raises(EnvelopeRejectionError, match="REFUTED"):
        logos_seam.run_sweep_under_logos_envelope(model, refuted)

    # 3c. non_vacuous_covers_hit == 0 -> EnvelopeRejectionError
    zero_covers = _canonical_hardware_envelope()
    zero_covers["non_vacuous_covers_hit"] = 0
    with pytest.raises(EnvelopeRejectionError, match="non_vacuous_covers_hit"):
        logos_seam.apply_logos_envelope_to_model(model, zero_covers)

    # 3d. Unproven parameter clamp (proven == False) -> EnvelopeRejectionError
    unproven_clamp = _canonical_hardware_envelope()
    unproven_clamp["operating_bounds"]["parameter_clamps"].append(
        {"expr": "toggle_alpha <= 0.15", "proven": False}
    )
    with pytest.raises(EnvelopeRejectionError, match="unverified parameter clamp"):
        logos_seam.run_sweep_under_logos_envelope(model, unproven_clamp)

    # 3e. Attempting caller_assumed provenance -> EnvelopeRejectionError
    with pytest.raises(EnvelopeRejectionError, match="caller_assumed"):
        logos_seam.apply_logos_envelope_to_model(model, _canonical_hardware_envelope(), source_kind="caller_assumed")

    # 3f. Empty polytope intersection -> EnvelopeRejectionError
    contradictory = _canonical_hardware_envelope()
    contradictory["operating_bounds"]["parameter_clamps"] = [
        {"expr": "lease_timeout_ms >= 999.0", "proven": True}
    ]
    with pytest.raises(EnvelopeRejectionError, match="infeasible polytope"):
        logos_seam.apply_logos_envelope_to_model(model, contradictory)


# ---------------------------------------------------------------------------
# 4. Live HTTP /v2/logos/* Routes, MCP Tools, < 2 KiB Spill & ADR-0014 Trace
# ---------------------------------------------------------------------------
def test_logos_seam_http_routes_and_mcp_tools_end_to_end(tmp_path: Path) -> None:
    ws_root = tmp_path / "ws"
    ws_root.mkdir()
    exporter = InMemorySpanExporter()
    app = make_http_app(ws_root, exporter=exporter, custody_class="owner_private")

    with _LiveHttpServer(app) as srv:
        # HTTP POST /v2/logos/boundary-hunt on broken model
        bh_resp = httpx2.post(
            f"{srv.base_url}/v2/logos/boundary-hunt",
            json={**_broken_bounded_model(), "_meta": {"traceparent": PARENT_TRACEPARENT}},
            timeout=10.0,
        )
        assert bh_resp.status_code == 200
        assert len(bh_resp.content) < LIMIT
        bh_body = bh_resp.json()
        assert bh_body["falsified"] is True
        assert bh_body["skip_heavy_solver"] is True
        assert bh_body["lane"] == "fast"
        assert bh_body["elapsed_ms"] < 100.0
        assert bh_body["witness"]["schema"] == "logos.witness-v1"
        assert bh_body["receipt"]["schema"] == "chora.receipt-v1"
        assert bh_resp.headers["traceparent"].startswith(f"00-{PARENT_TRACE_ID}-")

        # HTTP POST /v2/logos/envelope-sweep on valid proven envelope + multi-physics model
        env_resp = httpx2.post(
            f"{srv.base_url}/v2/logos/envelope-sweep",
            json={
                "model": _multiphysics_thermal_model(),
                "envelope": _canonical_hardware_envelope(),
                "_meta": {"traceparent": PARENT_TRACEPARENT},
            },
            timeout=10.0,
        )
        assert env_resp.status_code == 200
        assert len(env_resp.content) < LIMIT
        env_body = env_resp.json()
        assert env_body["ok"] is True
        assert env_body["approved"] is True
        assert env_body["status"] == "verified_envelope"
        assert env_body["source_receipt_id"] == "rcpt_logos_01JG9HW001"
        assert env_body["spill_uri"].startswith("artifact://")

        # HTTP POST /v2/logos/envelope-sweep fails closed (HTTP 422) on vacuous envelope
        bad_env = _canonical_hardware_envelope()
        bad_env["non_vacuous_covers_hit"] = 0
        rej_resp = httpx2.post(
            f"{srv.base_url}/v2/logos/envelope-sweep",
            json={
                "model": _multiphysics_thermal_model(),
                "envelope": bad_env,
                "_meta": {"traceparent": PARENT_TRACEPARENT},
            },
            timeout=10.0,
        )
        assert rej_resp.status_code == 422
        rej_body = rej_resp.json()
        assert rej_body["ok"] is False
        assert rej_body["approved"] is False
        assert rej_body["error"] == "logos.envelope_rejected"

        # Verify ADR-0014 zero-content trace propagation across all HTTP spans
        assert len(exporter.spans) >= 3
        for sp in exporter.spans:
            assert sp.trace_id == PARENT_TRACE_ID
            assert sp.parent_span_id == PARENT_SPAN_ID
            assert not (set(sp.attributes.keys()) & FORBIDDEN_CONTENT_ATTRIBUTES)

        # Verify live MCP tools (`chora_logos_boundary_hunt` & `chora_sweep_with_logos_envelope`)
        async def _mcp_check() -> None:
            async with streamable_http_client(srv.mcp_url) as streams, ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                tool_names = [t.name for t in (await session.list_tools()).tools]
                assert "chora_logos_boundary_hunt" in tool_names
                assert "chora_sweep_with_logos_envelope" in tool_names

                bh_res = await session.call_tool("chora_logos_boundary_hunt", {"model_uri": _broken_bounded_model()})
                bh_txt = "".join(c.text for c in bh_res.content if isinstance(c, TextContent))
                assert len(bh_txt.encode("utf-8")) < LIMIT
                bh_parsed = json.loads(bh_txt)
                assert bh_parsed["falsified"] is True
                assert bh_parsed["elapsed_ms"] < 100.0

                sw_res = await session.call_tool(
                    "chora_sweep_with_logos_envelope",
                    {
                        "model_uri": _queue_model_for_envelope(),
                        "envelope_uri": {
                            "schema": "logos.envelope-v1",
                            "source_receipt_id": "rcpt_logos_mcp_003",
                            "solver": "z3-5.5.0",
                            "proof_status": "PROVEN_UNBOUNDED",
                            "non_vacuous_covers_hit": 3,
                            "operating_bounds": {
                                "parameter_clamps": [
                                    {"expr": "arrival_rate <= 0.4 * service_rate", "proven": True},
                                ]
                            },
                        },
                    },
                )
                sw_txt = "".join(c.text for c in sw_res.content if isinstance(c, TextContent))
                assert len(sw_txt.encode("utf-8")) < LIMIT
                sw_parsed = json.loads(sw_txt)
                assert sw_parsed["ok"] is True
                assert sw_parsed["approved"] is True
                assert sw_parsed["source_kind"] == "noesis_cited"

                # MCP tool also fails closed with isError=True on unproven clamp
                bad_clamp_env = _canonical_hardware_envelope()
                bad_clamp_env["operating_bounds"]["parameter_clamps"][0]["proven"] = False
                err_res = await session.call_tool(
                    "chora_sweep_with_logos_envelope",
                    {"model_uri": _multiphysics_thermal_model(), "envelope_uri": bad_clamp_env},
                )
                assert err_res.is_error is True
                err_txt = "".join(c.text for c in err_res.content if isinstance(c, TextContent))
                err_parsed = json.loads(err_txt)
                assert err_parsed["error"] == "logos.envelope_rejected"

        anyio.run(_mcp_check)


def test_pure_core_firewall_remains_clean() -> None:
    assert kernel_v1.check_pure_core_firewall(REPO_ROOT) == []
