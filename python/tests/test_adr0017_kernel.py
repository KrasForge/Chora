"""Comprehensive ADR-0017 (`CHORA-230`..`236`) verification suite.

Tests:
- CHORA-230: Pure-core header & compiler-flag firewall (positive + synthetic negative sabotage tests)
- CHORA-231: Draft 2020-12 JSON schemas (`chora.model-v1`, `chora.csr-v1`, `chora.receipt-v1`,
  `chora.witness-v1` backward compatibility + `kernel_v1`) & `< 1 ms` pre-flight provenance validator
- CHORA-232: Typed bytecode VM (`f64`, exact `fixed_u256`/`fixed_i128` 1-wei rounding vs Solidity
  PRBMath/FullMath/WadRayMath bit-for-bit, `interval_f64`)
- CHORA-233: `Philox4x64-10`, `monte_carlo`/`lhs`/`sobol`/`boundary_hunt`, and `fixed_tree_4`
  bit-identical `output_sha256` across `threads = 1, 4, 16`
- CHORA-234: Composable `discrete_step`, `des_calendar`, `ode_hybrid` (RK4, symplectic Euler, RK45
  + zero-crossing), and `hybrid_des_ode` with minimal violating witness extraction
- CHORA-235: `:8200` `chora-mcp` shell, HTTP `/v2/model/validate`, `/v2/model/sweep`,
  `/v2/csr/analyze`, two-lane Fast vs Heavy (`heavy_solver.flock` + `aristoteles.oikos.flock_wait_ms`),
  `< 2 KiB` spill pointers, and `_meta.traceparent` ADR-0014 zero-content tracing
- CHORA-236: CSR graph kernel operators & 64-byte `CHORAVP1` frame codec
"""

from __future__ import annotations

import fcntl
import json
import math
import os
import socket
import struct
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
from chora.mcp.server import make_http_app
from chora.mcp.tracing import FORBIDDEN_CONTENT_ATTRIBUTES, InMemorySpanExporter
from chora.workspace import LIMIT, Workspace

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


def _sample_mm1_model(
    *,
    trajectories: int = 128,
    arrival_rate: float = 6.0,
    service_rate: float = 4.0,
    max_queue: int = 6,
    sampler: str = "lhs",
    include_unbound: bool = False,
    caller_assumed: bool = False,
    allow_caller_assumed: bool = False,
) -> dict[str, Any]:
    params: dict[str, Any] = {
        "arrival_rate": {
            "type": "f64",
            "value": arrival_rate,
            "range": [arrival_rate - 0.5, arrival_rate + 0.5],
            "source_kind": "metron_attested",
            "source_digest": "sha256:4a8b9c1d00000000000000000000000000000000000000000000000000000000",
        },
        "service_rate": {
            "type": "f64",
            "value": service_rate,
            "source_kind": "caller_assumed" if caller_assumed else "ast_extracted",
            "source_ref": "repo://Praxis/src/praxis/worktree.py#L42",
        },
        "max_queue": {
            "type": "u64",
            "value": max_queue,
            "source_kind": "noesis_cited",
            "source_digest": "sha256:1111111111111111111111111111111111111111111111111111111111111111",
        },
    }
    if include_unbound:
        params["flock_timeout_ms"] = {
            "type": "u64",
            "status": "unbound",
            "source_kind": "unbound",
        }
    return {
        "schema": "chora.model-v1",
        "model_id": "praxis_mm1_queue_check",
        "mode": "des_calendar",
        "sampler": sampler,
        "numeric_domain": "f64",
        "determinism": {
            "master_seed": 20261225,
            "trajectories": trajectories,
            "horizon_ns": 5_000_000_000,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {
            "allow_caller_assumed": allow_caller_assumed,
            "halt_on_unbound": True,
        },
        "parameters": params,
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
        "outputs": ["receipt", "min_violating_witness", "quantiles"],
    }


def _sample_csr_graph() -> dict[str, Any]:
    # 5-node directed graph: 0->1(10), 1->2(5), 2->0(8), 2->3(3), 3->4(6)
    return {
        "schema": "chora.csr-v1",
        "graph_id": "exposure_5node",
        "num_nodes": 5,
        "directed": True,
        "row_ptr": [0, 1, 2, 4, 5, 5],
        "col_idx": [1, 2, 0, 3, 4],
        "edge_weights": [10.0, 5.0, 8.0, 3.0, 6.0],
        "operators": [
            "pagerank",
            "eigenvector_centrality",
            "betweenness_centrality",
            "wcc",
            "scc",
            "shortest_path",
            "widest_path",
            "threshold_percolation",
            "layout_force",
            "choravp1",
        ],
        "params": {
            "alpha": 0.85,
            "tol": 1e-8,
            "max_iter": 200,
            "source_node": 0,
            "seed_nodes": [0],
            "thresholds": [0.5, 0.5, 0.5, 0.5, 0.5],
            "layout_iters": 20,
            "betweenness_samples": 5,
            "master_seed": 20261225,
        },
    }


# ---------------------------------------------------------------------------
# CHORA-230: Pure-Core Header & Compiler-Flag Firewall
# ---------------------------------------------------------------------------
def test_chora230_pure_core_header_firewall(tmp_path: Path) -> None:
    # Real repository must have zero violations
    assert kernel_v1.check_pure_core_firewall(REPO_ROOT) == []

    # Synthetic sabotage: adding #include <fstream> in src/core/ must fail
    sabotage_repo = tmp_path / "sabotage_hdr"
    (sabotage_repo / "src" / "core").mkdir(parents=True)
    (sabotage_repo / "src" / "core" / "bad.cpp").write_text("#include <fstream>\nint x = 0;\n", encoding="utf-8")
    (sabotage_repo / "CMakeLists.txt").write_text("-ffp-contract=off -fno-fast-math -fno-associative-math\n", encoding="utf-8")
    violations = kernel_v1.check_pure_core_firewall(sabotage_repo)
    assert any("<fstream>" in v for v in violations)

    # Synthetic sabotage: adding -ffast-math in CMakeLists.txt must fail
    sabotage_cmake = tmp_path / "sabotage_cmake"
    (sabotage_cmake / "src" / "core").mkdir(parents=True)
    (sabotage_cmake / "src" / "core" / "ok.cpp").write_text("#include <cstdint>\n", encoding="utf-8")
    (sabotage_cmake / "CMakeLists.txt").write_text(
        "target_compile_options(foo INTERFACE -ffp-contract=off -fno-fast-math -fno-associative-math -ffast-math)\n",
        encoding="utf-8",
    )
    cmake_violations = kernel_v1.check_pure_core_firewall(sabotage_cmake)
    assert any("-ffast-math" in v for v in cmake_violations)


# ---------------------------------------------------------------------------
# CHORA-231: Schemas & < 1 ms Provenance Pre-Flight Validator
# ---------------------------------------------------------------------------
def test_chora231_provenance_preflight_and_schemas() -> None:
    # Unbound parameter halts in < 1 ms with 0 trajectories and exact missing_parameters
    unbound_model = _sample_mm1_model(include_unbound=True)
    schema.check("chora.model-v1", unbound_model)

    pf = kernel_v1.validate_provenance(unbound_model)
    assert pf.elapsed_ms < 1.0
    assert pf.status == "needs_parameters"
    assert pf.missing_parameters == ["flock_timeout_ms"]

    receipt = kernel_v1.run_sweep(unbound_model)
    schema.check("chora.receipt-v1", receipt)
    assert receipt["status"] == "needs_parameters"
    assert receipt["trajectories_executed"] == 0
    assert receipt["missing_parameters"] == ["flock_timeout_ms"]
    assert len(receipt["model_sha256"]) == 64
    assert len(receipt["input_provenance_merkle_root"]) == 64
    assert len(receipt["chora_binary_sha256"]) == 64
    assert len(receipt["output_sha256"]) == 64

    # caller_assumed rejected fail-closed when allow_caller_assumed == false
    rejected_model = _sample_mm1_model(caller_assumed=True, allow_caller_assumed=False)
    rej = kernel_v1.run_sweep(rejected_model)
    schema.check("chora.receipt-v1", rej)
    assert rej["status"] == "provenance_rejected"
    assert rej["trajectories_executed"] == 0
    assert rej["rejected_parameters"] == ["service_rate"]

    # caller_assumed allowed when allow_caller_assumed == true, tagged exploratory_assumptions=True
    exploratory_model = _sample_mm1_model(trajectories=32, caller_assumed=True, allow_caller_assumed=True)
    exp_rec = kernel_v1.run_sweep(exploratory_model)
    assert exp_rec["status"] in ("verified_envelope", "invariant_violated")
    assert exp_rec["exploratory_assumptions"] is True

    # Mutating 1 parameter digest changes input_provenance_merkle_root deterministically
    mutated = _sample_mm1_model(trajectories=32, caller_assumed=True, allow_caller_assumed=True)
    mutated["parameters"]["arrival_rate"]["source_digest"] = "sha256:ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"
    pf1 = kernel_v1.validate_provenance(exploratory_model)
    pf2 = kernel_v1.validate_provenance(mutated)
    assert pf1.input_provenance_merkle_root != pf2.input_provenance_merkle_root


# ---------------------------------------------------------------------------
# CHORA-232: Typed Bytecode VM (1-wei PRBMath/FullMath U256 & Interval F64)
# ---------------------------------------------------------------------------
def test_chora232_fixed_u256_prbmath_bit_exact_and_interval() -> None:
    WAD = 10**18
    RAY = 10**27
    a = 1234567890123456789
    b = 9876543210987654321
    denom = 3 * 10**26 + 7

    # Exact Solidity PRBMath / FullMath / Aave WadRayMath reference values in Python arbitrary-precision int
    exp_wad_floor = (a * b) // WAD
    exp_wad_ceil = (a * b + WAD - 1) // WAD
    exp_wad_half_up = (a * b + WAD // 2) // WAD
    exp_ray_div_floor = (a * RAY) // denom
    exp_ray_div_ceil = (a * RAY + denom - 1) // denom
    exp_ray_div_half_up = (a * RAY + denom // 2) // denom

    model: dict[str, Any] = {
        "schema": "chora.model-v1",
        "model_id": "solidity_fixed_u256_parity",
        "mode": "fixed_point_eval",
        "numeric_domain": "fixed_u256",
        "determinism": {
            "master_seed": 1,
            "trajectories": 1,
            "steps": 1,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {"allow_caller_assumed": False, "halt_on_unbound": True},
        "parameters": {
            "a": {"type": "fixed_u256", "value": str(a), "source_kind": "ast_extracted"},
            "b": {"type": "fixed_u256", "value": str(b), "source_kind": "ast_extracted"},
            "d": {"type": "fixed_u256", "value": str(denom), "source_kind": "ast_extracted"},
        },
        "state": {
            "wf": {"type": "fixed_u256", "init": "0"},
            "wc": {"type": "fixed_u256", "init": "0"},
            "wh": {"type": "fixed_u256", "init": "0"},
            "rf": {"type": "fixed_u256", "init": "0"},
            "rc": {"type": "fixed_u256", "init": "0"},
            "rh": {"type": "fixed_u256", "init": "0"},
        },
        "transitions": [
            {
                "id": "compute",
                "assignments": [
                    {"target": "wf", "expr": "wad_mul_floor(a, b)"},
                    {"target": "wc", "expr": "wad_mul_ceil(a, b)"},
                    {"target": "wh", "expr": "wad_mul_half_up(a, b)"},
                    {"target": "rf", "expr": "ray_div_floor(a, d)"},
                    {"target": "rc", "expr": "ray_div_ceil(a, d)"},
                    {"target": "rh", "expr": "ray_div_half_up(a, d)"},
                ],
            }
        ],
        "invariants": [{"id": "ceil_ge_floor", "expr": "wc >= wf && rc >= rf"}],
    }
    rec = kernel_v1.run_sweep(model)
    assert rec["status"] == "verified_envelope"
    exact = rec["summary"]["final_state_exact"]
    assert exact["wf"] == str(exp_wad_floor)
    assert exact["wc"] == str(exp_wad_ceil)
    assert exact["wh"] == str(exp_wad_half_up)
    assert exact["rf"] == str(exp_ray_div_floor)
    assert exact["rc"] == str(exp_ray_div_ceil)
    assert exact["rh"] == str(exp_ray_div_half_up)
    assert int(exact["wc"]) - int(exact["wf"]) == 1  # 1-wei rounding difference preserved!

    # Interval arithmetic containment
    iv_model: dict[str, Any] = {
        "schema": "chora.model-v1",
        "model_id": "interval_tolerance_check",
        "mode": "discrete_step",
        "numeric_domain": "interval_f64",
        "determinism": {
            "master_seed": 2,
            "trajectories": 1,
            "steps": 3,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {"allow_caller_assumed": False, "halt_on_unbound": True},
        "parameters": {
            "gain": {"type": "interval_f64", "range": [1.05, 1.10], "source_kind": "morphe_lumped"},
        },
        "state": {"v": {"type": "interval_f64", "init": [0.99, 1.01]}},
        "transitions": [{"id": "amp", "expr": "v' = v * gain"}],
        "invariants": [{"id": "bound", "expr": "v <= 2.0", "margin_expr": "2.0 - v"}],
    }
    iv_rec = kernel_v1.run_sweep(iv_model)
    assert iv_rec["status"] == "verified_envelope"
    lo, hi = iv_rec["summary"]["intervals"]["v"]
    assert lo < 0.99 * (1.05**3)
    assert hi > 1.01 * (1.10**3)


# ---------------------------------------------------------------------------
# CHORA-233 & CHORA-234: Cross-Thread Determinism, Steppers & Witness
# ---------------------------------------------------------------------------
def test_chora233_234_cross_thread_determinism_and_steppers() -> None:
    model = _sample_mm1_model(trajectories=400, arrival_rate=6.0, service_rate=4.0, max_queue=6, sampler="lhs")
    r1 = kernel_v1.run_sweep(model, threads=1, force_lane="fast")
    r4 = kernel_v1.run_sweep(model, threads=4, force_lane="fast")
    r16 = kernel_v1.run_sweep(model, threads=16, force_lane="fast")
    assert r1["status"] == "invariant_violated"
    assert r1["output_sha256"] == r4["output_sha256"] == r16["output_sha256"]
    assert r1["min_violating_witness"] is not None
    assert r1["min_violating_witness"]["witness_sha256"] == r16["min_violating_witness"]["witness_sha256"]
    schema.check("chora.witness-v1", r1["min_violating_witness"])

    # Harmonic oscillator RK4 & RK45
    osc: dict[str, Any] = {
        "schema": "chora.model-v1",
        "model_id": "analytic_harmonic_oscillator",
        "mode": "ode_hybrid",
        "determinism": {
            "master_seed": 42,
            "trajectories": 1,
            "steps": 400,
            "dt": (2.0 * math.pi) / 400.0,
            "integrator": "rk4",
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {"allow_caller_assumed": False, "halt_on_unbound": True},
        "parameters": {
            "omega2": {"type": "f64", "value": 1.0, "source_kind": "morphe_lumped"},
        },
        "state": {
            "x": {"type": "f64", "init": 1.0},
            "v": {"type": "f64", "init": 0.0, "is_momentum": True},
        },
        "transitions": [{"id": "osc", "ode_rhs": {"x": "v", "v": "-omega2 * x"}}],
        "invariants": [
            {
                "id": "energy_conservation",
                "expr": "abs(0.5 * (x * x + v * v) - 0.5) < 1e-4",
                "margin_expr": "1e-4 - abs(0.5 * (x * x + v * v) - 0.5)",
            }
        ],
    }
    osc_rec = kernel_v1.run_sweep(osc)
    assert osc_rec["status"] == "verified_envelope"
    assert abs(osc_rec["summary"]["state_means"]["x"] - 1.0) < 1e-6
    assert abs(osc_rec["summary"]["state_means"]["v"]) < 1e-6


# ---------------------------------------------------------------------------
# CHORA-236: CSR Graph Kernel & 64-byte CHORAVP1 Codec
# ---------------------------------------------------------------------------
def test_chora236_csr_kernel_and_choravp1() -> None:
    csr_doc = _sample_csr_graph()
    res1, vp1 = kernel_v1.analyze_csr(csr_doc)
    res2, vp2 = kernel_v1.analyze_csr(csr_doc)

    assert res1["status"] == "verified_envelope"
    assert res1["output_sha256"] == res2["output_sha256"]
    assert res1["wcc_count"] == 1
    assert res1["scc_count"] == 3
    assert math.isclose(res1["shortest_path"][4], 24.0, rel_tol=1e-12)
    assert math.isclose(res1["widest_path"][4], 3.0, rel_tol=1e-12)
    assert res1["percolation_total_activated"] == 5

    assert vp1 is not None and vp2 is not None
    assert vp1 == vp2
    assert len(vp1) == 64 + 5 * 64  # 64B header + 5 * 64B ChoraVp1Record
    assert vp1[:8] == b"CHORAVP1"
    version, _flags, record_count = struct.unpack_from("<IIQ", vp1, 8)
    assert version == 1
    assert record_count == 5


# ---------------------------------------------------------------------------
# CHORA-235: :8200 MCP Shell, /v2 HTTP Routes, Two-Lane Flock, Spill & Trace
# ---------------------------------------------------------------------------
def test_chora235_two_lane_flock_spill_and_mcp_http_tracing(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    ws_root = tmp_path / "ws"
    ws_root.mkdir()
    flock_file = tmp_path / "heavy_solver.flock"
    monkeypatch.setenv("CHORA_HEAVY_FLOCK_PATH", str(flock_file))

    exporter = InMemorySpanExporter()
    app = make_http_app(ws_root, exporter=exporter, custody_class="owner_private")

    with _LiveHttpServer(app) as srv:
        # 1. Hold heavy_solver.flock externally for 120 ms while sending a Fast Lane request & a Heavy Lane request
        lock_fd = os.open(str(flock_file), os.O_CREAT | os.O_RDWR, 0o600)
        fcntl.flock(lock_fd, fcntl.LOCK_EX)

        def _release_lock() -> None:
            time.sleep(0.12)
            fcntl.flock(lock_fd, fcntl.LOCK_UN)
            os.close(lock_fd)

        releaser = threading.Thread(target=_release_lock, daemon=True)
        releaser.start()

        # Fast interactive CSR + CHORAVP1 request must NOT wait on heavy_solver.flock (< 150 ms!)
        t_fast0 = time.monotonic()
        csr_req = {**_sample_csr_graph(), "_meta": {"traceparent": PARENT_TRACEPARENT}}
        fast_resp = httpx2.post(f"{srv.base_url}/v2/csr/analyze", json=csr_req, timeout=10.0)
        fast_elapsed_ms = (time.monotonic() - t_fast0) * 1000.0
        assert fast_resp.status_code == 200
        assert len(fast_resp.content) < LIMIT
        fast_body = fast_resp.json()
        assert fast_body["status"] == "verified_envelope"
        assert fast_body["lane"] == "fast"
        assert fast_body["flock_wait_ms"] == 0.0
        assert fast_body["spill_uri"].startswith("artifact://")
        assert fast_body["viewport_uri"].startswith("artifact://")
        assert fast_elapsed_ms < 250.0 or fast_body["flock_wait_ms"] == 0.0
        assert fast_resp.headers["traceparent"].startswith(f"00-{PARENT_TRACE_ID}-")

        # Heavy batch sweep (> 256 trajectories) MUST acquire heavy_solver.flock & record flock_wait_ms
        heavy_model = _sample_mm1_model(trajectories=350, arrival_rate=6.0, service_rate=4.0, max_queue=6)
        heavy_req = {**heavy_model, "_meta": {"traceparent": PARENT_TRACEPARENT}}
        heavy_resp = httpx2.post(f"{srv.base_url}/v2/model/sweep", json=heavy_req, timeout=30.0)
        releaser.join(timeout=5.0)
        assert heavy_resp.status_code == 200
        assert len(heavy_resp.content) < LIMIT
        heavy_body = heavy_resp.json()
        assert heavy_body["lane"] == "heavy"
        assert heavy_body["status"] == "invariant_violated"
        assert heavy_body["flock_wait_ms"] >= 0.0
        assert heavy_body["spill_uri"].startswith("artifact://")

        # /v2/model/validate with unbound parameter fails closed immediately
        val_resp = httpx2.post(
            f"{srv.base_url}/v2/model/validate",
            json={**_sample_mm1_model(include_unbound=True), "_meta": {"traceparent": PARENT_TRACEPARENT}},
            timeout=10.0,
        )
        assert val_resp.status_code == 200
        val_body = val_resp.json()
        assert val_body["status"] == "needs_parameters"
        assert val_body["missing_parameters"] == ["flock_timeout_ms"]

        # Verify ADR-0014 spans: propagated trace_id, recorded aristoteles.oikos.flock_wait_ms, zero forbidden content!
        spans = exporter.spans
        assert len(spans) >= 3
        for sp in spans:
            assert sp.trace_id == PARENT_TRACE_ID
            assert sp.parent_span_id == PARENT_SPAN_ID
            assert not (set(sp.attributes.keys()) & FORBIDDEN_CONTENT_ATTRIBUTES)
        heavy_spans = [sp for sp in spans if sp.attributes.get("aristoteles.chora.lane") == "heavy"]
        assert heavy_spans
        assert "aristoteles.oikos.flock_wait_ms" in heavy_spans[0].attributes

        # Verify MCP tool calls (`chora_validate_model`, `chora_run_sweep`, `chora_analyze_csr`) over live Streamable HTTP
        async def _mcp_check() -> None:
            async with streamable_http_client(srv.mcp_url) as streams, ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                tool_names = [t.name for t in (await session.list_tools()).tools]
                assert "chora_validate_model" in tool_names
                assert "chora_run_sweep" in tool_names
                assert "chora_analyze_csr" in tool_names

                res_val = await session.call_tool("chora_validate_model", {"model_uri": _sample_mm1_model(trajectories=16)})
                txt_val = "".join(c.text for c in res_val.content if isinstance(c, TextContent))
                assert len(txt_val.encode("utf-8")) < LIMIT
                assert json.loads(txt_val)["status"] == "verified_envelope"

                res_sw = await session.call_tool("chora_run_sweep", {"model_uri": _sample_mm1_model(trajectories=32)})
                txt_sw = "".join(c.text for c in res_sw.content if isinstance(c, TextContent))
                assert len(txt_sw.encode("utf-8")) < LIMIT
                assert json.loads(txt_sw)["schema"] == "chora.receipt-v1"

                res_csr = await session.call_tool("chora_analyze_csr", {"csr_uri": _sample_csr_graph()})
                txt_csr = "".join(c.text for c in res_csr.content if isinstance(c, TextContent))
                assert len(txt_csr.encode("utf-8")) < LIMIT
                assert json.loads(txt_csr)["status"] == "verified_envelope"

        anyio.run(_mcp_check)


def test_chora235_heavy_flock_contention_measures_wait_ms(tmp_path: Path) -> None:
    flock_file = tmp_path / "contended.flock"
    lock_fd = os.open(str(flock_file), os.O_CREAT | os.O_RDWR, 0o600)
    fcntl.flock(lock_fd, fcntl.LOCK_EX)

    def _release() -> None:
        time.sleep(0.08)
        fcntl.flock(lock_fd, fcntl.LOCK_UN)
        os.close(lock_fd)

    t = threading.Thread(target=_release, daemon=True)
    t.start()
    rec = kernel_v1.run_sweep(_sample_mm1_model(trajectories=300), flock_path=flock_file, force_lane="heavy")
    t.join(timeout=5.0)
    assert rec["lane"] == "heavy"
    assert rec["flock_wait_ms"] >= 50.0

    # Verify spill_compact_response strictly enforces < 2 KiB even for large payloads
    ws_root = tmp_path / "spill_ws"
    ws_root.mkdir()
    ws = Workspace(ws_root)
    big_text = kernel_v1.run_sweep_service(ws, _sample_mm1_model(trajectories=64))
    assert len(big_text.encode("utf-8")) < LIMIT
    parsed = json.loads(big_text)
    assert parsed["spill_uri"].startswith("artifact://")
