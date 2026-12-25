"""ADR-0014 MCP W3C traceparent extraction, outcome classification, and OBS-INV-01/02 tests."""

from __future__ import annotations

import json
import re
import socket
import stat
import threading
import time
from collections.abc import Sequence
from pathlib import Path
from typing import Any, Self, cast

import anyio
import httpx2
import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import pytest
import uvicorn
from mcp.client.session import ClientSession
from mcp.client.streamable_http import streamable_http_client
from mcp.types import TextContent
from mcp_types import RequestParamsMeta

from chora import table
from chora.mcp.server import make_http_app
from chora.mcp.tracing import (
    ALLOWED_ATTRIBUTES,
    DEFAULT_CUSTODY_CLASS,
    FORBIDDEN_CONTENT_ATTRIBUTES,
    LOCAL_ONLY_CUSTODY,
    OUTCOMES,
    REMOTE_ALLOWED_CUSTODY,
    CustodyRoutingExporter,
    InMemorySpanExporter,
    LocalParquetSpanExporter,
    McpTracingMiddleware,
    OtlpHttpSpanExporter,
    SpanRecord,
    build_default_exporter,
    classify_outcome,
    extract_trace_context,
    format_span_name,
    parse_traceparent,
    resolve_custody_class,
    sanitize_attributes,
    start_child_context,
)

EXAMPLES = Path(__file__).parents[2] / "examples"
PARENT_TRACE_ID = "4bf92f3577b34da6a3ce929d0e0e4736"
PARENT_SPAN_ID = "00f067aa0ba902b7"
PARENT_TRACEPARENT = f"00-{PARENT_TRACE_ID}-{PARENT_SPAN_ID}-01"
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")


def _meta(data: dict[str, Any]) -> RequestParamsMeta:
    return cast(RequestParamsMeta, data)


def _text_of(content: Sequence[Any]) -> str:
    return "".join(block.text for block in content if isinstance(block, TextContent))


def _free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def _make_workspace(tmp_path: Path) -> Path:
    ws = tmp_path / "ws"
    ws.mkdir()
    (ws / "models").mkdir()
    (ws / "models" / "coupled_tanks.json").write_bytes((EXAMPLES / "models" / "coupled_tanks.json").read_bytes())
    edges = pa.table(
        {
            "source": ["a", "b", "c", "a"],
            "target": ["b", "c", "a", "c"],
            "weight": np.array([1.0, 1.0, 1.0, 1.0], dtype=np.float64),
        }
    )
    table.write(ws / "edges.arrow", edges)
    return ws


class _LiveHttpServer:
    """In-process Uvicorn server wrapping ``make_http_app`` for real MCP HTTP tests."""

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


def test_w3c_traceparent_parsing_and_fallback() -> None:
    parsed = parse_traceparent(PARENT_TRACEPARENT)
    assert parsed is not None
    assert parsed.trace_id == PARENT_TRACE_ID
    assert parsed.span_id == PARENT_SPAN_ID
    assert parsed.trace_flags == "01"
    assert parsed.sampled is True

    for invalid in (
        None,
        123,
        "",
        "not-a-traceparent",
        f"ff-{PARENT_TRACE_ID}-{PARENT_SPAN_ID}-01",
        f"00-{'0' * 32}-{PARENT_SPAN_ID}-01",
        f"00-{PARENT_TRACE_ID}-{'0' * 16}-01",
        f"00-{PARENT_TRACE_ID.upper()}-{PARENT_SPAN_ID}-01",
        f"00-{PARENT_TRACE_ID}-{PARENT_SPAN_ID}-01-extra",
    ):
        assert parse_traceparent(invalid) is None, invalid

    # params._meta takes precedence over HTTP header fallback
    other_tp = "00-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-bbbbbbbbbbbbbbbb-01"
    from_meta = extract_trace_context(
        {"_meta": {"traceparent": PARENT_TRACEPARENT, "tracestate": "praxis=step1"}},
        headers={"traceparent": other_tp, "tracestate": "other=1"},
    )
    assert from_meta is not None
    assert from_meta.trace_id == PARENT_TRACE_ID
    assert from_meta.span_id == PARENT_SPAN_ID
    assert from_meta.tracestate == "praxis=step1"

    # HTTP header fallback works for both Mapping and ASGI raw header tuples
    from_hdr_map = extract_trace_context(
        {"name": "personalized_pagerank"},
        headers={"Traceparent": other_tp, "TraceState": "techne=turn3"},
    )
    assert from_hdr_map is not None
    assert from_hdr_map.trace_id == "a" * 32
    assert from_hdr_map.span_id == "b" * 16
    assert from_hdr_map.tracestate == "techne=turn3"

    from_asgi_hdrs = extract_trace_context(
        {"_meta": {"traceparent": "malformed"}},
        headers=[(b"traceparent", other_tp.encode("ascii")), (b"tracestate", b"chora=1")],
    )
    assert from_asgi_hdrs is not None
    assert from_asgi_hdrs.trace_id == "a" * 32
    assert from_asgi_hdrs.span_id == "b" * 16
    assert from_asgi_hdrs.tracestate == "chora=1"

    # Root trace creation when absent
    root, parent_id = start_child_context(None)
    assert parent_id is None
    assert parse_traceparent(root.traceparent) is not None


def test_mcp_meta_traceparent_creates_child_span_and_returns_trace_meta(tmp_path: Path) -> None:
    ws = _make_workspace(tmp_path)
    exporter = InMemorySpanExporter()
    app = make_http_app(ws, exporter=exporter, custody_class="public_reference")

    with _LiveHttpServer(app) as srv:

        async def run() -> None:
            async with streamable_http_client(srv.url) as streams, ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                exporter.clear()

                res = await session.call_tool(
                    "personalized_pagerank",
                    {"arrow_edges_uri": "edges.arrow", "seed_weights": {"a": 1.0}, "include_viewport": False},
                    meta=_meta(
                        {
                            "traceparent": PARENT_TRACEPARENT,
                            "tracestate": "praxis=node_ppr",
                            "aristoteles.custody.class": "public_reference",
                            "aristoteles.praxis.process_id": "proc_01JFX9",
                            "aristoteles.praxis.node_id": "r2_graph_ppr",
                            "aristoteles.praxis.attempt_id": 2,
                        }
                    ),
                )
                assert res.is_error is False
                payload = json.loads(_text_of(res.content))
                assert payload["ok"] is True

                # Server returns trace context metadata cleanly on MCP result._meta
                assert res.meta is not None
                child_tp = parse_traceparent(res.meta.get("traceparent"))
                assert child_tp is not None
                assert child_tp.trace_id == PARENT_TRACE_ID
                assert child_tp.span_id != PARENT_SPAN_ID
                assert res.meta.get("tracestate") == "praxis=node_ppr"

                tool_spans = [s for s in exporter.spans if s.name == "tools/call chora/personalized_pagerank"]
                assert len(tool_spans) == 1
                span = tool_spans[0]
                assert span.trace_id == PARENT_TRACE_ID
                assert span.parent_span_id == PARENT_SPAN_ID
                assert span.span_id == child_tp.span_id
                assert span.status == "OK"
                assert span.attributes["mcp.method.name"] == "tools/call"
                assert span.attributes["gen_ai.operation.name"] == "execute_tool"
                assert span.attributes["gen_ai.tool.name"] == "chora/personalized_pagerank"
                assert span.attributes["mcp.tool.outcome"] == "ok"
                assert span.attributes["aristoteles.custody.class"] == "public_reference"
                assert span.attributes["aristoteles.praxis.process_id"] == "proc_01JFX9"
                assert span.attributes["aristoteles.praxis.node_id"] == "r2_graph_ppr"
                assert span.attributes["aristoteles.praxis.attempt_id"] == 2
                assert SHA256_RE.fullmatch(str(span.attributes["aristoteles.artifact.sha256"]))

        anyio.run(run)


def test_http_traceparent_header_fallback_over_mcp(tmp_path: Path) -> None:
    ws = _make_workspace(tmp_path)
    exporter = InMemorySpanExporter()
    app = make_http_app(ws, exporter=exporter)

    with _LiveHttpServer(app) as srv:
        headers = {
            "Content-Type": "application/json",
            "Accept": "application/json, text/event-stream",
            "traceparent": PARENT_TRACEPARENT,
            "tracestate": "gateway=edge1",
        }
        init_body = {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "protocolVersion": "2025-11-25",
                "capabilities": {},
                "clientInfo": {"name": "trace-test", "version": "1.0"},
            },
        }
        resp = httpx2.post(srv.url, json=init_body, headers=headers, timeout=10.0)
        assert resp.status_code == 200
        init_spans = [s for s in exporter.spans if s.name == "initialize"]
        assert len(init_spans) == 1
        span = init_spans[0]
        assert span.trace_id == PARENT_TRACE_ID
        assert span.parent_span_id == PARENT_SPAN_ID
        assert span.attributes["mcp.tool.outcome"] == "ok"


def test_outcome_classification_ok_tool_error_abstain_and_protocol_error(tmp_path: Path) -> None:
    ws = _make_workspace(tmp_path)
    tokens_path = tmp_path / "tokens.json"
    use_token = "u" * 40
    read_token = "r" * 40
    tokens_path.write_text(
        json.dumps(
            {
                use_token: {"client_id": "techne", "scopes": ["chora:use"]},
                read_token: {"client_id": "noesis", "scopes": ["chora:read"]},
            }
        ),
        encoding="utf-8",
    )
    tokens_path.chmod(0o600)

    exporter = InMemorySpanExporter()
    app = make_http_app(ws, tokens=tokens_path, exporter=exporter)

    with _LiveHttpServer(app) as srv:
        base_headers = {
            "Content-Type": "application/json",
            "Accept": "application/json, text/event-stream",
        }

        # 1. protocol_error: HTTP 401 (unauthenticated) with _meta.traceparent
        r401 = httpx2.post(
            srv.url,
            json={
                "jsonrpc": "2.0",
                "id": 10,
                "method": "tools/call",
                "params": {
                    "name": "personalized_pagerank",
                    "arguments": {},
                    "_meta": {"traceparent": PARENT_TRACEPARENT},
                },
            },
            headers=base_headers,
            timeout=10.0,
        )
        assert r401.status_code == 401
        assert len(exporter.spans) == 1
        s401 = exporter.spans[-1]
        assert s401.name == "tools/call chora/personalized_pagerank"
        assert s401.trace_id == PARENT_TRACE_ID
        assert s401.parent_span_id == PARENT_SPAN_ID
        assert s401.attributes["mcp.tool.outcome"] == "protocol_error"
        assert s401.attributes["http.response.status_code"] == 401
        assert s401.status == "ERROR"

        # 2. protocol_error: HTTP 403 (read-only token invoking write/sweep tool)
        exporter.clear()
        r403 = httpx2.post(
            srv.url,
            json={
                "jsonrpc": "2.0",
                "id": 11,
                "method": "tools/call",
                "params": {
                    "name": "chora_run_sweep",
                    "arguments": {"model_uri": "models/coupled_tanks.json"},
                    "_meta": {"traceparent": PARENT_TRACEPARENT},
                },
            },
            headers=base_headers | {"Authorization": f"Bearer {read_token}"},
            timeout=10.0,
        )
        assert r403.status_code == 403
        assert len(exporter.spans) == 1
        s403 = exporter.spans[-1]
        assert s403.name == "tools/call chora/chora_run_sweep"
        assert s403.trace_id == PARENT_TRACE_ID
        assert s403.parent_span_id == PARENT_SPAN_ID
        assert s403.attributes["mcp.tool.outcome"] == "protocol_error"
        assert s403.attributes["http.response.status_code"] == 403
        assert s403.status == "ERROR"

        # 3. protocol_error: invalid JSON-RPC method (-32601)
        exporter.clear()
        auth_headers = base_headers | {"Authorization": f"Bearer {use_token}"}
        init_resp = httpx2.post(
            srv.url,
            json={
                "jsonrpc": "2.0",
                "id": 12,
                "method": "initialize",
                "params": {
                    "protocolVersion": "2025-11-25",
                    "capabilities": {},
                    "clientInfo": {"name": "trace-test", "version": "1.0"},
                },
            },
            headers=auth_headers,
            timeout=10.0,
        )
        assert init_resp.status_code == 200
        session_id = init_resp.headers.get("mcp-session-id")
        session_headers = auth_headers | ({"mcp-session-id": session_id} if session_id else {})
        exporter.clear()

        invalid_method_resp = httpx2.post(
            srv.url,
            json={
                "jsonrpc": "2.0",
                "id": 13,
                "method": "tools/nonexistent_method",
                "params": {"_meta": {"traceparent": PARENT_TRACEPARENT}},
            },
            headers=session_headers,
            timeout=10.0,
        )
        assert invalid_method_resp.status_code == 200
        assert "-32601" in invalid_method_resp.text
        invalid_spans = [s for s in exporter.spans if s.name == "tools/nonexistent_method"]
        assert len(invalid_spans) == 1
        s_bad_method = invalid_spans[0]
        assert s_bad_method.trace_id == PARENT_TRACE_ID
        assert s_bad_method.parent_span_id == PARENT_SPAN_ID
        assert s_bad_method.attributes["mcp.tool.outcome"] == "protocol_error"
        assert s_bad_method.attributes["rpc.response.status_code"] == "-32601"
        assert s_bad_method.status == "ERROR"

        # 4. ok & tool_error (isError: true) via authenticated MCP ClientSession
        async def run_session() -> None:
            async with (
                httpx2.AsyncClient(headers={"Authorization": f"Bearer {use_token}"}) as client,
                streamable_http_client(srv.url, http_client=client) as streams,
                ClientSession(streams[0], streams[1]) as session,
            ):
                await session.initialize()
                exporter.clear()

                ok_res = await session.call_tool(
                    "chora_validate_model",
                    {"model_uri": "models/coupled_tanks.json"},
                    meta=_meta({"traceparent": PARENT_TRACEPARENT}),
                )
                assert ok_res.is_error is False
                ok_span = [s for s in exporter.spans if s.name == "tools/call chora/chora_validate_model"][-1]
                assert ok_span.attributes["mcp.tool.outcome"] == "ok"
                assert ok_span.status == "OK"

                exporter.clear()
                err_res = await session.call_tool(
                    "chora_validate_model",
                    {"model_uri": "models/no_such_model.json"},
                    meta=_meta({"traceparent": PARENT_TRACEPARENT}),
                )
                assert err_res.is_error is True
                err_body = json.loads(_text_of(err_res.content))
                assert err_body["ok"] is False and err_body["error"] == "file.missing"
                err_span = [s for s in exporter.spans if s.name == "tools/call chora/chora_validate_model"][-1]
                assert err_span.trace_id == PARENT_TRACE_ID
                assert err_span.parent_span_id == PARENT_SPAN_ID
                assert err_span.attributes["mcp.tool.outcome"] == "tool_error"
                assert err_span.status == "ERROR"

                exporter.clear()
                bad_args_res = await session.call_tool(
                    "chora_render_frame",
                    {},
                    meta=_meta({"traceparent": PARENT_TRACEPARENT}),
                )
                assert bad_args_res.is_error is True
                bad_args_span = [s for s in exporter.spans if s.name == "tools/call chora/chora_render_frame"][-1]
                assert bad_args_span.attributes["mcp.tool.outcome"] == "tool_error"
                assert bad_args_span.status == "ERROR"

        anyio.run(run_session)

    # 5. abstain classification (disjoint from ok, tool_error, protocol_error)
    assert classify_outcome({"content": [{"type": "text", "text": json.dumps({"ok": True, "status": "ABSTAIN"})}], "isError": False}) == "abstain"
    assert classify_outcome({"content": [{"type": "text", "text": json.dumps({"ok": True, "verdict": "UNKNOWN_OR_TIMEOUT"})}], "isError": False}) == "abstain"
    assert classify_outcome({"content": [], "isError": False, "_meta": {"abstain": True}}) == "abstain"
    assert OUTCOMES == {"ok", "tool_error", "abstain", "protocol_error"}


def test_obs_inv_01_zero_plaintext_in_emitted_spans_and_parquet(tmp_path: Path) -> None:
    ws = _make_workspace(tmp_path)
    canary_marker = "SECRET_CANARY_OBS_INV_01_9f8e7d6c5b4a"
    traces_parquet = tmp_path / "runs" / "traces.parquet"
    mem_exporter = InMemorySpanExporter()
    parquet_exporter = LocalParquetSpanExporter(traces_parquet)

    class _TeeExporter:
        def export(self, span: SpanRecord) -> bool:
            mem_exporter.export(span)
            return parquet_exporter.export(span)

    app = make_http_app(ws, exporter=_TeeExporter(), custody_class="owner_private")

    with _LiveHttpServer(app) as srv:

        async def run() -> None:
            async with streamable_http_client(srv.url) as streams, ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                mem_exporter.clear()

                # Trigger a semantic error whose detail quotes the canary path, plus canary in _meta.
                res = await session.call_tool(
                    "chora_validate_model",
                    {"model_uri": f"models/{canary_marker}.json"},
                    meta=_meta(
                        {
                            "traceparent": PARENT_TRACEPARENT,
                            "prompt": canary_marker,
                            "completion": canary_marker,
                            "custody_class": f"invalid_{canary_marker}",
                        }
                    ),
                )
                assert res.is_error is True
                raw_error_text = _text_of(res.content)
                assert canary_marker in raw_error_text  # confirm tool error really carried the canary

                # Also invoke a valid tool with a canary-named inline model dictionary.
                model_doc = json.loads((ws / "models" / "coupled_tanks.json").read_text(encoding="utf-8"))
                model_doc["name"] = canary_marker
                ok_res = await session.call_tool(
                    "chora_validate_model",
                    {"model_uri": model_doc},
                    meta=_meta({"traceparent": PARENT_TRACEPARENT}),
                )
                assert ok_res.is_error is False

        anyio.run(run)

    assert len(mem_exporter.spans) >= 2
    for span in mem_exporter.spans:
        assert set(span.attributes).issubset(ALLOWED_ATTRIBUTES)
        assert not (set(span.attributes) & FORBIDDEN_CONTENT_ATTRIBUTES)
        assert SHA256_RE.fullmatch(str(span.attributes["aristoteles.artifact.sha256"]))
        # Fail-closed custody class when invalid value supplied
        assert span.custody_class == DEFAULT_CUSTODY_CLASS

        serialized = json.dumps(span.to_dict(), sort_keys=True)
        otlp_serialized = json.dumps(span.to_otlp_span(), sort_keys=True)
        assert canary_marker not in serialized
        assert canary_marker not in otlp_serialized

    # Local traces.parquet must have 0600 permissions and zero occurrences of the canary
    assert traces_parquet.is_file()
    assert stat.S_IMODE(traces_parquet.stat().st_mode) == 0o600
    tbl = pq.read_table(traces_parquet)
    assert tbl.num_rows >= 2
    assert canary_marker not in json.dumps(tbl.to_pydict())

    # Direct sanitizer test rejects forbidden content keys
    sanitized = sanitize_attributes(
        {
            "mcp.method.name": "tools/call",
            "mcp.tool.outcome": "ok",
            "gen_ai.prompt": canary_marker,
            "gen_ai.completion": canary_marker,
            "gen_ai.tool.call.arguments": canary_marker,
            "gen_ai.tool.call.result": canary_marker,
            "exception.message": canary_marker,
            "aristoteles.custody.class": canary_marker,
            "aristoteles.artifact.sha256": "a" * 64,
        }
    )
    assert set(sanitized) == {"mcp.method.name", "mcp.tool.outcome", "aristoteles.custody.class", "aristoteles.artifact.sha256"}
    assert sanitized["aristoteles.custody.class"] == DEFAULT_CUSTODY_CLASS
    assert canary_marker not in json.dumps(sanitized)


def test_obs_inv_02_restricted_custody_spans_never_forwarded_remotely(tmp_path: Path) -> None:
    ws = _make_workspace(tmp_path)
    traces_parquet = tmp_path / "local" / "traces.parquet"
    local_parquet = LocalParquetSpanExporter(traces_parquet)
    local_mem = InMemorySpanExporter()
    remote_payloads: list[dict[str, Any]] = []

    def fake_otlp_sender(endpoint: str, payload: bytes, timeout: float) -> bool:
        assert endpoint == "http://victoriatraces.oikos.internal:4318"
        assert timeout > 0
        remote_payloads.append(json.loads(payload.decode("utf-8")))
        return True

    remote_otlp = OtlpHttpSpanExporter("http://victoriatraces.oikos.internal:4318", sender=fake_otlp_sender)

    class _LocalTee:
        def export(self, span: SpanRecord) -> bool:
            local_mem.export(span)
            return local_parquet.export(span)

    router = CustodyRoutingExporter(local_exporter=_LocalTee(), remote_exporter=remote_otlp)
    app = make_http_app(ws, exporter=router)

    with _LiveHttpServer(app) as srv:

        async def run() -> None:
            async with streamable_http_client(srv.url) as streams, ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                local_mem.clear()
                remote_payloads.clear()
                router.dropped_remote = 0
                router.forwarded_remote = 0

                # Every restricted custody class MUST be blocked from remote forwarding
                for restricted in sorted(LOCAL_ONLY_CUSTODY):
                    res = await session.call_tool(
                        "chora_validate_model",
                        {"model_uri": "models/coupled_tanks.json"},
                        meta=_meta({"traceparent": PARENT_TRACEPARENT, "aristoteles.custody.class": restricted}),
                    )
                    assert res.is_error is False

                # Missing custody class fails closed to owner_private (also restricted)
                res_default = await session.call_tool(
                    "chora_validate_model",
                    {"model_uri": "models/coupled_tanks.json"},
                    meta=_meta({"traceparent": PARENT_TRACEPARENT}),
                )
                assert res_default.is_error is False

                assert len(remote_payloads) == 0
                assert router.forwarded_remote == 0
                restricted_tool_spans = [s for s in local_mem.spans if s.name == "tools/call chora/chora_validate_model"]
                assert len(restricted_tool_spans) == len(LOCAL_ONLY_CUSTODY) + 1
                assert {s.custody_class for s in restricted_tool_spans} == LOCAL_ONLY_CUSTODY
                assert router.dropped_remote == len(local_mem.spans)

                # Permitted custody classes ARE forwarded remotely and stored locally
                for allowed in sorted(REMOTE_ALLOWED_CUSTODY):
                    res = await session.call_tool(
                        "chora_validate_model",
                        {"model_uri": "models/coupled_tanks.json"},
                        meta=_meta({"traceparent": PARENT_TRACEPARENT, "aristoteles.custody.class": allowed}),
                    )
                    assert res.is_error is False

        anyio.run(run)

    assert len(remote_payloads) == len(REMOTE_ALLOWED_CUSTODY)
    assert router.forwarded_remote == len(REMOTE_ALLOWED_CUSTODY)

    forwarded_custodies = set()
    for batch in remote_payloads:
        otlp_span = batch["resourceSpans"][0]["scopeSpans"][0]["spans"][0]
        assert otlp_span["traceId"] == PARENT_TRACE_ID
        assert otlp_span["parentSpanId"] == PARENT_SPAN_ID
        attrs = {a["key"]: a["value"].get("stringValue") for a in otlp_span["attributes"]}
        forwarded_custodies.add(attrs["aristoteles.custody.class"])
        assert attrs["mcp.tool.outcome"] == "ok"
        assert SHA256_RE.fullmatch(attrs["aristoteles.artifact.sha256"])

    assert forwarded_custodies == REMOTE_ALLOWED_CUSTODY
    assert not (forwarded_custodies & LOCAL_ONLY_CUSTODY)

    # Local traces.parquet received ALL spans (restricted + permitted) with 0600 permissions
    assert stat.S_IMODE(traces_parquet.stat().st_mode) == 0o600
    tbl = pq.read_table(traces_parquet)
    recorded_custodies = set(tbl["custody_class"].to_pylist())
    assert LOCAL_ONLY_CUSTODY.issubset(recorded_custodies)
    assert REMOTE_ALLOWED_CUSTODY.issubset(recorded_custodies)

    # Defense-in-depth: standalone OtlpHttpSpanExporter also blocks restricted spans directly
    standalone_sent: list[bytes] = []

    def _record_standalone(_endpoint: str, body: bytes, _timeout: float) -> bool:
        standalone_sent.append(body)
        return True

    standalone = OtlpHttpSpanExporter("http://victoriatraces.oikos.internal:4318", sender=_record_standalone)
    for restricted in sorted(LOCAL_ONLY_CUSTODY):
        span = SpanRecord(
            name=format_span_name("tools/call", "personalized_pagerank"),
            trace_id=PARENT_TRACE_ID,
            span_id="1122334455667788",
            parent_span_id=PARENT_SPAN_ID,
            trace_flags="01",
            start_time_ns=1,
            end_time_ns=2,
            status="OK",
            status_message="",
            attributes=sanitize_attributes(
                {
                    "mcp.method.name": "tools/call",
                    "mcp.tool.outcome": "ok",
                    "aristoteles.custody.class": restricted,
                    "aristoteles.artifact.sha256": "b" * 64,
                }
            ),
        )
        assert standalone.export(span) is False
    assert standalone_sent == []
    assert standalone.dropped_count == len(LOCAL_ONLY_CUSTODY)
    assert resolve_custody_class(meta={"custody_class": "bogus"}) == DEFAULT_CUSTODY_CLASS
    assert isinstance(McpTracingMiddleware(), McpTracingMiddleware)


def test_build_default_exporter_env_wiring(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    parquet_path = tmp_path / "env_traces.parquet"
    monkeypatch.setenv("CHORA_TRACES_PARQUET", str(parquet_path))
    monkeypatch.setenv("OTEL_EXPORTER_OTLP_ENDPOINT", "http://victoriatraces.oikos.internal:4318")
    exporter = build_default_exporter()
    assert isinstance(exporter, CustodyRoutingExporter)
    assert isinstance(exporter.local_exporter, LocalParquetSpanExporter)
    assert exporter.local_exporter.path == parquet_path
    assert isinstance(exporter.remote_exporter, OtlpHttpSpanExporter)
    assert exporter.remote_exporter.endpoint == "http://victoriatraces.oikos.internal:4318"
