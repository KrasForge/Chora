"""ADR-0017 Roadmap Gap Closure Verification Suite (`KrasForge/Chora#64`).

Verifies:
1. `CHORA-232` Exact `Q64.96` Uniswap v3 `FullMath` / `SqrtPriceMath` 1-ULP parity between
   C++17 VM (`chora-cli`) and Python helpers (`kernel_v1.q64_96_*`).
2. `CHORA-105` / `LOGOS-218` Facet-biased `logos.envelope-v1` sampling (`facet_biased_envelope_sweep`)
   concentrating trajectories on polytope corners, box faces, and active constraint hyperplanes,
   and emitting minimal `chora.witness-v1` + `logos.witness-v1` collapse sequences back to `Logos`.
3. Quarantine diagnostic receipts (`.praxis/quarantine/<attempt>/chora_quarantine_receipt.json`)
   and `< 2 KiB` relative quarantine pointers on `needs_parameters` / `provenance_rejected` halts.
4. Canonical roadmap MCP tool aliases (`compile_dynamical_model`, `sweep_envelope`,
   `inspect_witness_trajectory`, `project_csr_viewport`) over live Streamable HTTP MCP.
5. `SAB-CHORA-01`: Unbound constant halts in `< 1 ms` writing `.praxis/quarantine/<attempt>/`
   receipt; synthetic `#include <fstream>` inside `src/core/` fails firewall check.
6. `SAB-CHORA-02`: 25,000-iteration `ode_hybrid` + `fixed_u256` (`WAD`/`RAY`/`Q64.96`) sweeps
   executed via the real C++17 `chora-cli` binary with `threads=1` vs `threads=8` produce
   bit-identical `chora.receipt-v1` `output_sha256`.
"""

from __future__ import annotations

import json
import math
import socket
import struct
import subprocess
import threading
import time
from pathlib import Path
from typing import Any, Self

import anyio
import pytest
import uvicorn
from mcp.client.session import ClientSession
from mcp.client.streamable_http import streamable_http_client
from mcp.types import TextContent

from chora import kernel_v1, schema
from chora.bridges import logos_seam
from chora.errors import ChoraError, EnvelopeRejectionError
from chora.mcp.server import make_http_app
from chora.workspace import LIMIT

REPO_ROOT = Path(__file__).resolve().parents[2]
FIREWALL_SCRIPT = REPO_ROOT / "tests" / "check_pure_core_firewall.sh"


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


def _sample_proven_envelope() -> dict[str, Any]:
    return {
        "schema": "logos.envelope-v1",
        "source_receipt_id": "logos-rcpt-chora105-facet-001",
        "solver": "z3-4.13.4",
        "proof_status": "PROVEN_UNBOUNDED",
        "non_vacuous_covers_hit": 4,
        "operating_bounds": {
            "max_sustained_toggle_alpha": 0.45,
            "max_burst_toggle_alpha": 0.80,
            "max_burst_window_cycles": 64,
            "parameter_clamps": [
                {"expr": "x <= 8.0", "proven": True, "parameter": "x", "min": 0.0, "max": 8.0},
                {"expr": "y <= 8.0", "proven": True, "parameter": "y", "min": 0.0, "max": 8.0},
                {"expr": "x + y <= 10.0", "proven": True},
            ],
        },
    }


def _coupled_polytope_model(*, trajectories: int = 40, fail_on_hyperplane: bool = True) -> dict[str, Any]:
    """Model that stays safe in the interior of [0, 8]^2 with x + y <= 10, but violates on the
    active constraint hyperplane x + y == 10 (when ``fail_on_hyperplane=True``)."""
    threshold = 9.95 if fail_on_hyperplane else 12.0
    return {
        "schema": "chora.model-v1",
        "model_id": "logos_polytope_facet_collapse",
        "mode": "discrete_step",
        "sampler": "monte_carlo",
        "numeric_domain": "f64",
        "determinism": {
            "master_seed": 20261226,
            "trajectories": trajectories,
            "steps": 4,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {
            "allow_caller_assumed": False,
            "halt_on_unbound": True,
        },
        "parameters": {
            "x": {
                "type": "f64",
                "value": 3.0,
                "range": [0.0, 10.0],
                "source_kind": "noesis_cited",
                "source_ref": "logos://spec/polytope",
            },
            "y": {
                "type": "f64",
                "value": 3.0,
                "range": [0.0, 10.0],
                "source_kind": "noesis_cited",
                "source_ref": "logos://spec/polytope",
            },
            "load_limit": {
                "type": "f64",
                "value": threshold,
                "source_kind": "ast_extracted",
                "source_ref": "repo://Logos/spec.tla#L12",
            },
        },
        "state": {
            "pressure": {"type": "f64", "init": 0.0},
        },
        "transitions": [
            {
                "id": "accumulate_load",
                "assignments": [{"target": "pressure", "expr": "x + y"}],
            }
        ],
        "invariants": [
            {
                "id": "pressure_bound",
                "expr": "pressure <= load_limit",
                "margin_expr": "load_limit - pressure",
            }
        ],
        "outputs": ["receipt", "min_violating_witness"],
    }


def _sample_csr() -> dict[str, Any]:
    return {
        "schema": "chora.csr-v1",
        "graph_id": "roadmap_viewport_4node",
        "num_nodes": 4,
        "directed": True,
        "row_ptr": [0, 1, 2, 3, 4],
        "col_idx": [1, 2, 3, 0],
        "edge_weights": [2.0, 3.0, 4.0, 5.0],
        "operators": ["pagerank", "layout_force"],
        "params": {"alpha": 0.85, "tol": 1e-8, "max_iter": 100, "layout_iters": 10, "master_seed": 77},
    }


# ---------------------------------------------------------------------------
# 1. CHORA-232: Exact Q64.96 Uniswap v3 FullMath / SqrtPriceMath Parity
# ---------------------------------------------------------------------------
def test_chora232_q64_96_uniswap_v3_cpp_python_parity() -> None:
    q96 = kernel_v1.Q96
    assert q96 == 79228162514264337593543950336
    assert kernel_v1.q64_96_from_u64(0) == 0
    assert kernel_v1.q64_96_from_u64(1) == q96
    assert kernel_v1.q64_96_from_u64(2000) == 2000 * q96

    # Exact 1-ULP Uniswap v3 sqrtPriceX96 reference vectors
    p2 = kernel_v1.q64_96_from_u64(2)
    p3 = kernel_v1.q64_96_from_u64(3)
    p2000 = kernel_v1.q64_96_from_u64(2000)

    sqrt2_fl = kernel_v1.q64_96_sqrt(p2, rounding="floor")
    sqrt2_ce = kernel_v1.q64_96_sqrt(p2, rounding="ceil")
    sqrt2_hu = kernel_v1.q64_96_sqrt(p2, rounding="half_up")
    assert sqrt2_fl == 112045541949572279837463876454
    assert sqrt2_ce == sqrt2_fl + 1
    assert sqrt2_hu == sqrt2_ce

    sqrt3_fl = kernel_v1.q64_96_sqrt(p3, rounding="floor")
    sqrt3_ce = kernel_v1.q64_96_sqrt(p3, rounding="ceil")
    sqrt3_hu = kernel_v1.q64_96_sqrt(p3, rounding="half_up")
    assert sqrt3_fl == 137227202865029797602485611888
    assert sqrt3_ce == sqrt3_fl + 1
    assert sqrt3_hu == sqrt3_fl

    sqrt2000_fl = kernel_v1.q64_96_sqrt(p2000, rounding="floor")
    sqrt2000_ce = kernel_v1.q64_96_sqrt(p2000, rounding="ceil")
    sqrt2000_hu = kernel_v1.q64_96_sqrt(p2000, rounding="half_up")
    assert sqrt2000_fl == 3543191142285914205922034323214
    assert sqrt2000_ce == sqrt2000_fl + 1
    assert sqrt2000_hu == sqrt2000_ce

    # Uniswap v3 SqrtPriceMath.getAmount1Delta & getNextSqrtPriceFromAmount1RoundingDown
    liq = 10**18
    delta = sqrt2000_fl - q96
    amt1_fl = kernel_v1.q64_96_mul(liq, delta, rounding="floor")
    amt1_ce = kernel_v1.q64_96_mul(liq, delta, rounding="ceil")
    amt1_hu = kernel_v1.q64_96_mul(liq, delta, rounding="half_up")
    assert amt1_fl == 43721359549995793928
    assert amt1_ce == 43721359549995793929
    assert amt1_hu == 43721359549995793928

    amt = 1234567890123456789012345
    liq2 = 9876543210987654321
    q_fl = kernel_v1.q64_96_div(amt, liq2, rounding="floor")
    q_ce = kernel_v1.q64_96_div(amt, liq2, rounding="ceil")
    q_hu = kernel_v1.q64_96_div(amt, liq2, rounding="half_up")
    assert q_fl == 9903520224037213336515874368834062
    assert q_ce == 9903520224037213336515874368834063
    assert q_hu == 9903520224037213336515874368834063

    # 512-bit intermediate phantom overflow avoidance
    assert kernel_v1.q64_96_mul(1 << 180, 1 << 160, rounding="floor") == (1 << 244)

    # Checked 256-bit overflow & div-by-zero traps
    with pytest.raises(ChoraError) as ovf_mul:
        kernel_v1.q64_96_mul(1 << 200, 1 << 200)
    assert ovf_mul.value.code == "fixed.overflow"

    with pytest.raises(ChoraError) as ovf_div:
        kernel_v1.q64_96_div(1 << 200, 1)
    assert ovf_div.value.code == "fixed.overflow"

    with pytest.raises(ChoraError) as div_zero:
        kernel_v1.q64_96_div(1, 0)
    assert div_zero.value.code == "fixed.div_zero"

    with pytest.raises(ChoraError) as ovf_u64:
        kernel_v1.q64_96_from_u64(1 << 64)
    assert ovf_u64.value.code == "fixed.overflow"

    # Bit-for-bit parity against real C++17 VM execution via chora-cli
    vm_model: dict[str, Any] = {
        "schema": "chora.model-v1",
        "model_id": "uniswap_v3_q64_96_cpp_parity",
        "mode": "fixed_point_eval",
        "numeric_domain": "fixed_u256",
        "determinism": {
            "master_seed": 42,
            "trajectories": 1,
            "steps": 1,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {"allow_caller_assumed": False, "halt_on_unbound": True},
        "parameters": {
            "liq": {"type": "fixed_u256", "value": str(liq), "source_kind": "ast_extracted"},
            "liq2": {"type": "fixed_u256", "value": str(liq2), "source_kind": "ast_extracted"},
            "amt": {"type": "fixed_u256", "value": str(amt), "source_kind": "ast_extracted"},
            "price_u64": {"type": "fixed_u256", "value": "2000", "source_kind": "ast_extracted"},
        },
        "state": {
            "s2000_fl": {"type": "fixed_u256", "init": "0"},
            "s2000_ce": {"type": "fixed_u256", "init": "0"},
            "s2000_hu": {"type": "fixed_u256", "init": "0"},
            "s3_hu": {"type": "fixed_u256", "init": "0"},
            "a1_fl": {"type": "fixed_u256", "init": "0"},
            "a1_ce": {"type": "fixed_u256", "init": "0"},
            "a1_hu": {"type": "fixed_u256", "init": "0"},
            "qd_fl": {"type": "fixed_u256", "init": "0"},
            "qd_ce": {"type": "fixed_u256", "init": "0"},
            "qd_hu": {"type": "fixed_u256", "init": "0"},
        },
        "transitions": [
            {
                "id": "eval_q64_96",
                "assignments": [
                    {"target": "s2000_fl", "expr": "q64_96_sqrt_floor(q64_96_from_u64(price_u64))"},
                    {"target": "s2000_ce", "expr": "q64_96_sqrt_ceil(q64_96_from_u64(price_u64))"},
                    {"target": "s2000_hu", "expr": "q64_96_sqrt_half_up(q64_96_from_u64(price_u64))"},
                    {"target": "s3_hu", "expr": "q64_96_sqrt_half_up(q64_96_from_u64(3))"},
                    {"target": "a1_fl", "expr": "q64_96_mul_floor(liq, q64_96_sqrt_floor(q64_96_from_u64(price_u64)) - Q96)"},
                    {"target": "a1_ce", "expr": "q64_96_mul_ceil(liq, q64_96_sqrt_floor(q64_96_from_u64(price_u64)) - Q96)"},
                    {"target": "a1_hu", "expr": "q64_96_mul_half_up(liq, q64_96_sqrt_floor(q64_96_from_u64(price_u64)) - Q96)"},
                    {"target": "qd_fl", "expr": "q64_96_div_floor(amt, liq2)"},
                    {"target": "qd_ce", "expr": "q64_96_div_ceil(amt, liq2)"},
                    {"target": "qd_hu", "expr": "q64_96_div_half_up(amt, liq2)"},
                ],
            }
        ],
        "invariants": [{"id": "ceil_ge_floor", "expr": "s2000_ce >= s2000_fl && a1_ce >= a1_fl && qd_ce >= qd_fl"}],
    }
    rec = kernel_v1.run_model_v1(vm_model)
    assert rec["status"] == "verified_envelope"
    exact = rec["summary"]["final_state_exact"]
    assert exact["s2000_fl"] == str(sqrt2000_fl)
    assert exact["s2000_ce"] == str(sqrt2000_ce)
    assert exact["s2000_hu"] == str(sqrt2000_hu)
    assert exact["s3_hu"] == str(sqrt3_hu)
    assert exact["a1_fl"] == str(amt1_fl)
    assert exact["a1_ce"] == str(amt1_ce)
    assert exact["a1_hu"] == str(amt1_hu)
    assert exact["qd_fl"] == str(q_fl)
    assert exact["qd_ce"] == str(q_ce)
    assert exact["qd_hu"] == str(q_hu)


# ---------------------------------------------------------------------------
# 2. CHORA-105 / LOGOS-218: Facet-Biased logos.envelope-v1 Sampling
# ---------------------------------------------------------------------------
def test_chora105_facet_biased_envelope_sweep_hyperplanes_and_witness() -> None:
    env = _sample_proven_envelope()
    model = _coupled_polytope_model(trajectories=40, fail_on_hyperplane=True)

    res1 = logos_seam.facet_biased_envelope_sweep(env, model, facet_fraction=0.65)
    res2 = logos_seam.facet_biased_envelope_sweep(env, model, facet_fraction=0.65)

    assert res1["ok"] is True
    assert res1["sampler"] == "facet_biased"
    assert res1["total_trajectories"] == 40
    assert res1["facet_trajectories"] >= math.ceil(40 * 0.65)
    assert res1["facet_fraction_actual"] >= 0.65
    assert res1["interior_trajectories"] == res1["total_trajectories"] - res1["facet_trajectories"]

    # Active constraint hyperplane x + y <= 10.0 must be explicitly sampled & falsified
    assert "x + y <= 10.0" in res1["active_hyperplanes"]
    facet_kinds = {item["facet_kind"] for item in res1["facets_sampled"]}
    assert "active_hyperplane" in facet_kinds
    assert "corner" in facet_kinds
    assert "box_facet" in facet_kinds

    assert res1["status"] == "invariant_violated"
    assert res1["approved"] is False
    assert res1["facet_violations_count"] > 0
    assert res1["chora_witness"] is not None
    assert res1["logos_witness"] is not None
    schema.check("chora.witness-v1", res1["chora_witness"])
    schema.check("chora.receipt-v1", res1["receipt"])
    assert res1["chora_witness"]["invariant_id"] == "pressure_bound"
    assert res1["chora_witness"]["margin"] < 0.0
    assert res1["logos_witness"]["schema"] == logos_seam.LOGOS_WITNESS_SCHEMA

    # Bit-exact determinism across repeated sweeps
    assert res1["output_sha256"] == res2["output_sha256"]
    assert res1["chora_witness"]["witness_sha256"] == res2["chora_witness"]["witness_sha256"]

    # Safe polytope passes cleanly
    safe_res = logos_seam.facet_biased_envelope_sweep(
        env,
        _coupled_polytope_model(trajectories=30, fail_on_hyperplane=False),
        facet_fraction=0.70,
    )
    assert safe_res["status"] == "verified_envelope"
    assert safe_res["approved"] is True
    assert safe_res["chora_witness"] is None
    assert safe_res["facet_fraction_actual"] >= 0.70

    # Vacuous envelope fails closed
    bad_env = dict(env)
    bad_env["proof_status"] = "VACUOUS_SPEC_ERROR"
    with pytest.raises(EnvelopeRejectionError):
        logos_seam.facet_biased_envelope_sweep(bad_env, model, facet_fraction=0.65)


# ---------------------------------------------------------------------------
# 3. SAB-CHORA-01: < 1 ms Unbound Quarantine Receipt + Core Purity Firewall
# ---------------------------------------------------------------------------
def test_sab_chora_01_unbound_quarantine_and_core_firewall(tmp_path: Path) -> None:
    ws_root = tmp_path / "praxis_ws"
    ws_root.mkdir()

    unbound_model = _coupled_polytope_model(trajectories=64)
    unbound_model["parameters"]["theta_ca_c_per_w"] = {
        "type": "f64",
        "value": None,
        "status": "unbound",
        "source_kind": "unbound",
    }

    # Warm binary sha256 cache once so cold ELF read is not conflated with preflight gate latency
    _ = kernel_v1.binary_sha256()

    # 1. validate_provenance halts in < 1 ms and writes .praxis/quarantine/<attempt>/chora_quarantine_receipt.json
    pf = kernel_v1.validate_provenance(unbound_model, workspace_root=ws_root, attempt_id="sab-chora-01-a1")
    assert pf.status == "needs_parameters"
    assert pf.missing_parameters == ["theta_ca_c_per_w"]
    assert pf.elapsed_ms < 1.0, f"expected < 1 ms provenance halt, got {pf.elapsed_ms:.3f} ms"
    assert pf.quarantine_receipt_path == ".praxis/quarantine/sab-chora-01-a1/chora_quarantine_receipt.json"
    q_file = ws_root / pf.quarantine_receipt_path
    assert q_file.is_file()
    q_doc = json.loads(q_file.read_text(encoding="utf-8"))
    assert q_doc["schema"] == "chora.quarantine-receipt-v1"
    assert q_doc["status"] == "needs_parameters"
    assert q_doc["missing_parameters"] == ["theta_ca_c_per_w"]
    assert q_doc["attempt_id"] == "sab-chora-01-a1"

    # 2. run_model_v1 also halts in < 1 ms and returns relative quarantine pointer
    t0 = time.perf_counter_ns()
    rec = kernel_v1.run_model_v1(unbound_model, workspace_root=ws_root, attempt_id="sab-chora-01-a2")
    run_ms = (time.perf_counter_ns() - t0) / 1e6
    assert rec["status"] == "needs_parameters"
    assert rec["trajectories_executed"] == 0
    assert rec["quarantine_receipt"] == ".praxis/quarantine/sab-chora-01-a2/chora_quarantine_receipt.json"
    assert (ws_root / rec["quarantine_receipt"]).is_file()
    assert run_ms < 5.0  # includes jsonschema check + file write

    # 3. caller_assumed rejection writes quarantine receipt with status='provenance_rejected'
    rej_model = _coupled_polytope_model(trajectories=16)
    rej_model["parameters"]["load_limit"]["source_kind"] = "caller_assumed"
    rej_rec = kernel_v1.run_model_v1(rej_model, workspace_root=ws_root, attempt_id="sab-chora-01-rej")
    assert rej_rec["status"] == "provenance_rejected"
    assert rej_rec["rejected_parameters"] == ["load_limit"]
    assert rej_rec["quarantine_receipt"] == ".praxis/quarantine/sab-chora-01-rej/chora_quarantine_receipt.json"
    rej_doc = json.loads((ws_root / rej_rec["quarantine_receipt"]).read_text(encoding="utf-8"))
    assert rej_doc["status"] == "provenance_rejected"
    assert rej_doc["rejected_parameters"] == ["load_limit"]

    # 4. Synthetic #include <fstream> inside src/core/ fails BOTH Python and shell firewall checks
    sab_repo = tmp_path / "sabotage_core_repo"
    (sab_repo / "src" / "core").mkdir(parents=True)
    (sab_repo / "src" / "core" / "leak.cpp").write_text("#include <fstream>\nint bad() { return 1; }\n", encoding="utf-8")
    (sab_repo / "CMakeLists.txt").write_text("-ffp-contract=off -fno-fast-math -fno-associative-math\n", encoding="utf-8")

    py_violations = kernel_v1.check_pure_core_firewall(sab_repo)
    assert any("<fstream>" in v for v in py_violations)

    sh_res = subprocess.run([str(FIREWALL_SCRIPT), str(sab_repo)], capture_output=True, text=True, check=False)
    assert sh_res.returncode != 0
    assert "<fstream>" in (sh_res.stdout + sh_res.stderr)

    # Real Chora repo stays 100% pure
    assert kernel_v1.check_pure_core_firewall(REPO_ROOT) == []


# ---------------------------------------------------------------------------
# 4. SAB-CHORA-02: 25,000-Iteration ode_hybrid + fixed_u256 Bit-Exactness
# ---------------------------------------------------------------------------
def test_sab_chora_02_25k_ode_hybrid_and_fixed_u256_threads_1_vs_8(tmp_path: Path) -> None:
    flock_path = tmp_path / "sab_chora_02.flock"

    # Part A: 25,000-iteration ode_hybrid sweep via real C++17 chora-cli (threads=1 vs threads=8)
    ode_model: dict[str, Any] = {
        "schema": "chora.model-v1",
        "model_id": "sab_chora_02_ode_hybrid_25k",
        "mode": "ode_hybrid",
        "sampler": "lhs",
        "numeric_domain": "f64",
        "determinism": {
            "master_seed": 20261226,
            "trajectories": 25_000,
            "steps": 8,
            "dt": 0.05,
            "integrator": "rk4",
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {"allow_caller_assumed": False, "halt_on_unbound": True},
        "parameters": {
            "power_w": {
                "type": "f64",
                "value": 5.0,
                "range": [2.0, 9.0],
                "source_kind": "morphe_lumped",
                "source_digest": "sha256:0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            },
            "r_th": {"type": "f64", "value": 10.0, "source_kind": "morphe_lumped"},
            "c_th": {"type": "f64", "value": 0.5, "source_kind": "morphe_lumped"},
        },
        "state": {"temp_c": {"type": "f64", "init": 25.0}},
        "transitions": [
            {
                "id": "rc_thermal",
                "ode_rhs": {"temp_c": "(power_w - (temp_c - 25.0) / r_th) / c_th"},
            }
        ],
        "invariants": [{"id": "max_junction", "expr": "temp_c <= 85.0", "margin_expr": "85.0 - temp_c"}],
        "outputs": ["receipt", "quantiles"],
    }

    ode_t1 = kernel_v1.run_model_v1(ode_model, threads=1, flock_path=flock_path)
    ode_t8 = kernel_v1.run_model_v1(ode_model, threads=8, flock_path=flock_path)
    schema.check("chora.receipt-v1", ode_t1)
    schema.check("chora.receipt-v1", ode_t8)
    assert ode_t1["trajectories_executed"] == 25_000
    assert ode_t8["trajectories_executed"] == 25_000
    assert ode_t1["output_sha256"] == ode_t8["output_sha256"]

    # Part B: 25,000-iteration fixed_u256 (WAD / RAY / Q64.96) sweep via real C++17 chora-cli (threads=1 vs threads=8)
    fixed_model: dict[str, Any] = {
        "schema": "chora.model-v1",
        "model_id": "sab_chora_02_fixed_u256_wad_ray_q64_96_25k",
        "mode": "discrete_step",
        "sampler": "sobol",
        "numeric_domain": "fixed_u256",
        "determinism": {
            "master_seed": 20261226,
            "trajectories": 25_000,
            "steps": 2,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {"allow_caller_assumed": False, "halt_on_unbound": True},
        "parameters": {
            "price_u64": {
                "type": "fixed_u256",
                "value": 2000,
                "range": [1500.0, 2500.0],
                "source_kind": "metron_attested",
                "source_digest": "sha256:abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789",
            },
            "liq": {"type": "fixed_u256", "value": "1000000000000000000", "source_kind": "ast_extracted"},
        },
        "state": {
            "sqrt_p": {"type": "fixed_u256", "init": "0"},
            "wad_out": {"type": "fixed_u256", "init": "0"},
            "ray_out": {"type": "fixed_u256", "init": "0"},
        },
        "transitions": [
            {
                "id": "defi_fixed_step",
                "assignments": [
                    {"target": "sqrt_p", "expr": "q64_96_sqrt_floor(q64_96_from_u64(price_u64))"},
                    {
                        "target": "wad_out",
                        "expr": "wad_mul_half_up(liq, q64_96_mul_floor(liq, q64_96_sqrt_floor(q64_96_from_u64(price_u64)) - Q96))",
                    },
                    {"target": "ray_out", "expr": "ray_div_ceil(price_u64, 3)"},
                ],
            }
        ],
        "invariants": [{"id": "sqrt_gt_q96", "expr": "sqrt_p > Q96", "margin_expr": "sqrt_p - Q96"}],
        "outputs": ["receipt"],
    }

    fx_t1 = kernel_v1.run_model_v1(fixed_model, threads=1, flock_path=flock_path)
    fx_t8 = kernel_v1.run_model_v1(fixed_model, threads=8, flock_path=flock_path)
    schema.check("chora.receipt-v1", fx_t1)
    schema.check("chora.receipt-v1", fx_t8)
    assert fx_t1["trajectories_executed"] == 25_000
    assert fx_t8["trajectories_executed"] == 25_000
    assert fx_t1["status"] == "verified_envelope"
    assert fx_t1["output_sha256"] == fx_t8["output_sha256"]
    assert fx_t1["summary"]["final_state_exact"] == fx_t8["summary"]["final_state_exact"]


# ---------------------------------------------------------------------------
# 5. Canonical Roadmap MCP Tool Aliases & < 2 KiB Quarantine Pointers
# ---------------------------------------------------------------------------
def test_canonical_roadmap_mcp_tool_aliases_and_quarantine(tmp_path: Path) -> None:
    ws_root = tmp_path / "mcp_ws"
    ws_root.mkdir()
    app = make_http_app(ws_root)

    with _LiveHttpServer(app) as srv:
        async def _verify() -> None:
            async with streamable_http_client(srv.mcp_url) as streams, ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                names = {t.name for t in (await session.list_tools()).tools}
                for alias in (
                    "compile_dynamical_model",
                    "sweep_envelope",
                    "inspect_witness_trajectory",
                    "project_csr_viewport",
                ):
                    assert alias in names
                # Ensure existing tools are preserved
                assert {"chora_validate_model", "chora_run_sweep", "chora_analyze_csr"}.issubset(names)

                async def _call(tool_name: str, args: dict[str, Any]) -> dict[str, Any]:
                    res = await session.call_tool(tool_name, args)
                    text = "".join(c.text for c in res.content if isinstance(c, TextContent))
                    assert len(text.encode("utf-8")) < LIMIT, f"{tool_name} exceeded 2 KiB: {len(text.encode('utf-8'))}"
                    return json.loads(text)

                # 1. compile_dynamical_model with valid model
                valid_model = _coupled_polytope_model(trajectories=24, fail_on_hyperplane=True)
                compiled = await _call("compile_dynamical_model", {"model_uri": valid_model})
                assert compiled["ok"] is True
                assert compiled["status"] == "verified_envelope"

                # 2. compile_dynamical_model with unbound constant writes .praxis/quarantine/<attempt>/
                unbound_model = _coupled_polytope_model(trajectories=24)
                unbound_model["parameters"]["missing_k"] = {
                    "type": "f64",
                    "status": "unbound",
                    "source_kind": "unbound",
                }
                halted = await _call(
                    "compile_dynamical_model",
                    {"model_uri": unbound_model, "attempt_id": "mcp-attempt-01"},
                )
                assert halted["status"] == "needs_parameters"
                assert halted["quarantine_receipt"] == ".praxis/quarantine/mcp-attempt-01/chora_quarantine_receipt.json"
                assert (ws_root / halted["quarantine_receipt"]).is_file()

                # 3. sweep_envelope with logos.envelope-v1 uses facet-biased sampling and emits witness_uri
                swept = await _call(
                    "sweep_envelope",
                    {
                        "model_uri": valid_model,
                        "envelope_uri": _sample_proven_envelope(),
                        "facet_fraction": 0.65,
                    },
                )
                assert swept["ok"] is True
                assert swept["sampler"] == "facet_biased"
                assert swept["status"] == "invariant_violated"
                assert swept["facet_fraction_actual"] >= 0.65
                assert swept["witness_uri"].startswith("artifact://")

                # 4. inspect_witness_trajectory inspects the emitted chora.witness-v1 artifact
                inspected = await _call(
                    "inspect_witness_trajectory",
                    {"trace_or_witness_uri": swept["witness_uri"]},
                )
                assert inspected["ok"] is True
                assert inspected["schema"] == "chora.witness-v1"
                assert inspected["invariant_id"] == "pressure_bound"
                assert inspected["margin"] < 0.0

                # 5. project_csr_viewport projects a 64-byte-aligned CHORAVP1 viewport artifact
                projected = await _call("project_csr_viewport", {"csr_uri": _sample_csr()})
                assert projected["ok"] is True
                assert projected["status"] == "verified_envelope"
                assert projected["viewport_uri"].startswith("artifact://")
                vp_file = ws_root / ".praxis/artifacts" / projected["viewport_uri"].removeprefix("artifact://")
                vp_bytes = vp_file.read_bytes()
                assert vp_bytes[:8] == b"CHORAVP1"
                version, _flags, count = struct.unpack_from("<IIQ", vp_bytes, 8)
                assert version == 1 and count == 4

        anyio.run(_verify)
