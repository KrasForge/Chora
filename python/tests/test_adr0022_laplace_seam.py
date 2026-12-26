"""ADR-0022 (`LAPLACE-308`) Two-Scale ``Laplace`` <-> ``Chora`` Calibration & Timeline Verification Suite.

Verifies:
1. ``source_kind: "laplace_calibrated"`` provenance support across ``schemas/chora.model-v1.json``,
   C++17 ``src/core/provenance.cpp`` (via ``chora-cli``), and Python ``kernel_v1.py``:
   - Acceptance with valid ``sha256:<64-hex>`` ``source_digest`` + Merkle root sensitivity.
   - Fail-closed ``provenance_rejected`` when ``source_digest`` is missing, empty, or malformed.
2. ``calibrate_des_model_from_laplace_histograms``:
   - Binds empirical syscall/lock/DMA latency distributions (``p50``, ``p95``, ``p99``, bucket CDFs,
     unit conversion, quantile suffixes, and stochastic distributions) with ``sha256:`` digests into
     ``chora.model-v1`` (``mode: "des_calendar"``).
   - Leaves unmapped slots strictly ``unbound`` (zero guessing), causing sweeps to halt cleanly with
     ``needs_parameters``.
3. ``sweep_des_for_laplace_timeline``:
   - Executes deterministic ``des_calendar`` sweeps and lowers minimal violating ``chora.witness-v1``
     directly into a ``laplace.schedule-v1``-ready ``import_chora_timeline`` envelope carrying
     ``origin_witness_ref``, ``master_seed``, and concrete ``events[]`` for ``fsync_stall``,
     ``packet_drop``, and ``lease_expire``.
4. End-to-end MCP tools (``chora_calibrate_from_laplace``, ``chora_des_sweep_for_laplace``) and
   HTTP routes (``/v2/laplace/calibrate``, ``/v2/laplace/des-sweep``) with ``< 2 KiB`` responses and
   ADR-0014 W3C ``_meta.traceparent`` zero-content OTLP spans.
5. Pure-core firewall remains clean (``kernel_v1.check_pure_core_firewall() == []``).
"""

from __future__ import annotations

import json
import socket
import subprocess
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
from chora.bridges import laplace_seam
from chora.canonical import dumps
from chora.errors import ChoraError
from chora.mcp.server import make_http_app
from chora.mcp.tracing import FORBIDDEN_CONTENT_ATTRIBUTES, InMemorySpanExporter
from chora.workspace import LIMIT

REPO_ROOT = Path(__file__).resolve().parents[2]
PARENT_TRACE_ID = "4bf92f3577b34da6a3ce929d0e0e4736"
PARENT_SPAN_ID = "00f067aa0ba902b7"
PARENT_TRACEPARENT = f"00-{PARENT_TRACE_ID}-{PARENT_SPAN_ID}-01"
VALID_DIGEST_A = "sha256:" + "a1b2c3d4" * 8
VALID_DIGEST_B = "sha256:" + "deadbeef" * 8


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


def _des_storage_template(*, bind_lease_timeout: bool = True, lease_timeout_ms: float = 50.0) -> dict[str, Any]:
    """DES storage/lease replication model whose tail fsync_stall + packet_drop triggers lease_expire."""
    lease_param: dict[str, Any] = (
        {
            "type": "f64",
            "value": lease_timeout_ms,
            "status": "bound",
            "source_kind": "ast_extracted",
            "source_ref": "repo://Laplace/kernel/lease.c#L44",
        }
        if bind_lease_timeout
        else {
            "type": "f64",
            "value": None,
            "status": "unbound",
            "source_kind": "unbound",
        }
    )
    return {
        "schema": "chora.model-v1",
        "model_id": "laplace_wal_lease_race_des",
        "mode": "des_calendar",
        "sampler": "boundary_hunt",
        "numeric_domain": "f64",
        "determinism": {
            "master_seed": 20261226,
            "trajectories": 32,
            "horizon_ns": 200_000_000,
            "max_events": 64,
            "fp_contract": "off",
            "reduction": "fixed_tree_4",
        },
        "provenance_policy": {
            "allow_caller_assumed": False,
            "halt_on_unbound": True,
        },
        "parameters": {
            "fsync_stall_ms": {
                "type": "f64",
                "value": None,
                "status": "unbound",
                "source_kind": "unbound",
            },
            "fsync_stall_p99_ms": {
                "type": "f64",
                "value": None,
                "status": "unbound",
                "source_kind": "unbound",
            },
            "lock_hold_us": {
                "type": "f64",
                "value": None,
                "status": "unbound",
                "source_kind": "unbound",
            },
            "dma_stall_ns": {
                "type": "f64",
                "value": None,
                "status": "unbound",
                "source_kind": "unbound",
            },
            "lease_timeout_ms": lease_param,
            "fsync_period_ns": {
                "type": "u64",
                "value": 25_000_000,
                "status": "bound",
                "source_kind": "ast_extracted",
                "source_ref": "repo://Laplace/kernel/wal.c#L18",
            },
            "packet_drop_period_ns": {
                "type": "u64",
                "value": 30_000_000,
                "status": "bound",
                "source_kind": "ast_extracted",
                "source_ref": "repo://Laplace/kernel/net.c#L82",
            },
            "lease_check_period_ns": {
                "type": "u64",
                "value": 40_000_000,
                "status": "bound",
                "source_kind": "ast_extracted",
                "source_ref": "repo://Laplace/kernel/lease.c#L91",
            },
        },
        "state": {
            "stall_acc_ms": {"type": "f64", "init": 0.0},
            "dropped_packets": {"type": "u64", "init": 0},
            "lease_expired": {"type": "u64", "init": 0},
        },
        "transitions": [
            {
                "id": "fsync_stall",
                "trigger": "every_ns(fsync_period_ns)",
                "priority": 1,
                "expr": "stall_acc_ms' = stall_acc_ms + fsync_stall_ms",
            },
            {
                "id": "packet_drop",
                "trigger": "every_ns(packet_drop_period_ns)",
                "priority": 2,
                "expr": "dropped_packets' = dropped_packets + 1",
            },
            {
                "id": "lease_expire",
                "trigger": "every_ns(lease_check_period_ns)",
                "priority": 3,
                "guard": "stall_acc_ms > lease_timeout_ms && dropped_packets >= 1",
                "expr": "lease_expired' = 1",
            },
        ],
        "invariants": [
            {
                "id": "inv_no_lease_split_brain",
                "expr": "lease_expired == 0",
                "margin_expr": "lease_timeout_ms - stall_acc_ms",
            }
        ],
        "outputs": ["receipt", "min_violating_witness"],
    }


def _sample_laplace_histograms(*, high_tail: bool = True) -> dict[str, Any]:
    """Empirical syscall, lock, and DMA latency histograms exported from Laplace."""
    fsync_p99 = 65.0 if high_tail else 8.0
    fsync_p95 = 24.0 if high_tail else 5.0
    fsync_p50 = 4.0 if high_tail else 2.0
    return {
        "schema": "laplace.histograms-v1",
        "source_ref": "laplace://transcript/sha256:99887766",
        "trace_sha256": "sha256:" + "11223344" * 8,
        "histograms": {
            "fsync_stall_ms": {
                "category": "syscall",
                "unit": "ms",
                "p50": fsync_p50,
                "p95": fsync_p95,
                "p99": fsync_p99,
                "buckets": [
                    {"le": 2.0, "cdf": 0.25},
                    {"le": fsync_p50, "cdf": 0.50},
                    {"le": fsync_p95, "cdf": 0.95},
                    {"le": fsync_p99, "cdf": 0.99},
                    {"le": fsync_p99 + 10.0, "cdf": 1.00},
                ],
                "source_digest": VALID_DIGEST_A,
            },
            # Lock histogram supplied ONLY as bucket CDF counts (tests deterministic CDF inversion!)
            "lock_hold_us": {
                "category": "lock",
                "unit": "us",
                "buckets": [
                    {"le": 10.0, "count": 50},
                    {"le": 40.0, "count": 45},
                    {"le": 120.0, "count": 4},
                    {"le": 200.0, "count": 1},
                ],
            },
            # DMA histogram in microseconds matching dma_stall_ns (tests deterministic us -> ns conversion!)
            "dma_stall": {
                "category": "dma",
                "unit": "us",
                "p50": 15.0,
                "p95": 45.0,
                "p99": 90.0,
                "source_digest": VALID_DIGEST_B,
            },
        },
    }


def _stored(root: Path, uri: str) -> Path:
    return root / ".praxis/artifacts" / uri.removeprefix("artifact://")


# ---------------------------------------------------------------------------
# 1. source_kind: "laplace_calibrated" Provenance & CHORA-INV-03 Tests
# ---------------------------------------------------------------------------


def test_laplace_calibrated_provenance_acceptance_and_merkle_binding() -> None:
    model = laplace_seam.calibrate_des_model_from_laplace_histograms(
        _des_storage_template(bind_lease_timeout=True),
        _sample_laplace_histograms(),
    )
    schema.check("chora.model-v1", model)

    # Python < 1 ms preflight
    pf = kernel_v1.validate_provenance(model)
    assert pf.status == "ok"
    assert pf.missing_parameters == []
    assert pf.rejected_parameters == []
    assert pf.exploratory_assumptions is False
    assert pf.elapsed_ms < 5.0

    # C++17 chora-cli validate-model acceptance
    receipt = kernel_v1.validate_model(model)
    assert receipt["status"] == "verified_envelope"
    assert receipt["input_provenance_merkle_root"] == pf.input_provenance_merkle_root
    assert receipt["exploratory_assumptions"] is False

    # Mutating source_digest changes input_provenance_merkle_root in both Python and C++
    mutated = json.loads(json.dumps(model))
    mutated["parameters"]["fsync_stall_ms"]["source_digest"] = "sha256:" + "ff" * 32
    pf_mut = kernel_v1.validate_provenance(mutated)
    receipt_mut = kernel_v1.validate_model(mutated)
    assert pf_mut.input_provenance_merkle_root == receipt_mut["input_provenance_merkle_root"]
    assert pf_mut.input_provenance_merkle_root != pf.input_provenance_merkle_root


@pytest.mark.parametrize(
    "bad_digest",
    [
        None,
        "",
        "sha256:deadbeef",
        "md5:" + "0" * 64,
        "0" * 64,
        "sha256:" + "g" * 64,
    ],
)
def test_laplace_calibrated_missing_or_malformed_digest_rejected_fail_closed(bad_digest: str | None) -> None:
    model = laplace_seam.calibrate_des_model_from_laplace_histograms(
        _des_storage_template(bind_lease_timeout=True),
        _sample_laplace_histograms(),
    )
    if bad_digest is None:
        model["parameters"]["fsync_stall_ms"].pop("source_digest", None)
    else:
        model["parameters"]["fsync_stall_ms"]["source_digest"] = bad_digest

    # 1. Python preflight rejects fail-closed
    pf = kernel_v1.validate_provenance(model)
    assert pf.status == "provenance_rejected"
    assert pf.rejected_parameters == ["fsync_stall_ms"]

    # 2. kernel_v1.validate_model & run_sweep reject fail-closed
    val_receipt = kernel_v1.validate_model(model)
    assert val_receipt["status"] == "provenance_rejected"
    assert val_receipt["rejected_parameters"] == ["fsync_stall_ms"]

    sweep_res = laplace_seam.sweep_des_for_laplace_timeline(model)
    assert sweep_res["status"] == "provenance_rejected"
    assert sweep_res["approved"] is False
    assert sweep_res["rejected_parameters"] == ["fsync_stall_ms"]
    assert sweep_res["trajectories_executed"] == 0
    assert sweep_res["laplace_timeline"] is None

    # 3. Direct C++17 chora-cli validate-model enforces identical CHORA-INV-03 rule
    cli = kernel_v1.find_chora_cli()
    proc = subprocess.run(
        [str(cli), "validate-model", "-"],
        input=dumps(model).encode("utf-8"),
        capture_output=True,
        timeout=5.0,
        check=True,
    )
    cpp_receipt = json.loads(proc.stdout.decode("utf-8"))
    assert cpp_receipt["status"] == "provenance_rejected"
    assert cpp_receipt["rejected_parameters"] == ["fsync_stall_ms"]
    assert cpp_receipt["input_provenance_merkle_root"] == pf.input_provenance_merkle_root


# ---------------------------------------------------------------------------
# 2. Histogram Calibration & Zero-Guessing Unbound Parameter Tests
# ---------------------------------------------------------------------------


def test_calibrate_des_model_binds_histograms_and_leaves_unmapped_unbound() -> None:
    template = _des_storage_template(bind_lease_timeout=False)
    histograms = _sample_laplace_histograms(high_tail=True)

    calibrated, meta = laplace_seam.calibrate_des_model_with_metadata(template, histograms)
    schema.check("chora.model-v1", calibrated)

    params = calibrated["parameters"]
    # Mapped syscall histogram: value = p50, range = [min/p50, p99], attested digest preserved
    assert params["fsync_stall_ms"]["status"] == "bound"
    assert params["fsync_stall_ms"]["source_kind"] == "laplace_calibrated"
    assert params["fsync_stall_ms"]["source_digest"] == VALID_DIGEST_A
    assert params["fsync_stall_ms"]["value"] == pytest.approx(4.0)
    assert params["fsync_stall_ms"]["range"] == pytest.approx([2.0, 65.0])

    # Quantile-suffixed slot binds exact p99
    assert params["fsync_stall_p99_ms"]["status"] == "bound"
    assert params["fsync_stall_p99_ms"]["source_kind"] == "laplace_calibrated"
    assert params["fsync_stall_p99_ms"]["value"] == pytest.approx(65.0)
    assert params["fsync_stall_p99_ms"]["source_digest"] == VALID_DIGEST_A

    # Lock histogram derived strictly from bucket CDF counts (50/100 at 10us, 95/100 at 40us, 99/100 at 120us)
    assert params["lock_hold_us"]["status"] == "bound"
    assert params["lock_hold_us"]["source_kind"] == "laplace_calibrated"
    assert kernel_v1.is_valid_sha256_digest(params["lock_hold_us"]["source_digest"])
    assert params["lock_hold_us"]["value"] == pytest.approx(10.0)
    assert params["lock_hold_us"]["range"] == pytest.approx([10.0, 120.0])

    # DMA histogram converted deterministically from us -> ns (15us -> 15000ns, 90us -> 90000ns)
    assert params["dma_stall_ns"]["status"] == "bound"
    assert params["dma_stall_ns"]["source_kind"] == "laplace_calibrated"
    assert params["dma_stall_ns"]["source_digest"] == VALID_DIGEST_B
    assert params["dma_stall_ns"]["value"] == pytest.approx(15_000.0)
    assert params["dma_stall_ns"]["range"] == pytest.approx([15_000.0, 90_000.0])

    # Existing ast_extracted slots remain intact
    assert params["fsync_period_ns"]["source_kind"] == "ast_extracted"
    assert params["fsync_period_ns"]["value"] == 25_000_000

    # Unmapped slot MUST remain strictly unbound (ZERO GUESSING!)
    assert params["lease_timeout_ms"]["status"] == "unbound"
    assert params["lease_timeout_ms"]["source_kind"] == "unbound"
    assert params["lease_timeout_ms"]["value"] is None
    assert meta["provenance_status"] == "needs_parameters"
    assert meta["unbound_parameters"] == ["lease_timeout_ms"]

    # Sweeping model with unmapped unbound slot halts cleanly with needs_parameters
    sweep_res = laplace_seam.sweep_des_for_laplace_timeline(calibrated)
    assert sweep_res["status"] == "needs_parameters"
    assert sweep_res["approved"] is False
    assert sweep_res["missing_parameters"] == ["lease_timeout_ms"]
    assert sweep_res["trajectories_executed"] == 0
    assert sweep_res["laplace_timeline"] is None


def test_calibrate_rejects_invalid_mode_digest_and_non_monotonic_histograms() -> None:
    non_des = _des_storage_template(bind_lease_timeout=True)
    non_des["mode"] = "discrete_step"
    with pytest.raises(ChoraError) as exc_mode:
        laplace_seam.calibrate_des_model_from_laplace_histograms(non_des, _sample_laplace_histograms())
    assert exc_mode.value.code == "laplace.mode"

    bad_digest_hist = _sample_laplace_histograms()
    bad_digest_hist["histograms"]["fsync_stall_ms"]["source_digest"] = "sha256:nothex"
    with pytest.raises(ChoraError) as exc_dig:
        laplace_seam.calibrate_des_model_from_laplace_histograms(_des_storage_template(), bad_digest_hist)
    assert exc_dig.value.code == "laplace.digest_invalid"

    bad_order_hist = {"fsync_stall_ms": {"p50": 50.0, "p95": 10.0, "p99": 80.0}}
    with pytest.raises(ChoraError) as exc_ord:
        laplace_seam.calibrate_des_model_from_laplace_histograms(_des_storage_template(), bad_order_hist)
    assert exc_ord.value.code == "laplace.histogram_invalid"


# ---------------------------------------------------------------------------
# 3. Deterministic DES Sweep -> laplace.schedule-v1 Timeline Export
# ---------------------------------------------------------------------------


def test_deterministic_des_sweep_lowers_violating_witness_to_laplace_timeline() -> None:
    calibrated = laplace_seam.calibrate_des_model_from_laplace_histograms(
        _des_storage_template(bind_lease_timeout=True, lease_timeout_ms=50.0),
        _sample_laplace_histograms(high_tail=True),
    )

    res1 = laplace_seam.sweep_des_for_laplace_timeline(calibrated)
    res2 = laplace_seam.sweep_des_for_laplace_timeline(calibrated)

    assert res1["status"] == "invariant_violated"
    assert res1["approved"] is False
    assert res1["violations_count"] > 0
    assert res1["trajectories_executed"] == 32

    witness = res1["witness"]
    assert witness is not None
    schema.check("chora.witness-v1", witness)
    assert witness["invariant_id"] == "inv_no_lease_split_brain"

    timeline = res1["laplace_timeline"]
    assert timeline is not None
    assert timeline["schema"] == "laplace.schedule-v1"
    assert timeline["importer"] == "import_chora_timeline"
    assert timeline["origin_witness_ref"] == f"chora.witness-v1://sha256:{witness['witness_sha256']}"
    assert timeline["master_seed"] == 20261226
    assert timeline["violated_invariant_id"] == "inv_no_lease_split_brain"
    assert len(timeline["events"]) >= 3

    # Verify concrete lowered Laplace events for fsync_stall, packet_drop, and lease_expire
    kinds = {ev["kind"] for ev in timeline["events"]}
    assert {"fsync_stall", "packet_drop", "lease_expire"}.issubset(kinds)

    fsync_ev = next(ev for ev in timeline["events"] if ev["kind"] == "fsync_stall")
    assert fsync_ev["syscall"] == "fsync"
    assert fsync_ev["action"] == "delay_ns"
    assert fsync_ev["delay_ns"] > 0

    pkt_ev = next(ev for ev in timeline["events"] if ev["kind"] == "packet_drop")
    assert pkt_ev["syscall"] == "sendto"
    assert pkt_ev["action"] == "drop_packet"
    assert pkt_ev["errno"] == "ECONNRESET"

    lease_ev = next(ev for ev in timeline["events"] if ev["kind"] == "lease_expire")
    assert lease_ev["action"] == "virtual_clock_warp"
    assert lease_ev["warp_ns"] == 50_000_000
    assert lease_ev["assert_invariant"] == "inv_no_lease_split_brain"

    # Timestamps and epochs are monotonically non-decreasing
    epochs = [ev["at_epoch"] for ev in timeline["events"]]
    times = [ev["at_time_ns"] for ev in timeline["events"]]
    assert epochs == sorted(epochs)
    assert times == sorted(times)

    # Bit-for-bit determinism across repeated sweeps
    assert res1["output_sha256"] == res2["output_sha256"]
    assert res1["witness"]["witness_sha256"] == res2["witness"]["witness_sha256"]
    assert res1["laplace_timeline"]["timeline_sha256"] == res2["laplace_timeline"]["timeline_sha256"]
    assert res1["laplace_timeline"]["events"] == res2["laplace_timeline"]["events"]


def test_safe_calibrated_des_sweep_returns_verified_envelope_and_no_timeline() -> None:
    calibrated = laplace_seam.calibrate_des_model_from_laplace_histograms(
        _des_storage_template(bind_lease_timeout=True, lease_timeout_ms=500.0),
        _sample_laplace_histograms(high_tail=False),
    )
    res = laplace_seam.sweep_des_for_laplace_timeline(calibrated)
    assert res["status"] == "verified_envelope"
    assert res["approved"] is True
    assert res["violations_count"] == 0
    assert res["witness"] is None
    assert res["laplace_timeline"] is None


# ---------------------------------------------------------------------------
# 4. End-to-End MCP Tools & HTTP /v2/laplace/* Routes + ADR-0014 Tracing
# ---------------------------------------------------------------------------


def test_mcp_tools_and_http_v2_routes_with_traceparent(tmp_path: Path) -> None:
    exporter = InMemorySpanExporter()
    app = make_http_app(tmp_path, exporter=exporter)
    template = _des_storage_template(bind_lease_timeout=True, lease_timeout_ms=50.0)
    histograms = _sample_laplace_histograms(high_tail=True)

    with _LiveHttpServer(app) as live:
        # 1. MCP tools over Streamable HTTP
        async def _run_mcp() -> tuple[dict[str, Any], dict[str, Any]]:
            async with streamable_http_client(live.mcp_url) as streams, ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                tool_names = [t.name for t in (await session.list_tools()).tools]
                assert "chora_calibrate_from_laplace" in tool_names
                assert "chora_des_sweep_for_laplace" in tool_names

                cal_raw = await session.call_tool(
                    "chora_calibrate_from_laplace",
                    {"model_uri": template, "histograms_uri": histograms},
                )
                cal_text = "".join(c.text for c in cal_raw.content if isinstance(c, TextContent))
                assert len(cal_text.encode("utf-8")) < LIMIT
                cal_doc = json.loads(cal_text)

                sweep_raw = await session.call_tool(
                    "chora_des_sweep_for_laplace",
                    {"model_uri": cal_doc["calibrated_model_uri"]},
                )
                sweep_text = "".join(c.text for c in sweep_raw.content if isinstance(c, TextContent))
                assert len(sweep_text.encode("utf-8")) < LIMIT
                sweep_doc = json.loads(sweep_text)
                return cal_doc, sweep_doc

        cal_mcp, sweep_mcp = anyio.run(_run_mcp)
        assert cal_mcp["ok"] is True
        assert cal_mcp["approved"] is True
        assert cal_mcp["status"] == "ok"
        assert "fsync_stall_ms" in cal_mcp["bound_parameters"]
        assert cal_mcp["unbound_parameters"] == []

        assert sweep_mcp["ok"] is True
        assert sweep_mcp["approved"] is False
        assert sweep_mcp["status"] == "invariant_violated"
        assert sweep_mcp["origin_witness_ref"].startswith("chora.witness-v1://sha256:")
        assert {"fsync_stall", "packet_drop", "lease_expire"}.issubset(set(sweep_mcp["event_kinds"]))

        spilled_timeline = json.loads(_stored(tmp_path, sweep_mcp["timeline_uri"]).read_text(encoding="utf-8"))
        assert spilled_timeline["schema"] == "laplace.schedule-v1"
        assert spilled_timeline["importer"] == "import_chora_timeline"
        assert spilled_timeline["master_seed"] == 20261226

        # 2. HTTP /v2/laplace/calibrate and /v2/laplace/des-sweep with W3C _meta.traceparent
        exporter.spans.clear()
        with httpx2.Client(base_url=live.base_url, timeout=15.0) as client:
            r_cal = client.post(
                "/v2/laplace/calibrate",
                json={
                    "_meta": {"traceparent": PARENT_TRACEPARENT},
                    "model": template,
                    "histograms": histograms,
                },
            )
            assert r_cal.status_code == 200
            assert len(r_cal.content) < LIMIT
            assert PARENT_TRACE_ID in r_cal.headers.get("traceparent", "")
            cal_http = r_cal.json()
            assert cal_http["ok"] is True
            assert cal_http["calibrated_model_sha256"] == cal_mcp["calibrated_model_sha256"]

            r_sweep = client.post(
                "/v2/laplace/des-sweep",
                json={
                    "_meta": {"traceparent": PARENT_TRACEPARENT},
                    "model_uri": cal_http["calibrated_model_uri"],
                },
            )
            assert r_sweep.status_code == 200
            assert len(r_sweep.content) < LIMIT
            assert PARENT_TRACE_ID in r_sweep.headers.get("traceparent", "")
            sweep_http = r_sweep.json()
            assert sweep_http["status"] == "invariant_violated"
            assert sweep_http["timeline_sha256"] == sweep_mcp["timeline_sha256"]

            # Invalid HTTP payload fails closed with 422
            r_bad = client.post(
                "/v2/laplace/calibrate",
                json={"_meta": {"traceparent": PARENT_TRACEPARENT}, "model": template},
            )
            assert r_bad.status_code == 422
            assert r_bad.json()["error"] == "request.invalid"

        # Verify ADR-0014 zero-content spans propagated PARENT_TRACE_ID
        v2_spans = [s for s in exporter.spans if s.name.startswith("http/post chora/chora_")]
        assert len(v2_spans) == 3
        for sp in v2_spans:
            assert sp.trace_id == PARENT_TRACE_ID
            assert not (set(sp.attributes.keys()) & FORBIDDEN_CONTENT_ATTRIBUTES)


# ---------------------------------------------------------------------------
# 5. Pure-Core Firewall Verification
# ---------------------------------------------------------------------------


def test_pure_core_firewall_zero_violations() -> None:
    assert kernel_v1.check_pure_core_firewall(REPO_ROOT) == []
