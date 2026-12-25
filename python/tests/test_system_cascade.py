"""Tests for ADR-0015 BASANOS-248 distributed system cascade sweeps.

Covers:
1. chora-system.template.json and chora-market.template.json support.
2. Strict parameter completeness (needs-parameters + template emission; zero silent defaults).
3. Strict zero-source isolation (fail-closed ZeroSourceViolation on raw source code / files / snippets).
4. Metastable retry storm, queue collapse, lease cascade, and heavy_solver lock convoy detection.
5. Lead vs. Reproduced contract (kind="model_result", reproduced=False until verified real-target receipt).
6. Python API, CLI, and chora-mcp tool exposure with ADR-0014 tracing intact.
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

from chora import cli, model, sweep
from chora.bridges import audit_econ, system_cascade
from chora.canonical import dumps, loads, sha256
from chora.errors import ChoraError, ZeroSourceViolation
from chora.mcp.server import make_http_app
from chora.mcp.tracing import FORBIDDEN_CONTENT_ATTRIBUTES, InMemorySpanExporter
from chora.workspace import LIMIT

EXAMPLES = Path(__file__).parents[2] / "examples"
HEALTHY = loads((EXAMPLES / "systems/healthy_service.json").read_text(encoding="utf-8"))
STORM = loads((EXAMPLES / "systems/metastable_retry_storm.json").read_text(encoding="utf-8"))
SYSTEM_TEMPLATE_FILE = EXAMPLES / "systems/chora-system.template.json"
MARKET_TEMPLATE_FILE = EXAMPLES / "markets/chora-market.template.json"

PARENT_TRACE_ID = "4bf92f3577b34da6a3ce929d0e0e4736"
PARENT_SPAN_ID = "00f067aa0ba902b7"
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


def _valid_receipt(finding: dict[str, Any]) -> dict[str, Any]:
    spec = finding["reproduction_spec"]
    assert spec is not None
    return {
        "schema": "basanos.target-repro-receipt-v1",
        "target_executed": True,
        "mocked": False,
        "reproduced": True,
        "spec_sha256": spec["spec_sha256"],
        "failure": finding["failure"],
        "receipt_sha256": sha256(b"real-target-execution-log"),
    }


def test_templates_ship_alongside_market_template(tmp_path: Path) -> None:
    sys_tpl = sweep.system_template()
    mkt_tpl = sweep.market_template()
    assert sys_tpl["schema"] == "chora.system-v1"
    assert sys_tpl["template_status"] == "needs-parameters"
    assert "retry.backoff_multiplier" in sys_tpl["missing_parameters"]
    assert "queue.capacity" in sys_tpl["missing_parameters"]
    assert "lease.ttl_seconds" in sys_tpl["missing_parameters"]
    assert "pool.size" in sys_tpl["missing_parameters"]
    assert sys_tpl["retry"]["backoff_multiplier"] is None

    assert mkt_tpl["schema"] == "chora.market-v1"
    assert mkt_tpl["template_status"] == "needs-parameters"
    assert "oracle.heartbeat_blocks" in mkt_tpl["missing_parameters"]
    assert mkt_tpl == audit_econ.template()

    assert loads(SYSTEM_TEMPLATE_FILE.read_text(encoding="utf-8")) == sys_tpl
    assert loads(MARKET_TEMPLATE_FILE.read_text(encoding="utf-8")) == mkt_tpl

    written_sys = sweep.write_system_template(tmp_path)
    written_mkt = sweep.write_market_template(tmp_path)
    assert written_sys.name == "chora-system.template.json"
    assert written_mkt.name == "chora-market.template.json"
    assert loads(written_sys.read_text(encoding="utf-8")) == sys_tpl
    assert loads(written_mkt.read_text(encoding="utf-8")) == mkt_tpl


def test_sabotage_missing_retry_backoff_constant_emits_template_and_stops(tmp_path: Path) -> None:
    """BASANOS-248 sabotage gate: missing 1 retry-backoff constant -> needs-parameters + template written."""
    broken = copy.deepcopy(STORM)
    del broken["retry"]["backoff_multiplier"]

    finding, run = sweep.sweep_system(broken, tmp_path / "out", runs=20)
    assert run is None
    assert finding["status"] == "needs-parameters"
    assert finding["kind"] == "model_result"
    assert finding["reproduced"] is False
    assert finding["approved"] is False
    assert finding["missing_parameters"] == ["retry.backoff_multiplier"]
    assert finding["reproduction_spec"] is None

    template_path = tmp_path / "out" / "chora-system.template.json"
    assert template_path.is_file()
    assert Path(finding["template_path"]) == template_path

    emitted = loads(template_path.read_text(encoding="utf-8"))
    assert emitted["schema"] == "chora.system-v1"
    assert emitted["template_status"] == "needs-parameters"
    assert emitted["missing_parameters"] == ["retry.backoff_multiplier"]
    assert emitted["retry"]["backoff_multiplier"] is None
    # Preserves already-extracted constants without guessing the missing one
    assert emitted["queue"]["capacity"] == STORM["queue"]["capacity"]
    assert emitted["lease"]["ttl_seconds"] == STORM["lease"]["ttl_seconds"]
    assert emitted["pool"]["size"] == STORM["pool"]["size"]

    # Re-submitting the emitted template unmodified MUST still stop with needs-parameters
    again, run_again = sweep.sweep_system(emitted, tmp_path / "out_again", runs=20)
    assert run_again is None
    assert again["status"] == "needs-parameters"
    assert again["missing_parameters"] == ["retry.backoff_multiplier"]

    # Filling in the missing constant allows the sweep to execute cleanly
    emitted["retry"]["backoff_multiplier"] = 1.0
    fixed, fixed_run = sweep.sweep_system(emitted, tmp_path / "out_fixed", runs=20)
    assert fixed_run is not None
    assert fixed["status"] == "model_result"
    assert fixed["failure"] == "RETRY_STORM"


@pytest.mark.parametrize(
    "remove_path",
    [
        ("queue", "capacity"),
        ("lease", "ttl_seconds"),
        ("pool", "size"),
        ("rate_limiter", "requests_per_second"),
        ("lock", "contention_share"),
    ],
)
def test_missing_any_required_constant_triggers_needs_parameters(tmp_path: Path, remove_path: tuple[str, str]) -> None:
    partial = copy.deepcopy(HEALTHY)
    section, key = remove_path
    del partial[section][key]
    expected_key = f"{section}.{key}"

    finding, run = sweep.sweep_system(partial, tmp_path / f"{section}_{key}", runs=10)
    assert run is None
    assert finding["status"] == "needs-parameters"
    assert finding["missing_parameters"] == [expected_key]
    assert (tmp_path / f"{section}_{key}" / "chora-system.template.json").is_file()

    with pytest.raises(ChoraError) as exc:
        system_cascade.to_model(partial)
    assert exc.value.code == "system.missing"
    assert expected_key in exc.value.detail


@pytest.mark.parametrize(
    "poisoned_payload",
    [
        {**HEALTHY, "source_code": "pub fn dispatch(req: Request) -> Result<()> { Ok(()) }"},
        {**HEALTHY, "files": {"src/worker.rs": "fn retry_loop() {}"}},
        {**HEALTHY, "name": "service in src/worker.py"},
        {**HEALTHY, "name": "contracts/Vault.sol"},
        {**HEALTHY, "name": "def run_worker(x):\n    return x"},
        {**HEALTHY, "name": "pragma solidity ^0.8.20; contract Foo {}"},
        {**HEALTHY, "name": "```rust\nfn main() {}\n```"},
        {"schema": "chora.system-v1", "source_code": "import os\ndef f(): pass"},  # fails zero-source BEFORE needs-parameters
    ],
)
def test_sabotage_zero_source_isolation_rejects_raw_source_fail_closed(tmp_path: Path, poisoned_payload: dict[str, Any]) -> None:
    """BASANOS-248 sabotage gate: raw source code / files / .rs/.py/.sol snippets rejected fail-closed."""
    out_dir = tmp_path / "rejected"
    with pytest.raises(ZeroSourceViolation) as exc:
        sweep.sweep_system(poisoned_payload, out_dir, runs=10)
    assert exc.value.code == "zero_source.violation"
    assert not (out_dir / "chora-system.template.json").exists()
    assert not (out_dir / "finding.json").exists()


def test_healthy_service_passes_and_conserves_requests(tmp_path: Path) -> None:
    report = model.validate(system_cascade.to_model(HEALTHY))
    assert report["start"]["status"] == "OK"
    assert report["warnings"] == []

    finding, run = sweep.sweep_system(HEALTHY, tmp_path / "healthy", runs=40)
    assert run is not None
    assert finding["status"] == "none"
    assert finding["kind"] == "model_result"
    assert finding["reproduced"] is False
    assert finding["approved"] is True
    assert finding["breaches"] == 0
    assert finding["reproduction_spec"] is None

    # Verify whole-number conservation across the ledger
    session = model.session(system_cascade.to_model(HEALTHY), seed=3)
    assert session.forward(HEALTHY["horizon_seconds"])["status"] == "OK"
    stocks = [session.value(name) for name in ("queue", "retrying", "done", "dropped")]
    assert all(v == int(v) >= 0 for v in stocks)
    assert session.value("done") > 0


def test_sabotage_metastable_retry_storm_and_coupled_cascades(tmp_path: Path) -> None:
    """BASANOS-248 sabotage gate: metastable retry storm detected on coupled queue/retry/lease/lock parameters."""
    finding, run = sweep.sweep_system(STORM, tmp_path / "storm", runs=40)
    assert run is not None
    assert finding["status"] == "model_result"
    assert finding["kind"] == "model_result"
    assert finding["reproduced"] is False
    assert finding["approved"] is False
    assert finding["failure"] == "RETRY_STORM"
    assert finding["breaches"] == 40
    assert finding["second"] >= int(STORM["queue"]["burst_at_second"])
    assert any(p in finding["prevented_by"] for p in ("burst", "lock_contention", "max_attempts"))

    spec = finding["reproduction_spec"]
    assert spec is not None
    assert spec["schema"] == "chora.system-repro-spec-v1"
    assert spec["failure"] == "RETRY_STORM"
    assert spec["verification_contract"]["lead_only_until_reproduced"] is True
    assert spec["verification_contract"]["zero_source_isolated"] is True
    assert len(spec["spec_sha256"]) == 64

    # Deterministic across independent sweeps
    finding2, _ = sweep.sweep_system(STORM, tmp_path / "storm2", runs=40)
    assert finding2["reproduction_spec"]["spec_sha256"] == spec["spec_sha256"]
    assert finding2["receipt_sha256"] == finding["receipt_sha256"]

    # Queue collapse detection
    q_collapse = copy.deepcopy(STORM)
    q_collapse["queue"]["capacity"] = 8
    q_collapse["limits"]["queue_overflow_count"] = 2
    q_collapse["limits"]["retry_share"] = 1.0
    f_q, _ = sweep.sweep_system(q_collapse, tmp_path / "q_collapse", runs=15)
    assert f_q["status"] == "model_result"
    assert f_q["failure"] == "QUEUE_COLLAPSE"

    # Lease cascade detection
    l_cascade = copy.deepcopy(STORM)
    l_cascade["limits"]["lease_expiry_count"] = 2
    l_cascade["limits"]["retry_share"] = 1.0
    f_l, _ = sweep.sweep_system(l_cascade, tmp_path / "l_cascade", runs=15)
    assert f_l["status"] == "model_result"
    assert f_l["failure"] == "LEASE_CASCADE"

    # heavy_solver lock convoy detection
    convoy = copy.deepcopy(STORM)
    convoy["limits"]["lock_convoy_seconds"] = 3
    convoy["limits"]["retry_share"] = 1.0
    f_c, _ = sweep.sweep_system(convoy, tmp_path / "convoy", runs=15)
    assert f_c["status"] == "model_result"
    assert f_c["failure"] == "LOCK_CONVOY"


def test_sabotage_lead_vs_reproduced_contract(tmp_path: Path) -> None:
    """BASANOS-248 sabotage gate: model_result stays lead until verified against real target receipt."""
    lead, _ = sweep.sweep_system(STORM, tmp_path / "lead", runs=20)
    assert lead["status"] == "model_result"
    assert lead["kind"] == "model_result"
    assert lead["reproduced"] is False
    valid = _valid_receipt(lead)

    # Every invalid / unverified / mocked / mismatched receipt MUST keep reproduced=False
    bad_receipts = [
        valid | {"target_executed": False},
        valid | {"mocked": True},
        valid | {"reproduced": False},
        valid | {"spec_sha256": "0" * 64},
        valid | {"failure": "QUEUE_COLLAPSE"},
        valid | {"receipt_sha256": "not-a-sha256"},
    ]
    for bad in bad_receipts:
        checked = sweep.verify_system_reproduction(lead, bad)
        assert checked["status"] == "model_result"
        assert checked["kind"] == "model_result"
        assert checked["reproduced"] is False
        assert checked["reproduction_receipt"] is None

    # Raw source code in an execution receipt fails closed
    with pytest.raises(ZeroSourceViolation):
        sweep.verify_system_reproduction(lead, valid | {"source_code": "fn exploit() {}"})

    # ONLY a valid real target execution receipt promotes reproduced=True
    verified = sweep.verify_system_reproduction(lead, valid)
    assert verified["status"] == "reproduced"
    assert verified["kind"] == "model_result"
    assert verified["reproduced"] is True
    assert verified["reproduction_receipt"] == valid

    # Also works end-to-end when passed directly to sweep_system
    direct, _ = sweep.sweep_system(STORM, tmp_path / "direct", execution_receipt=valid, runs=20)
    assert direct["status"] == "reproduced"
    assert direct["kind"] == "model_result"
    assert direct["reproduced"] is True


def test_mcp_chora_sweep_system_and_adr_0014_tracing(tmp_path: Path) -> None:
    """MCP exposure over real Streamable HTTP with ADR-0014 W3C traceparent and OBS-INV-01/02 intact."""
    ws = tmp_path / "ws"
    ws.mkdir()
    (ws / "systems").mkdir()
    (ws / "systems" / "healthy.json").write_text(dumps(HEALTHY), encoding="utf-8")
    (ws / "systems" / "storm.json").write_text(dumps(STORM), encoding="utf-8")
    missing_one = copy.deepcopy(STORM)
    del missing_one["retry"]["backoff_multiplier"]
    (ws / "systems" / "missing_backoff.json").write_text(dumps(missing_one), encoding="utf-8")

    exporter = InMemorySpanExporter()
    app = make_http_app(ws, exporter=exporter, custody_class="engagement_airgap")

    async def script(url: str) -> None:
        async with streamable_http_client(url) as streams, ClientSession(streams[0], streams[1]) as session:
            await session.initialize()
            tool_names = [t.name for t in (await session.list_tools()).tools]
            assert "chora_sweep_system" in tool_names

            # 1. Missing parameter -> needs-parameters + chora-system.template.json written in workspace
            res_missing = await session.call_tool(
                "chora_sweep_system",
                {"system_uri": "systems/missing_backoff.json", "runs": 15},
                meta=_meta({"traceparent": PARENT_TRACEPARENT, "tracestate": "basanos=p6"}),
            )
            assert not res_missing.is_error
            text_missing = _text_of(res_missing.content)
            assert len(text_missing.encode()) < LIMIT
            data_missing = json.loads(text_missing)
            assert data_missing["status"] == "needs-parameters"
            assert data_missing["kind"] == "model_result"
            assert data_missing["reproduced"] is False
            assert data_missing["approved"] is False
            assert data_missing["missing_parameters"] == ["retry.backoff_multiplier"]
            assert data_missing["template"] == "chora-system.template.json"
            tpl_on_disk = loads((ws / "chora-system.template.json").read_text(encoding="utf-8"))
            assert tpl_on_disk["missing_parameters"] == ["retry.backoff_multiplier"]
            assert tpl_on_disk["retry"]["backoff_multiplier"] is None
            # W3C traceparent propagated back in _meta
            assert res_missing.meta is not None
            assert str(res_missing.meta.get("traceparent", "")).startswith(f"00-{PARENT_TRACE_ID}-")

            # 2. Raw source code rejected fail-closed with ZeroSourceViolation (isError=True)
            raw_rust_snippet = 'pub fn canary_retry_handler() { panic!("CANARY_SOURCE_STRING_999"); }'
            res_poison = await session.call_tool(
                "chora_sweep_system",
                {"system_uri": {**HEALTHY, "source_code": raw_rust_snippet}, "runs": 10},
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert res_poison.is_error
            data_poison = json.loads(_text_of(res_poison.content))
            assert data_poison["ok"] is False
            assert data_poison["approved"] is False
            assert data_poison["error"] == "zero_source.violation"

            # 3. Metastable retry storm -> model_result lead (reproduced=False) + reproduction_spec artifact
            res_storm = await session.call_tool(
                "chora_sweep_system",
                {"system_uri": "systems/storm.json", "runs": 20},
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert not res_storm.is_error
            text_storm = _text_of(res_storm.content)
            assert len(text_storm.encode()) < LIMIT
            data_storm = json.loads(text_storm)
            assert data_storm["ok"] is True
            assert data_storm["approved"] is False
            assert data_storm["status"] == "model_result"
            assert data_storm["kind"] == "model_result"
            assert data_storm["reproduced"] is False
            assert data_storm["failure"] == "RETRY_STORM"
            assert len(data_storm["spec_sha256"]) == 64
            assert data_storm["reproduction_spec"].startswith("artifact://")
            assert "card" in data_storm

            # 4. Re-run with real target execution receipt -> reproduced=True
            receipt = {
                "target_executed": True,
                "mocked": False,
                "reproduced": True,
                "spec_sha256": data_storm["spec_sha256"],
                "failure": data_storm["failure"],
                "receipt_sha256": sha256(b"verified-target-run"),
            }
            res_repro = await session.call_tool(
                "chora_sweep_system",
                {"system_uri": "systems/storm.json", "runs": 20, "execution_receipt": receipt},
                meta=_meta({"traceparent": PARENT_TRACEPARENT}),
            )
            assert not res_repro.is_error
            data_repro = json.loads(_text_of(res_repro.content))
            assert data_repro["status"] == "reproduced"
            assert data_repro["kind"] == "model_result"
            assert data_repro["reproduced"] is True

            # 5. chora_validate_model and chora_run_sweep also accept chora.system-v1
            res_val = await session.call_tool("chora_validate_model", {"model_uri": "systems/healthy.json"})
            assert not res_val.is_error
            assert json.loads(_text_of(res_val.content))["approved"] is True

            res_generic = await session.call_tool("chora_run_sweep", {"model_uri": "systems/healthy.json"})
            assert not res_generic.is_error
            assert json.loads(_text_of(res_generic.content))["approved"] is True

    with _LiveHttpServer(app) as srv:
        anyio.run(script, srv.url)

    # Verify ADR-0014 tracing spans for chora_sweep_system
    sweep_spans = [s for s in exporter.spans if s.name == "tools/call chora/chora_sweep_system"]
    assert len(sweep_spans) == 4
    outcomes = [s.attributes["mcp.tool.outcome"] for s in sweep_spans]
    assert outcomes == ["ok", "tool_error", "ok", "ok"]
    for span in sweep_spans:
        assert span.trace_id == PARENT_TRACE_ID
        assert span.parent_span_id == PARENT_SPAN_ID
        assert span.custody_class == "engagement_airgap"
        assert span.is_local_only is True
        assert not (set(span.attributes) & FORBIDDEN_CONTENT_ATTRIBUTES)
        serialized = json.dumps(span.to_dict())
        assert "CANARY_SOURCE_STRING_999" not in serialized
        assert "canary_retry_handler" not in serialized


def test_cli_sweep_system(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    missing = copy.deepcopy(STORM)
    del missing["retry"]["backoff_multiplier"]
    missing_file = tmp_path / "missing.json"
    missing_file.write_text(dumps(missing), encoding="utf-8")

    # Missing parameter -> exit 1 + template emitted
    assert cli.main(["sweep-system", str(missing_file), "--out", str(tmp_path / "out_missing"), "--runs", "15"]) == 1
    out_missing = json.loads(capsys.readouterr().out)
    assert out_missing["status"] == "needs-parameters"
    assert (tmp_path / "out_missing/chora-system.template.json").is_file()

    # Raw source code -> exit 2 + zero_source.violation
    poison_file = tmp_path / "poison.json"
    poison_file.write_text(dumps({**HEALTHY, "source_code": "fn main() {}"}), encoding="utf-8")
    assert cli.main(["sweep-system", str(poison_file), "--out", str(tmp_path / "out_poison"), "--runs", "10"]) == 2
    assert "zero_source.violation" in capsys.readouterr().err

    # Healthy -> exit 0
    assert cli.main(["sweep-system", str(EXAMPLES / "systems/healthy_service.json"), "--out", str(tmp_path / "out_ok"), "--runs", "15"]) == 0
    assert json.loads(capsys.readouterr().out)["status"] == "none"

    # Storm -> exit 1 (model_result lead), then reproduced with receipt
    assert cli.main(["sweep-system", str(EXAMPLES / "systems/metastable_retry_storm.json"), "--out", str(tmp_path / "out_storm"), "--runs", "15"]) == 1
    lead = json.loads(capsys.readouterr().out)
    assert lead["status"] == "model_result" and lead["reproduced"] is False

    receipt_file = tmp_path / "receipt.json"
    receipt_file.write_text(dumps(_valid_receipt(lead)), encoding="utf-8")
    assert cli.main(["sweep-system", str(EXAMPLES / "systems/metastable_retry_storm.json"), "--out", str(tmp_path / "out_repro"), "--receipt", str(receipt_file), "--runs", "15"]) == 1
    repro = json.loads(capsys.readouterr().out)
    assert repro["status"] == "reproduced" and repro["reproduced"] is True
