"""Tests for ADR-0018 (MORPHE-110, 111, SAB-HW-05) & ADR-0019 (MODULO-203, 206).

Covers:
1. Canonical chora-physics.template.json and chora-life.template.json example parity.
2. SAB-HW-05 strict needs-parameters enforcement (theta_ca_c_per_w: null and every physical constant).
3. Fail-closed ZeroSourceViolation on raw RTL/Verilog/SystemVerilog/VHDL/SPICE snippets and file paths.
4. Multi-physics L-R-C PDN droop violation, coupled thermal runaway detection, derated_sta_guardband_ns,
   PVT corner_summary, pass_signoff, and deterministic witness_sha256.
5. Fail-closed PiiViolation (ZeroSourceViolation subclass) on journal_text, email, name, account_number,
   notes, ssn, and embedded PII/free-text patterns in chora-life sweeps.
6. Strict needs-parameters enforcement for missing/null duration, interruption, burn, or reserve constants.
7. Deterministic p50/p80/p95 milestone hours & ISO completion dates, chora_p80_completion_prob,
   financial runway months, buffer_survival_prob, and witness_sha256.
8. Python API (chora.sweep), service.py, and live Streamable HTTP chora-mcp calls with ADR-0014 tracing.
"""

from __future__ import annotations

import copy
import json
import socket
import threading
import time
from collections.abc import Sequence
from pathlib import Path
from typing import Any, Self, cast

import anyio
import pytest
import uvicorn
from mcp.client.session import ClientSession
from mcp.client.streamable_http import streamable_http_client
from mcp.types import TextContent
from mcp_types import RequestParamsMeta

from chora import schema, service, sweep
from chora.canonical import digest, dumps, loads
from chora.errors import ChoraError, PiiViolation, ZeroSourceViolation
from chora.mcp.server import make_http_app
from chora.mcp.tracing import FORBIDDEN_CONTENT_ATTRIBUTES, InMemorySpanExporter
from chora.workspace import ARTIFACTS, LIMIT, Workspace

EXAMPLES = Path(__file__).parents[2] / "examples"
PHYSICS_TEMPLATE_FILE = EXAMPLES / "physics/chora-physics.template.json"
LIFE_TEMPLATE_FILE = EXAMPLES / "life/chora-life.template.json"

PARENT_TRACE_ID = "8b2e4d0a1f5c39b20d7f6a4b3c2e9d8f"
PARENT_SPAN_ID = "23bc45de67fa8901"
PARENT_TRACEPARENT = f"00-{PARENT_TRACE_ID}-{PARENT_SPAN_ID}-01"


def _meta(data: dict[str, Any]) -> RequestParamsMeta:
    return cast(RequestParamsMeta, data)


def _text_of(content: Sequence[Any]) -> str:
    return "".join(block.text for block in content if isinstance(block, TextContent))


def _free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


class _LiveHttpServer:
    def __init__(self, app: Any) -> None:
        self.port = _free_port()
        self.url = f"http://127.0.0.1:{self.port}/mcp"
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
        raise AssertionError("in-process MCP server did not start")

    def __exit__(self, *_: object) -> None:
        self._server.should_exit = True
        self._thread.join(timeout=10.0)


def _nominal_physics_spec() -> dict[str, Any]:
    """ADR-0018 Section 7 canonical SKY130 AES-GCM tile fixture."""
    return {
        "schema": "aristoteles.chora.physics_template-v1",
        "design_id": "morphe-aes-gcm-tile-sky130",
        "pdk_corner_set": ["tt_025C_1v80", "ss_100C_1v60", "ff_n40C_1v95"],
        "logos_envelope_ref": "sha256:6f12d49a803b1e5502c9411b8e21a4c7a0b1c2d3e4f5061728394a5b6c7d8e9f",
        "clock_domain": {
            "name": "clk_core",
            "target_freq_mhz": 250.0,
            "max_burst_toggle_alpha": 0.42,
            "burst_duration_cycles": 64,
        },
        "pdn_network": {
            "vdd_nominal_v": 1.80,
            "package_inductance_nh": 1.2,
            "grid_sheet_resistance_mohm_sq": 48.5,
            "on_die_decap_pf": 420.0,
            "max_allowable_droop_mv": 110.0,
        },
        "thermal_rc_model": {
            "ambient_temp_c": 85.0,
            "theta_jc_c_per_w": 4.2,
            "theta_ca_c_per_w": 28.0,
            "die_area_mm2": 2.4,
            "tile_power_density_map_mw_mm2": [42.0, 118.5, 65.2, 39.8],
            "max_junction_temp_c": 125.0,
        },
        "sweep_policy": {
            "iterations": 3000,
            "seed": 20261225,
            "require_explicit_params": True,
        },
    }


def _nominal_life_spec() -> dict[str, Any]:
    """ADR-0019 zero-PII anonymized milestone + personal_vault runway fixture."""
    return {
        "schema": "aristoteles.chora.life_template-v1",
        "cycle_id": "2026-W52",
        "custody_tier": "personal_vault",
        "start_date": "2026-12-28",
        "milestone_plan": {
            "allocated_hours_per_week": 28.0,
            "deadline_hours": 34.0,
            "interruption_arrival_rate_per_hour": 0.12,
            "interruption_duration_hours_mean": 0.40,
            "tasks": [
                {
                    "task_id": "WAVE1-CHORA-LOGOS",
                    "optimistic_hours": 10.0,
                    "likely_hours": 13.0,
                    "pessimistic_hours": 18.0,
                },
                {
                    "task_id": "BASANOS-WAVE-A",
                    "optimistic_hours": 8.0,
                    "likely_hours": 11.0,
                    "pessimistic_hours": 15.0,
                },
            ],
        },
        "financial_runway": {
            "liquid_reserve_units": 120_000.0,
            "monthly_burn_mean": 5_000.0,
            "monthly_burn_std": 500.0,
            "monthly_inflow_mean": 2_000.0,
            "monthly_inflow_std": 350.0,
            "min_buffer_units": 15_000.0,
            "target_runway_months": 18,
            "shock_probability_per_month": 0.04,
            "shock_magnitude_mean": 3_000.0,
        },
        "sweep_policy": {
            "iterations": 3000,
            "seed": 20261225,
            "require_explicit_params": True,
        },
    }


# ---------------------------------------------------------------------------
# ADR-0018 (MORPHE-110, 111, SAB-HW-05): Multi-Physics RC Thermal & PDN Sweep
# ---------------------------------------------------------------------------


def test_adr0018_canonical_physics_template_matches_example(tmp_path: Path) -> None:
    tpl = sweep.physics_template()
    assert tpl["schema"] == "aristoteles.chora.physics_template-v1"
    assert tpl["template_status"] == "needs-parameters"
    assert "thermal_rc_model.theta_ca_c_per_w" in tpl["missing_parameters"]
    assert "pdn_network.on_die_decap_pf" in tpl["missing_parameters"]
    assert "clock_domain.target_freq_mhz" in tpl["missing_parameters"]
    assert loads(PHYSICS_TEMPLATE_FILE.read_text(encoding="utf-8")) == tpl

    written = sweep.write_physics_template(tmp_path)
    assert written.name == "chora-physics.template.json"
    assert loads(written.read_text(encoding="utf-8")) == tpl


def test_sab_hw_05_null_theta_ca_halts_with_needs_parameters(tmp_path: Path) -> None:
    """SAB-HW-05: theta_ca_c_per_w: null MUST halt with needs-parameters and emit template."""
    partial = _nominal_physics_spec()
    partial["thermal_rc_model"]["theta_ca_c_per_w"] = None

    out_dir = tmp_path / "sab_hw_05"
    witness = sweep.chora_physics_sweep(partial, out=out_dir)
    schema.check("chora.witness-v1", witness)

    assert witness["domain"] == "physics"
    assert witness["status"] == "needs-parameters"
    assert witness["approved"] is False
    assert witness["pass_signoff"] is False
    assert witness["missing_parameters"] == ["thermal_rc_model.theta_ca_c_per_w"]
    assert witness["worst_droop_mv"] is None
    assert witness["peak_junction_c"] is None
    assert witness["derated_sta_guardband_ns"] is None
    assert witness["corner_summary"] == {}
    assert len(witness["witness_sha256"]) == 64

    tpl_path = out_dir / "chora-physics.template.json"
    assert tpl_path.is_file()
    emitted = loads(tpl_path.read_text(encoding="utf-8"))
    assert emitted["template_status"] == "needs-parameters"
    assert emitted["missing_parameters"] == ["thermal_rc_model.theta_ca_c_per_w"]
    assert emitted["thermal_rc_model"]["theta_ca_c_per_w"] is None
    assert emitted["thermal_rc_model"]["theta_jc_c_per_w"] == 4.2
    assert emitted["pdn_network"]["on_die_decap_pf"] == 420.0

    # Re-submitting emitted template unmodified MUST remain needs-parameters.
    again = sweep.chora_physics_sweep(emitted, out=tmp_path / "sab_hw_05_again")
    assert again["status"] == "needs-parameters"
    assert again["missing_parameters"] == ["thermal_rc_model.theta_ca_c_per_w"]


@pytest.mark.parametrize(
    "missing_path",
    [
        ("clock_domain", "target_freq_mhz"),
        ("clock_domain", "max_burst_toggle_alpha"),
        ("clock_domain", "burst_duration_cycles"),
        ("pdn_network", "vdd_nominal_v"),
        ("pdn_network", "package_inductance_nh"),
        ("pdn_network", "grid_sheet_resistance_mohm_sq"),
        ("pdn_network", "on_die_decap_pf"),
        ("pdn_network", "max_allowable_droop_mv"),
        ("thermal_rc_model", "ambient_temp_c"),
        ("thermal_rc_model", "theta_jc_c_per_w"),
        ("thermal_rc_model", "theta_ca_c_per_w"),
        ("thermal_rc_model", "die_area_mm2"),
        ("thermal_rc_model", "tile_power_density_map_mw_mm2"),
        ("thermal_rc_model", "max_junction_temp_c"),
    ],
)
def test_adr0018_missing_any_physical_constant_refuses_to_guess(tmp_path: Path, missing_path: tuple[str, str]) -> None:
    partial = _nominal_physics_spec()
    section, key = missing_path
    del partial[section][key]
    expected_key = f"{section}.{key}"

    witness = sweep.chora_physics_sweep(partial, out=tmp_path / f"{section}_{key}", iterations=300)
    schema.check("chora.witness-v1", witness)
    assert witness["status"] == "needs-parameters"
    assert witness["approved"] is False
    assert witness["missing_parameters"] == [expected_key]


def test_adr0018_empty_or_null_tile_map_and_explicit_params_policy() -> None:
    empty_tiles = _nominal_physics_spec()
    empty_tiles["thermal_rc_model"]["tile_power_density_map_mw_mm2"] = []
    w_empty = sweep.chora_physics_sweep(empty_tiles, iterations=300)
    assert w_empty["status"] == "needs-parameters"
    assert w_empty["missing_parameters"] == ["thermal_rc_model.tile_power_density_map_mw_mm2"]

    null_tile = _nominal_physics_spec()
    null_tile["thermal_rc_model"]["tile_power_density_map_mw_mm2"] = [42.0, None, 65.2]
    w_null = sweep.chora_physics_sweep(null_tile, iterations=300)
    assert w_null["status"] == "needs-parameters"
    assert w_null["missing_parameters"] == ["thermal_rc_model.tile_power_density_map_mw_mm2[1]"]

    bypass = _nominal_physics_spec()
    bypass["sweep_policy"]["require_explicit_params"] = False
    with pytest.raises(ChoraError) as exc:
        sweep.chora_physics_sweep(bypass)
    assert exc.value.code == "physics.explicit_params"


@pytest.mark.parametrize(
    "poisoned_payload",
    [
        {**_nominal_physics_spec(), "rtl": "module aes_tile(input logic clk); always_ff @(posedge clk) q <= d; endmodule"},
        {**_nominal_physics_spec(), "verilog": "wire [31:0] key_reg; assign out = key_reg;"},
        {**_nominal_physics_spec(), "spice": ".subckt inv in out vdd gnd\nM1 out in vdd vdd pmos\n.ends"},
        {**_nominal_physics_spec(), "netlist": "sky130_fd_sc_hd__nand2_1 u0 (.A(a), .B(b), .Y(y));"},
        {**_nominal_physics_spec(), "design_id": "module secret_core(input clk); endmodule"},
        {**_nominal_physics_spec(), "design_id": "always_ff @(posedge clk) state <= next_state;"},
        {**_nominal_physics_spec(), "design_id": "assert property (@(posedge clk) req |-> ##2 ack);"},
        {**_nominal_physics_spec(), "design_id": ".tran 10p 100n"},
        {**_nominal_physics_spec(), "design_id": "rtl/aes_gcm_tile.sv"},
        {**_nominal_physics_spec(), "design_id": "/opt/pdk/sky130/cells/hd.lib"},
        {**_nominal_physics_spec(), "design_id": "./spice/pdn_mesh.sp"},
        {**_nominal_physics_spec(), "design_id": "file:///var/pdk/tile.spef"},
        {**_nominal_physics_spec(), "file_path": "/home/eda/design.v"},
        # Fails zero-source BEFORE needs-parameters even when theta_ca_c_per_w is null.
        {"schema": "aristoteles.chora.physics_template-v1", "thermal_rc_model": {"theta_ca_c_per_w": None}, "rtl_source": "module m; endmodule"},
    ],
)
def test_adr0018_zero_source_isolation_rejects_rtl_verilog_spice_and_paths(tmp_path: Path, poisoned_payload: dict[str, Any]) -> None:
    out_dir = tmp_path / "rejected_physics"
    with pytest.raises(ZeroSourceViolation) as exc:
        sweep.chora_physics_sweep(poisoned_payload, out=out_dir)
    assert exc.value.code == "zero_source.violation"
    assert not (out_dir / "chora-physics.template.json").exists()
    assert not (out_dir / "witness.json").exists()


def test_adr0018_nominal_signoff_pdn_droop_and_thermal_runaway_detection(tmp_path: Path) -> None:
    # 1. Nominal SKY130 fixture passes signoff deterministically.
    nominal = _nominal_physics_spec()
    w_ok = sweep.chora_physics_sweep(nominal, out=tmp_path / "ok", seed=20261225, iterations=3000)
    schema.check("chora.witness-v1", w_ok)
    assert w_ok["domain"] == "physics"
    assert w_ok["status"] == "ok"
    assert w_ok["pass_signoff"] is True
    assert w_ok["approved"] is True
    assert w_ok["droop_violation_detected"] is False
    assert w_ok["thermal_runaway_detected"] is False
    assert 0.0 < w_ok["worst_droop_mv"] <= 110.0
    assert 85.0 < w_ok["peak_junction_c"] <= 125.0
    assert w_ok["derated_sta_guardband_ns"] > 0.0
    assert set(w_ok["corner_summary"]) == {"tt_025C_1v80", "ss_100C_1v60", "ff_n40C_1v95"}
    assert sum(c["iterations"] for c in w_ok["corner_summary"].values()) == 3000

    # Canonical digest and bit-for-bit determinism.
    body_without_digest = {k: v for k, v in w_ok.items() if k != "witness_sha256"}
    assert w_ok["witness_sha256"] == digest(body_without_digest)
    w_ok_again = sweep.chora_physics_sweep(nominal, out=tmp_path / "ok2", seed=20261225, iterations=3000)
    assert w_ok_again == w_ok
    assert w_ok_again["witness_sha256"] == w_ok["witness_sha256"]

    # 2. PDN droop failure (high package inductance + depleted on-die decap + high grid resistance).
    bad_pdn = copy.deepcopy(nominal)
    bad_pdn["pdn_network"]["package_inductance_nh"] = 14.0
    bad_pdn["pdn_network"]["on_die_decap_pf"] = 45.0
    bad_pdn["pdn_network"]["grid_sheet_resistance_mohm_sq"] = 220.0
    w_droop = sweep.chora_physics_sweep(bad_pdn, seed=20261225, iterations=1500)
    schema.check("chora.witness-v1", w_droop)
    assert w_droop["status"] == "ok"
    assert w_droop["pass_signoff"] is False
    assert w_droop["approved"] is False
    assert w_droop["droop_violation_detected"] is True
    assert w_droop["worst_droop_mv"] > bad_pdn["pdn_network"]["max_allowable_droop_mv"]
    # Higher droop forces larger derated STA guardband (MORPHE-111).
    assert w_droop["derated_sta_guardband_ns"] > w_ok["derated_sta_guardband_ns"]

    # 3. Thermal runaway detection (severe power density + high theta_ca heatsink bottleneck).
    runaway = copy.deepcopy(nominal)
    runaway["thermal_rc_model"]["theta_ca_c_per_w"] = 85.0
    runaway["thermal_rc_model"]["tile_power_density_map_mw_mm2"] = [280.0, 620.0, 410.0, 260.0]
    w_hot = sweep.chora_physics_sweep(runaway, seed=20261225, iterations=1500)
    schema.check("chora.witness-v1", w_hot)
    assert w_hot["status"] == "ok"
    assert w_hot["pass_signoff"] is False
    assert w_hot["approved"] is False
    assert w_hot["thermal_runaway_detected"] is True
    assert w_hot["peak_junction_c"] > runaway["thermal_rc_model"]["max_junction_temp_c"]


# ---------------------------------------------------------------------------
# ADR-0019 (MODULO-203, 206): Zero-PII Stochastic Milestone & Runway Sweep
# ---------------------------------------------------------------------------


def test_adr0019_canonical_life_template_matches_example(tmp_path: Path) -> None:
    tpl = sweep.life_template()
    assert tpl["schema"] == "aristoteles.chora.life_template-v1"
    assert tpl["template_status"] == "needs-parameters"
    assert "milestone_plan.tasks" in tpl["missing_parameters"]
    assert "milestone_plan.interruption_arrival_rate_per_hour" in tpl["missing_parameters"]
    assert "financial_runway.liquid_reserve_units" in tpl["missing_parameters"]
    assert "financial_runway.monthly_burn_mean" in tpl["missing_parameters"]
    assert loads(LIFE_TEMPLATE_FILE.read_text(encoding="utf-8")) == tpl

    written = sweep.write_life_template(tmp_path)
    assert written.name == "chora-life.template.json"
    assert loads(written.read_text(encoding="utf-8")) == tpl


@pytest.mark.parametrize(
    "poisoned_payload",
    [
        {**_nominal_life_spec(), "journal_text": "Feeling tired after Q4 review"},
        {**_nominal_life_spec(), "email": "owner@example.com"},
        {**_nominal_life_spec(), "name": "Alice Example"},
        {**_nominal_life_spec(), "account_number": "12345678901234"},
        {**_nominal_life_spec(), "notes": "Call CPA tomorrow"},
        {**_nominal_life_spec(), "ssn": "123-45-6789"},
        # Nested forbidden keys inside task or financial_runway
        {
            **_nominal_life_spec(),
            "milestone_plan": {
                **_nominal_life_spec()["milestone_plan"],
                "tasks": [
                    {
                        "task_id": "EPIC-01",
                        "name": "Secret Personal Project",
                        "optimistic_hours": 4.0,
                        "likely_hours": 6.0,
                        "pessimistic_hours": 8.0,
                    }
                ],
            },
        },
        # PII value smuggled into allowed identifier field
        {**_nominal_life_spec(), "cycle_id": "owner@example.com"},
        {**_nominal_life_spec(), "cycle_id": "123-45-6789"},
        {**_nominal_life_spec(), "cycle_id": "4111-1111-1111-1111"},
        {**_nominal_life_spec(), "cycle_id": "Personal weekly reflection text"},
        # Poisoned partial payload fails zero-PII BEFORE needs-parameters
        {"schema": "aristoteles.chora.life_template-v1", "journal_text": "private entry"},
    ],
)
def test_adr0019_zero_pii_isolation_rejects_pii_fail_closed(tmp_path: Path, poisoned_payload: dict[str, Any]) -> None:
    out_dir = tmp_path / "rejected_life"
    with pytest.raises(PiiViolation) as exc:
        sweep.chora_life_sweep(poisoned_payload, out=out_dir)
    assert isinstance(exc.value, ZeroSourceViolation)
    assert exc.value.code == "zero_pii.violation"
    assert not (out_dir / "chora-life.template.json").exists()
    assert not (out_dir / "witness.json").exists()


@pytest.mark.parametrize(
    "mutator,expected_missing",
    [
        (lambda d: d["milestone_plan"].__setitem__("deadline_hours", None), "milestone_plan.deadline_hours"),
        (lambda d: d["milestone_plan"].__setitem__("interruption_arrival_rate_per_hour", None), "milestone_plan.interruption_arrival_rate_per_hour"),
        (lambda d: d["milestone_plan"]["tasks"][0].__setitem__("pessimistic_hours", None), "milestone_plan.tasks[0].pessimistic_hours"),
        (lambda d: d["milestone_plan"].__setitem__("tasks", []), "milestone_plan.tasks"),
        (lambda d: d["financial_runway"].__setitem__("liquid_reserve_units", None), "financial_runway.liquid_reserve_units"),
        (lambda d: d["financial_runway"].__setitem__("monthly_burn_mean", None), "financial_runway.monthly_burn_mean"),
        (lambda d: d["financial_runway"].__setitem__("min_buffer_units", None), "financial_runway.min_buffer_units"),
        (lambda d: d["financial_runway"].__setitem__("monthly_burn_vector", [5000.0, None]), "financial_runway.monthly_burn_vector[1]"),
    ],
)
def test_adr0019_needs_parameters_when_duration_burn_or_reserve_missing(
    tmp_path: Path,
    mutator: Any,
    expected_missing: str,
) -> None:
    partial = _nominal_life_spec()
    mutator(partial)
    out_dir = tmp_path / "missing_life"
    witness = sweep.chora_life_sweep(partial, out=out_dir, iterations=300)
    schema.check("chora.witness-v1", witness)
    assert witness["domain"] == "life"
    assert witness["status"] == "needs-parameters"
    assert witness["approved"] is False
    assert witness["missing_parameters"] == [expected_missing]
    assert witness["milestone_summary"] is None
    assert witness["runway_summary"] is None

    tpl_path = out_dir / "chora-life.template.json"
    assert tpl_path.is_file()
    emitted = loads(tpl_path.read_text(encoding="utf-8"))
    assert emitted["template_status"] == "needs-parameters"
    assert emitted["missing_parameters"] == [expected_missing]


def test_adr0019_milestone_and_runway_determinism_and_modes(tmp_path: Path) -> None:
    # 1. Combined mode (both milestone & runway) passes with deterministic p50/p80/p95 & digest.
    nominal = _nominal_life_spec()
    w1 = sweep.chora_life_sweep(nominal, out=tmp_path / "life1", seed=20261225, iterations=3000)
    w2 = sweep.chora_life_sweep(nominal, out=tmp_path / "life2", seed=20261225, iterations=3000)
    schema.check("chora.witness-v1", w1)
    assert w1 == w2
    assert w1["witness_sha256"] == w2["witness_sha256"]
    body_without_digest = {k: v for k, v in w1.items() if k != "witness_sha256"}
    assert w1["witness_sha256"] == digest(body_without_digest)

    assert w1["domain"] == "life"
    assert w1["status"] == "ok"
    assert w1["approved"] is True
    ms = w1["milestone_summary"]
    rs = w1["runway_summary"]
    assert ms is not None and rs is not None
    assert ms["p50_hours"] <= ms["p80_hours"] <= ms["p95_hours"]
    assert ms["p50_completion_date"] <= ms["p80_completion_date"] <= ms["p95_completion_date"]
    assert ms["p80_buffer_hours"] > 0.0
    assert ms["chora_p80_completion_prob"] >= 0.80
    assert w1["chora_p80_completion_prob"] == ms["chora_p80_completion_prob"]
    assert [t["task_id"] for t in ms["per_task"]] == ["WAVE1-CHORA-LOGOS", "BASANOS-WAVE-A"]

    assert rs["p10_runway_months"] <= rs["p50_runway_months"] <= rs["p80_runway_months"] <= rs["p95_runway_months"]
    assert rs["buffer_survival_prob"] >= 0.80
    assert rs["solvency_prob"] >= rs["buffer_survival_prob"]
    assert w1["buffer_survival_prob"] == rs["buffer_survival_prob"]

    # 2. Overcommitted deadline triggers milestone risk (approved = False).
    tight = copy.deepcopy(nominal)
    tight["milestone_plan"]["deadline_hours"] = 20.0
    w_tight = sweep.chora_life_sweep(tight, seed=20261225, iterations=1500)
    assert w_tight["approved"] is False
    assert w_tight["milestone_summary"]["pass_milestone"] is False
    assert w_tight["milestone_summary"]["p80_buffer_hours"] < 0.0
    assert w_tight["chora_p80_completion_prob"] < 0.50

    # 3. Low reserve / high burn triggers runway risk (approved = False) with scheduled burn vector.
    burn_risk = copy.deepcopy(nominal)
    burn_risk["mode"] = "runway"
    del burn_risk["milestone_plan"]
    burn_risk["financial_runway"]["liquid_reserve_units"] = 30_000.0
    burn_risk["financial_runway"]["monthly_burn_vector"] = [6_000.0] * 18
    burn_risk["financial_runway"]["monthly_inflow_vector"] = [1_000.0] * 18
    w_burn = sweep.chora_life_sweep(burn_risk, seed=20261225, iterations=1500)
    schema.check("chora.witness-v1", w_burn)
    assert w_burn["mode"] == "runway"
    assert w_burn["milestone_summary"] is None
    assert w_burn["approved"] is False
    assert w_burn["runway_summary"]["pass_runway"] is False
    assert w_burn["buffer_survival_prob"] < 0.20

    # 4. Milestone-only mode works without financial_runway.
    m_only = copy.deepcopy(nominal)
    m_only["mode"] = "milestone"
    del m_only["financial_runway"]
    w_m = sweep.chora_life_sweep(m_only, seed=20261225, iterations=1000)
    schema.check("chora.witness-v1", w_m)
    assert w_m["mode"] == "milestone"
    assert w_m["runway_summary"] is None
    assert w_m["approved"] is True


# ---------------------------------------------------------------------------
# Service & Live Streamable HTTP MCP Integration with ADR-0014 Tracing
# ---------------------------------------------------------------------------


def test_service_and_mcp_physics_and_life_sweeps_with_adr0014_tracing(tmp_path: Path) -> None:
    ws_dir = tmp_path / "ws"
    (ws_dir / "physics").mkdir(parents=True)
    (ws_dir / "life").mkdir(parents=True)

    (ws_dir / "physics" / "tile.json").write_text(dumps(_nominal_physics_spec()), encoding="utf-8")
    sab_hw_05 = _nominal_physics_spec()
    sab_hw_05["thermal_rc_model"]["theta_ca_c_per_w"] = None
    (ws_dir / "physics" / "sab_hw_05.json").write_text(dumps(sab_hw_05), encoding="utf-8")

    (ws_dir / "life" / "cycle.json").write_text(dumps(_nominal_life_spec()), encoding="utf-8")
    missing_life = _nominal_life_spec()
    missing_life["financial_runway"]["liquid_reserve_units"] = None
    (ws_dir / "life" / "missing_reserve.json").write_text(dumps(missing_life), encoding="utf-8")

    # Direct service.py verification
    ws = Workspace(ws_dir)
    svc_phys = json.loads(service.chora_physics_sweep(ws, "physics/tile.json", seed=20261225, iterations=600))
    assert svc_phys["ok"] is True and svc_phys["pass_signoff"] is True and svc_phys["approved"] is True
    assert svc_phys["derated_sta_guardband_ns"] > 0.0

    svc_life = json.loads(service.chora_life_sweep(ws, "life/cycle.json", seed=20261225, iterations=600))
    assert svc_life["ok"] is True and svc_life["approved"] is True
    assert svc_life["chora_p80_completion_prob"] >= 0.80
    assert svc_life["buffer_survival_prob"] >= 0.80

    # Live Streamable HTTP MCP server with ADR-0014 tracing
    exporter = InMemorySpanExporter()
    app = make_http_app(ws_dir, exporter=exporter, custody_class="tlp_restricted")

    async def script(url: str) -> None:
        async with streamable_http_client(url) as streams, ClientSession(streams[0], streams[1]) as session:
            await session.initialize()
            tool_names = [t.name for t in (await session.list_tools()).tools]
            assert "chora_physics_sweep" in tool_names
            assert "chora_life_sweep" in tool_names

            # 1. Physics SAB-HW-05 needs-parameters via MCP writes chora-physics.template.json
            res_sab = await session.call_tool(
                "chora_physics_sweep",
                {"physics_uri": "physics/sab_hw_05.json", "iterations": 600},
                meta=_meta({"traceparent": PARENT_TRACEPARENT, "tracestate": "domain_iv=sab_hw_05"}),
            )
            assert not res_sab.is_error
            text_sab = _text_of(res_sab.content)
            assert len(text_sab.encode()) < LIMIT
            data_sab = json.loads(text_sab)
            assert data_sab["status"] == "needs-parameters"
            assert data_sab["approved"] is False
            assert data_sab["pass_signoff"] is False
            assert data_sab["missing_parameters"] == ["thermal_rc_model.theta_ca_c_per_w"]
            assert data_sab["template"] == "chora-physics.template.json"
            assert loads((ws_dir / "chora-physics.template.json").read_text(encoding="utf-8"))["template_status"] == "needs-parameters"
            assert res_sab.meta is not None
            assert str(res_sab.meta.get("traceparent", "")).startswith(f"00-{PARENT_TRACE_ID}-")

            # 2. Physics nominal pass via MCP
            res_phys_ok = await session.call_tool(
                "chora_physics_sweep",
                {"physics_uri": "physics/tile.json", "seed": 20261225, "iterations": 900},
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert not res_phys_ok.is_error
            text_phys_ok = _text_of(res_phys_ok.content)
            assert len(text_phys_ok.encode()) < LIMIT
            data_phys_ok = json.loads(text_phys_ok)
            assert data_phys_ok["status"] == "ok"
            assert data_phys_ok["pass_signoff"] is True
            assert data_phys_ok["approved"] is True
            assert len(data_phys_ok["witness_sha256"]) == 64
            phys_witness_disk = loads((ws_dir / ARTIFACTS / data_phys_ok["witness"].removeprefix("artifact://")).read_text(encoding="utf-8"))
            schema.check("chora.witness-v1", phys_witness_disk)
            assert phys_witness_disk["witness_sha256"] == data_phys_ok["witness_sha256"]

            # 3. Physics ZeroSourceViolation via MCP (RTL canary string) -> isError=True, zero span leak
            res_phys_poison = await session.call_tool(
                "chora_physics_sweep",
                {
                    "physics_uri": {
                        **_nominal_physics_spec(),
                        "rtl": "module CANARY_NDA_RTL_999(input clk); endmodule",
                    }
                },
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert res_phys_poison.is_error
            data_phys_poison = json.loads(_text_of(res_phys_poison.content))
            assert data_phys_poison["ok"] is False
            assert data_phys_poison["approved"] is False
            assert data_phys_poison["error"] == "zero_source.violation"

            # 4. Life needs-parameters via MCP writes chora-life.template.json
            res_life_missing = await session.call_tool(
                "chora_life_sweep",
                {"life_uri": "life/missing_reserve.json", "iterations": 600},
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert not res_life_missing.is_error
            text_life_missing = _text_of(res_life_missing.content)
            assert len(text_life_missing.encode()) < LIMIT
            data_life_missing = json.loads(text_life_missing)
            assert data_life_missing["status"] == "needs-parameters"
            assert data_life_missing["approved"] is False
            assert data_life_missing["missing_parameters"] == ["financial_runway.liquid_reserve_units"]
            assert data_life_missing["template"] == "chora-life.template.json"
            assert loads((ws_dir / "chora-life.template.json").read_text(encoding="utf-8"))["template_status"] == "needs-parameters"

            # 5. Life nominal sweep via MCP
            res_life_ok = await session.call_tool(
                "chora_life_sweep",
                {"life_uri": "life/cycle.json", "seed": 20261225, "iterations": 900},
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert not res_life_ok.is_error
            text_life_ok = _text_of(res_life_ok.content)
            assert len(text_life_ok.encode()) < LIMIT
            data_life_ok = json.loads(text_life_ok)
            assert data_life_ok["status"] == "ok"
            assert data_life_ok["approved"] is True
            assert data_life_ok["chora_p80_completion_prob"] >= 0.80
            assert data_life_ok["buffer_survival_prob"] >= 0.80
            life_witness_disk = loads((ws_dir / ARTIFACTS / data_life_ok["witness"].removeprefix("artifact://")).read_text(encoding="utf-8"))
            schema.check("chora.witness-v1", life_witness_disk)
            assert life_witness_disk["witness_sha256"] == data_life_ok["witness_sha256"]

            # 6. Life Zero-PII violation via MCP (canary journal + email) -> isError=True, zero span leak
            res_life_pii = await session.call_tool(
                "chora_life_sweep",
                {
                    "life_uri": {
                        **_nominal_life_spec(),
                        "journal_text": "CANARY_PRIVATE_JOURNAL_4242",
                        "email": "canary_secret@example.com",
                    }
                },
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert res_life_pii.is_error
            data_life_pii = json.loads(_text_of(res_life_pii.content))
            assert data_life_pii["ok"] is False
            assert data_life_pii["approved"] is False
            assert data_life_pii["error"] == "zero_pii.violation"

    with _LiveHttpServer(app) as srv:
        anyio.run(script, srv.url)

    # Verify ADR-0014 zero-content tracing & custody invariants across all calls
    phys_spans = [s for s in exporter.spans if s.name == "tools/call chora/chora_physics_sweep"]
    life_spans = [s for s in exporter.spans if s.name == "tools/call chora/chora_life_sweep"]
    assert len(phys_spans) == 3
    assert len(life_spans) == 3
    assert [s.attributes["mcp.tool.outcome"] for s in phys_spans] == ["ok", "ok", "tool_error"]
    assert [s.attributes["mcp.tool.outcome"] for s in life_spans] == ["ok", "ok", "tool_error"]

    for span in (*phys_spans, *life_spans):
        assert span.trace_id == PARENT_TRACE_ID
        assert span.parent_span_id == PARENT_SPAN_ID
        assert span.custody_class == "tlp_restricted"
        assert span.is_local_only is True
        assert not (set(span.attributes) & FORBIDDEN_CONTENT_ATTRIBUTES)
        serialized = json.dumps(span.to_dict())
        assert "CANARY_NDA_RTL_999" not in serialized
        assert "CANARY_PRIVATE_JOURNAL_4242" not in serialized
        assert "canary_secret@example.com" not in serialized
