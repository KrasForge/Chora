"""ADR-0014 MCP W3C traceparent extraction and zero-content span middleware.

Implements:
- W3C Trace Context (``traceparent`` / ``tracestate``) extraction from JSON-RPC
  ``params._meta`` with HTTP header fallback.
- Disjoint ``mcp.tool.outcome`` classification (``ok | tool_error | abstain | protocol_error``).
- ``OBS-INV-01`` zero-content-by-default attribute allowlisting (digests and counts only;
  never raw prompts, tool arguments, tool outputs, or exception messages).
- ``OBS-INV-02`` custody-tagged routing that drops remote OTLP forwarding for
  ``engagement_airgap``, ``owner_private``, and ``tlp_restricted`` spans.
"""

from __future__ import annotations

import hashlib
import http.client
import json
import os
import re
import secrets
import tempfile
import threading
import time
from collections import deque
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Protocol
from urllib.parse import urlsplit

import pyarrow as pa
import pyarrow.parquet as pq
from mcp.server.context import CallNext, HandlerResult, ServerMiddleware, ServerRequestContext
from mcp.shared.exceptions import MCPError
from mcp_types import INVALID_PARAMS, CallToolResult
from pydantic import BaseModel, ValidationError

OUTCOMES = frozenset({"ok", "tool_error", "abstain", "protocol_error"})

CUSTODY_CLASSES = frozenset(
    {
        "public_reference",
        "topical_corpus",
        "engagement_airgap",
        "owner_private",
        "tlp_restricted",
    }
)
LOCAL_ONLY_CUSTODY = frozenset({"engagement_airgap", "owner_private", "tlp_restricted"})
REMOTE_ALLOWED_CUSTODY = frozenset({"public_reference", "topical_corpus"})
DEFAULT_CUSTODY_CLASS = "owner_private"

FORBIDDEN_CONTENT_ATTRIBUTES = frozenset(
    {
        "gen_ai.prompt",
        "gen_ai.completion",
        "gen_ai.tool.call.arguments",
        "gen_ai.tool.call.result",
        "mcp.request.params",
        "mcp.response.content",
        "exception.message",
        "exception.stacktrace",
    }
)

ALLOWED_ATTRIBUTES = frozenset(
    {
        "mcp.method.name",
        "mcp.tool.outcome",
        "mcp.protocol.version",
        "jsonrpc.request.id",
        "gen_ai.operation.name",
        "gen_ai.tool.name",
        "http.response.status_code",
        "rpc.response.status_code",
        "error.type",
        "aristoteles.custody.class",
        "aristoteles.artifact.sha256",
        "aristoteles.praxis.process_id",
        "aristoteles.praxis.node_id",
        "aristoteles.praxis.attempt_id",
        "aristoteles.techne.spill_bytes",
        "aristoteles.oikos.flock_wait_ms",
        "aristoteles.chora.lane",
    }
)

_ABSTAIN_STATUSES = frozenset({"ABSTAIN", "UNKNOWN_OR_TIMEOUT"})
_TRACEPARENT_RE = re.compile(r"^([0-9a-f]{2})-([0-9a-f]{32})-([0-9a-f]{16})-([0-9a-f]{2})(?:-(.+))?$")
_SHA256_RE = re.compile(r"^[0-9a-f]{64}$")
_SAFE_TOKEN_RE = re.compile(r"^[A-Za-z0-9_./:-]{1,128}$")
_SAFE_METHOD_RE = re.compile(r"^[A-Za-z0-9_./:-]{1,64}$")
_SAFE_ID_RE = re.compile(r"^[A-Za-z0-9_.:-]{1,128}$")
_SAFE_ERROR_RE = re.compile(r"^[A-Za-z0-9_.:-]{1,64}$")
_MAX_TRACESTATE_LEN = 512
_MAX_INSPECT_BODY = 1 << 20
_TRACED_SCOPE_KEY = "chora.mcp.traced"


@dataclass(frozen=True)
class TraceContext:
    """Parsed W3C Trace Context."""

    trace_id: str
    span_id: str
    trace_flags: str = "01"
    version: str = "00"
    tracestate: str | None = None

    @property
    def traceparent(self) -> str:
        return f"{self.version}-{self.trace_id}-{self.span_id}-{self.trace_flags}"

    @property
    def sampled(self) -> bool:
        return bool(int(self.trace_flags, 16) & 0x01)

    def to_meta(self) -> dict[str, str]:
        meta = {"traceparent": self.traceparent}
        if self.tracestate:
            meta["tracestate"] = self.tracestate
        return meta


@dataclass(frozen=True)
class SpanRecord:
    """Zero-content MCP span conforming to ADR-0014."""

    name: str
    trace_id: str
    span_id: str
    parent_span_id: str | None
    trace_flags: str
    start_time_ns: int
    end_time_ns: int
    status: str
    status_message: str
    attributes: dict[str, str | int | float | bool]
    kind: str = "SERVER"

    @property
    def traceparent(self) -> str:
        return f"00-{self.trace_id}-{self.span_id}-{self.trace_flags}"

    @property
    def custody_class(self) -> str:
        value = self.attributes.get("aristoteles.custody.class")
        return value if isinstance(value, str) and value in CUSTODY_CLASSES else DEFAULT_CUSTODY_CLASS

    @property
    def is_local_only(self) -> bool:
        return self.custody_class not in REMOTE_ALLOWED_CUSTODY

    def to_dict(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "trace_id": self.trace_id,
            "span_id": self.span_id,
            "parent_span_id": self.parent_span_id,
            "trace_flags": self.trace_flags,
            "kind": self.kind,
            "start_time_ns": self.start_time_ns,
            "end_time_ns": self.end_time_ns,
            "status": self.status,
            "status_message": self.status_message,
            "attributes": dict(self.attributes),
        }

    def to_otlp_span(self) -> dict[str, Any]:
        """Serialize into an OTLP/HTTP JSON span object."""
        otlp_attrs: list[dict[str, Any]] = []
        for key, value in sorted(self.attributes.items()):
            if isinstance(value, bool):
                val: dict[str, Any] = {"boolValue": value}
            elif isinstance(value, int):
                val = {"intValue": str(value)}
            elif isinstance(value, float):
                val = {"doubleValue": value}
            else:
                val = {"stringValue": value}
            otlp_attrs.append({"key": key, "value": val})
        span: dict[str, Any] = {
            "traceId": self.trace_id,
            "spanId": self.span_id,
            "name": self.name,
            "kind": 2,  # SPAN_KIND_SERVER
            "startTimeUnixNano": str(self.start_time_ns),
            "endTimeUnixNano": str(self.end_time_ns),
            "attributes": otlp_attrs,
            "status": {
                "code": 2 if self.status == "ERROR" else 1,
                "message": self.status_message,
            },
        }
        if self.parent_span_id is not None:
            span["parentSpanId"] = self.parent_span_id
        return span


def _new_hex_id(nbytes: int) -> str:
    while True:
        value = secrets.token_hex(nbytes)
        if any(ch != "0" for ch in value):
            return value


def parse_traceparent(value: Any) -> TraceContext | None:
    """Parse a W3C ``traceparent`` header or ``_meta`` string."""
    if not isinstance(value, str):
        return None
    raw = value.strip()
    match = _TRACEPARENT_RE.fullmatch(raw)
    if not match:
        return None
    version, trace_id, span_id, flags, extra = match.groups()
    if version == "ff":
        return None
    if version == "00" and extra is not None:
        return None
    if trace_id == "0" * 32 or span_id == "0" * 16:
        return None
    return TraceContext(version=version, trace_id=trace_id, span_id=span_id, trace_flags=flags)


def sanitize_tracestate(value: Any) -> str | None:
    """Validate and bound an optional W3C ``tracestate`` string."""
    if not isinstance(value, str):
        return None
    cleaned = value.strip()
    if not cleaned or len(cleaned) > _MAX_TRACESTATE_LEN:
        return None
    if any(ord(ch) < 0x20 or ord(ch) > 0x7E for ch in cleaned):
        return None
    return cleaned


def _lookup_mapping_ci(mapping: Mapping[str, Any] | None, target: str) -> Any:
    if not isinstance(mapping, Mapping):
        return None
    if target in mapping:
        return mapping[target]
    lower = target.lower()
    for key, value in mapping.items():
        if isinstance(key, str) and key.lower() == lower:
            return value
    return None


def _lookup_header(headers: Mapping[str, str] | Sequence[tuple[bytes, bytes]] | None, target: str) -> str | None:
    if headers is None:
        return None
    lower = target.lower()
    if isinstance(headers, Mapping):
        val = _lookup_mapping_ci(headers, lower)
        return val if isinstance(val, str) else None
    target_bytes = lower.encode("latin-1")
    for name, raw_val in headers:
        if isinstance(name, bytes) and name.lower() == target_bytes:
            return raw_val.decode("latin-1")
    return None


def _meta_from_params(params: Mapping[str, Any] | None, meta: Mapping[str, Any] | None) -> Mapping[str, Any] | None:
    if isinstance(params, Mapping):
        raw_meta = params.get("_meta")
        if isinstance(raw_meta, Mapping):
            return raw_meta
    if isinstance(meta, Mapping):
        return meta
    return None


def extract_trace_context(
    params: Mapping[str, Any] | None = None,
    *,
    meta: Mapping[str, Any] | None = None,
    headers: Mapping[str, str] | Sequence[tuple[bytes, bytes]] | None = None,
) -> TraceContext | None:
    """Extract W3C ``traceparent`` / ``tracestate`` from JSON-RPC ``params._meta`` with HTTP header fallback."""
    meta_map = _meta_from_params(params, meta)
    if meta_map is not None:
        parsed = parse_traceparent(_lookup_mapping_ci(meta_map, "traceparent"))
        if parsed is not None:
            state = sanitize_tracestate(_lookup_mapping_ci(meta_map, "tracestate"))
            return TraceContext(
                version=parsed.version,
                trace_id=parsed.trace_id,
                span_id=parsed.span_id,
                trace_flags=parsed.trace_flags,
                tracestate=state,
            )

    header_tp = _lookup_header(headers, "traceparent")
    parsed = parse_traceparent(header_tp)
    if parsed is not None:
        state = sanitize_tracestate(_lookup_header(headers, "tracestate"))
        return TraceContext(
            version=parsed.version,
            trace_id=parsed.trace_id,
            span_id=parsed.span_id,
            trace_flags=parsed.trace_flags,
            tracestate=state,
        )
    return None


def start_child_context(parent: TraceContext | None) -> tuple[TraceContext, str | None]:
    """Create a child span context preserving parent ``trace_id`` or start a new root trace."""
    span_id = _new_hex_id(8)
    if parent is not None:
        child = TraceContext(
            version="00",
            trace_id=parent.trace_id,
            span_id=span_id,
            trace_flags=parent.trace_flags,
            tracestate=parent.tracestate,
        )
        return child, parent.span_id
    return TraceContext(version="00", trace_id=_new_hex_id(16), span_id=span_id, trace_flags="01"), None


def resolve_custody_class(
    *,
    meta: Mapping[str, Any] | None = None,
    headers: Mapping[str, str] | Sequence[tuple[bytes, bytes]] | None = None,
    default: str | None = None,
) -> str:
    """Resolve ``aristoteles.custody.class``, failing closed to ``owner_private`` on unknown values."""
    candidates: list[Any] = []
    if isinstance(meta, Mapping):
        for key in ("aristoteles.custody.class", "custody_class"):
            val = _lookup_mapping_ci(meta, key)
            if val is not None:
                candidates.append(val)
    header_val = _lookup_header(headers, "x-aristoteles-custody-class")
    if header_val is not None:
        candidates.append(header_val)
    if default is not None:
        candidates.append(default)
    env_val = os.environ.get("CHORA_CUSTODY_CLASS")
    if env_val:
        candidates.append(env_val)

    if not candidates:
        return DEFAULT_CUSTODY_CLASS
    first = candidates[0]
    if isinstance(first, str):
        normalized = first.strip().lower()
        if normalized in CUSTODY_CLASSES:
            return normalized
    return DEFAULT_CUSTODY_CLASS


def _safe_method(method: Any) -> str:
    if isinstance(method, str) and _SAFE_METHOD_RE.fullmatch(method):
        return method
    return "mcp/unknown"


def qualify_tool_name(name: Any) -> str | None:
    """Return a Chora-qualified tool name (e.g. ``chora/personalized_pagerank``)."""
    if not isinstance(name, str) or not _SAFE_TOKEN_RE.fullmatch(name):
        return None
    return name if name.startswith("chora/") else f"chora/{name}"


def format_span_name(method: Any, tool_name: Any = None) -> str:
    """Format span name as ``<mcp.method> <tool_name>`` (e.g. ``tools/call chora/personalized_pagerank``)."""
    safe_method = _safe_method(method)
    if safe_method == "tools/call":
        qualified = qualify_tool_name(tool_name)
        if qualified is not None:
            return f"{safe_method} {qualified}"
    return safe_method


def _extract_result_payload(result: Any) -> tuple[bool, Mapping[str, Any] | None, str]:
    """Return ``(is_error, result_meta, joined_text_content)`` without exposing raw content to spans."""
    if isinstance(result, CallToolResult):
        is_error = bool(result.is_error)
        meta: Mapping[str, Any] | None = result.meta if isinstance(result.meta, Mapping) else None
        parts = [getattr(block, "text", "") for block in result.content if isinstance(getattr(block, "text", None), str)]
        return is_error, meta, "".join(parts)
    if isinstance(result, BaseModel):
        dumped = result.model_dump(by_alias=True, mode="json", exclude_none=True)
        return _extract_result_payload(dumped)
    if isinstance(result, Mapping):
        is_error = bool(result.get("isError") or result.get("is_error"))
        raw_meta = result.get("_meta")
        meta = raw_meta if isinstance(raw_meta, Mapping) else None
        content = result.get("content")
        parts = []
        if isinstance(content, list):
            for block in content:
                if isinstance(block, Mapping) and isinstance(block.get("text"), str):
                    parts.append(block["text"])
        return is_error, meta, "".join(parts)
    return False, None, ""


def classify_outcome(
    result: Any = None,
    *,
    error: BaseException | None = None,
    http_status: int | None = None,
) -> str:
    """Classify an MCP invocation into one of four disjoint outcomes."""
    if error is not None or (http_status is not None and http_status >= 400):
        return "protocol_error"

    is_error, res_meta, text = _extract_result_payload(result)
    if is_error:
        return "tool_error"

    if res_meta is not None and (res_meta.get("abstain") is True or res_meta.get("outcome") == "abstain" or res_meta.get("mcp.tool.outcome") == "abstain"):
        return "abstain"

    if text:
        try:
            parsed = json.loads(text)
        except ValueError:
            parsed = None
        if isinstance(parsed, Mapping):
            if parsed.get("abstain") is True:
                return "abstain"
            for field in ("status", "verdict"):
                val = parsed.get(field)
                if isinstance(val, str) and val.strip().upper() in _ABSTAIN_STATUSES:
                    return "abstain"
            if parsed.get("ok") is False and "error" in parsed:
                return "tool_error"

    return "ok"


def _strip_meta(value: Any) -> Any:
    if isinstance(value, BaseModel):
        return _strip_meta(value.model_dump(by_alias=True, mode="json", exclude_none=True))
    if isinstance(value, Mapping):
        return {k: v for k, v in value.items() if k != "_meta"}
    return value


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def compute_artifact_sha256(
    result: Any = None,
    *,
    params: Mapping[str, Any] | None = None,
    raw_body: bytes | None = None,
) -> str:
    """Compute a deterministic SHA-256 digest of the call artifact (``OBS-INV-01``)."""
    if result is not None:
        payload = _strip_meta(result)
        serialized = json.dumps(payload, sort_keys=True, separators=(",", ":"), ensure_ascii=False, default=str).encode("utf-8")
        return _sha256_bytes(serialized)
    if raw_body is not None:
        return _sha256_bytes(raw_body)
    if params is not None:
        payload = _strip_meta(params)
        serialized = json.dumps(payload, sort_keys=True, separators=(",", ":"), ensure_ascii=False, default=str).encode("utf-8")
        return _sha256_bytes(serialized)
    return _sha256_bytes(b"")


def sanitize_attributes(raw: Mapping[str, Any]) -> dict[str, str | int | float | bool]:
    """Enforce ``OBS-INV-01`` strict attribute allowlisting and value validation."""
    clean: dict[str, str | int | float | bool] = {}
    for key, value in raw.items():
        if key in FORBIDDEN_CONTENT_ATTRIBUTES or key not in ALLOWED_ATTRIBUTES:
            continue
        if value is None:
            continue
        if key == "mcp.tool.outcome":
            if isinstance(value, str) and value in OUTCOMES:
                clean[key] = value
        elif key == "aristoteles.custody.class":
            clean[key] = value if isinstance(value, str) and value in CUSTODY_CLASSES else DEFAULT_CUSTODY_CLASS
        elif key == "aristoteles.artifact.sha256":
            if isinstance(value, str) and _SHA256_RE.fullmatch(value):
                clean[key] = value
        elif key == "mcp.method.name":
            clean[key] = _safe_method(value)
        elif key == "gen_ai.tool.name":
            if isinstance(value, str) and _SAFE_TOKEN_RE.fullmatch(value):
                clean[key] = value
        elif key == "gen_ai.operation.name":
            if value == "execute_tool":
                clean[key] = value
        elif key in ("http.response.status_code", "aristoteles.praxis.attempt_id", "aristoteles.techne.spill_bytes"):
            if isinstance(value, int) and not isinstance(value, bool) and value >= 0:
                clean[key] = value
        elif key == "aristoteles.oikos.flock_wait_ms":
            if isinstance(value, (int, float)) and not isinstance(value, bool) and value >= 0:
                clean[key] = float(value)
        elif key == "aristoteles.chora.lane":
            if isinstance(value, str) and value in ("fast", "heavy"):
                clean[key] = value
        elif key in ("error.type", "rpc.response.status_code"):
            if isinstance(value, str) and _SAFE_ERROR_RE.fullmatch(value):
                clean[key] = value
        elif (
            key in ("mcp.protocol.version", "jsonrpc.request.id", "aristoteles.praxis.process_id", "aristoteles.praxis.node_id")
            and isinstance(value, str)
            and _SAFE_ID_RE.fullmatch(value)
        ):
            clean[key] = value

    if "aristoteles.custody.class" not in clean:
        clean["aristoteles.custody.class"] = DEFAULT_CUSTODY_CLASS
    return clean


class SpanExporter(Protocol):
    """Sink for zero-content ADR-0014 spans."""

    def export(self, span: SpanRecord) -> bool: ...


class InMemorySpanExporter:
    """Thread-safe in-memory span buffer."""

    def __init__(self, maxlen: int | None = None) -> None:
        self._lock = threading.Lock()
        self._spans: deque[SpanRecord] = deque(maxlen=maxlen)

    def export(self, span: SpanRecord) -> bool:
        with self._lock:
            self._spans.append(span)
        return True

    @property
    def spans(self) -> list[SpanRecord]:
        with self._lock:
            return list(self._spans)

    def clear(self) -> None:
        with self._lock:
            self._spans.clear()


class LocalParquetSpanExporter:
    """Writes spans locally to a ``0600`` zstd-compressed ``traces.parquet`` file."""

    _SCHEMA = pa.schema(
        [
            ("trace_id", pa.string()),
            ("span_id", pa.string()),
            ("parent_span_id", pa.string()),
            ("trace_flags", pa.string()),
            ("name", pa.string()),
            ("kind", pa.string()),
            ("start_time_ns", pa.int64()),
            ("end_time_ns", pa.int64()),
            ("status", pa.string()),
            ("status_message", pa.string()),
            ("mcp_method", pa.string()),
            ("mcp_tool_outcome", pa.string()),
            ("custody_class", pa.string()),
            ("artifact_sha256", pa.string()),
            ("attributes_json", pa.string()),
        ]
    )

    def __init__(self, path: Path) -> None:
        self.path = path
        self._lock = threading.Lock()

    def export(self, span: SpanRecord) -> bool:
        row = {
            "trace_id": [span.trace_id],
            "span_id": [span.span_id],
            "parent_span_id": [span.parent_span_id],
            "trace_flags": [span.trace_flags],
            "name": [span.name],
            "kind": [span.kind],
            "start_time_ns": [span.start_time_ns],
            "end_time_ns": [span.end_time_ns],
            "status": [span.status],
            "status_message": [span.status_message],
            "mcp_method": [str(span.attributes.get("mcp.method.name", ""))],
            "mcp_tool_outcome": [str(span.attributes.get("mcp.tool.outcome", ""))],
            "custody_class": [span.custody_class],
            "artifact_sha256": [str(span.attributes.get("aristoteles.artifact.sha256", ""))],
            "attributes_json": [json.dumps(span.attributes, sort_keys=True, separators=(",", ":"))],
        }
        new_table = pa.table(row, schema=self._SCHEMA)
        with self._lock:
            self.path.parent.mkdir(parents=True, exist_ok=True)
            if self.path.is_file():
                existing = pq.read_table(self.path)
                combined = pa.concat_tables([existing, new_table])
            else:
                combined = new_table
            fd, tmp_name = tempfile.mkstemp(dir=self.path.parent, suffix=".parquet.tmp")
            os.close(fd)
            tmp_path = Path(tmp_name)
            try:
                os.chmod(tmp_path, 0o600)
                pq.write_table(combined, tmp_path, compression="zstd")
                os.chmod(tmp_path, 0o600)
                os.replace(tmp_path, self.path)
            except Exception:
                tmp_path.unlink(missing_ok=True)
                raise
        return True


def _default_otlp_send(endpoint: str, payload: bytes, timeout: float) -> bool:
    parsed = urlsplit(endpoint)
    if parsed.scheme not in ("http", "https") or not parsed.hostname:
        return False
    path = parsed.path.rstrip("/")
    if not path.endswith("/v1/traces"):
        path = f"{path}/v1/traces"
    conn: http.client.HTTPConnection = (
        http.client.HTTPSConnection(parsed.hostname, parsed.port or 443, timeout=timeout)
        if parsed.scheme == "https"
        else http.client.HTTPConnection(parsed.hostname, parsed.port or 80, timeout=timeout)
    )
    try:
        conn.request("POST", path, body=payload, headers={"Content-Type": "application/json"})
        resp = conn.getresponse()
        resp.read()
        return 200 <= resp.status < 300
    except OSError:
        return False
    finally:
        conn.close()


class OtlpHttpSpanExporter:
    """Remote OTLP/HTTP JSON exporter enforcing ``OBS-INV-02`` custody gating."""

    def __init__(
        self,
        endpoint: str,
        *,
        service_name: str = "chora",
        timeout: float = 2.0,
        sender: Callable[[str, bytes, float], bool] | None = None,
    ) -> None:
        self.endpoint = endpoint
        self.service_name = service_name
        self.timeout = timeout
        self._sender = sender or _default_otlp_send
        self._lock = threading.Lock()
        self.dropped_count = 0
        self.forwarded_count = 0

    def export(self, span: SpanRecord) -> bool:
        if span.custody_class not in REMOTE_ALLOWED_CUSTODY:
            with self._lock:
                self.dropped_count += 1
            return False
        body = json.dumps(
            {
                "resourceSpans": [
                    {
                        "resource": {"attributes": [{"key": "service.name", "value": {"stringValue": self.service_name}}]},
                        "scopeSpans": [{"scope": {"name": "chora.mcp.tracing"}, "spans": [span.to_otlp_span()]}],
                    }
                ]
            },
            sort_keys=True,
            separators=(",", ":"),
        ).encode("utf-8")
        ok = self._sender(self.endpoint, body, self.timeout)
        if ok:
            with self._lock:
                self.forwarded_count += 1
        return ok


class CustodyRoutingExporter:
    """Routes all spans locally and forwards only permitted custody classes remotely (``OBS-INV-02``)."""

    def __init__(
        self,
        *,
        local_exporter: SpanExporter | None = None,
        remote_exporter: SpanExporter | None = None,
    ) -> None:
        self.local_exporter = local_exporter
        self.remote_exporter = remote_exporter
        self._lock = threading.Lock()
        self.dropped_remote = 0
        self.forwarded_remote = 0

    def export(self, span: SpanRecord) -> bool:
        local_ok = self.local_exporter.export(span) if self.local_exporter is not None else False
        if self.remote_exporter is None:
            return local_ok
        if span.custody_class not in REMOTE_ALLOWED_CUSTODY:
            with self._lock:
                self.dropped_remote += 1
            return local_ok
        remote_ok = self.remote_exporter.export(span)
        if remote_ok:
            with self._lock:
                self.forwarded_remote += 1
        return local_ok or remote_ok


def build_default_exporter() -> CustodyRoutingExporter:
    """Construct the default local + optional remote OTLP exporter from environment."""
    traces_path = os.environ.get("CHORA_TRACES_PARQUET")
    local: SpanExporter = LocalParquetSpanExporter(Path(traces_path)) if traces_path else InMemorySpanExporter(maxlen=1024)
    otlp_endpoint = os.environ.get("OTEL_EXPORTER_OTLP_ENDPOINT")
    remote: SpanExporter | None = OtlpHttpSpanExporter(otlp_endpoint) if otlp_endpoint else None
    return CustodyRoutingExporter(local_exporter=local, remote_exporter=remote)


def _praxis_meta_attributes(meta: Mapping[str, Any] | None) -> dict[str, Any]:
    if not isinstance(meta, Mapping):
        return {}
    attrs: dict[str, Any] = {}
    for meta_key, attr_key in (
        ("aristoteles.praxis.process_id", "aristoteles.praxis.process_id"),
        ("process_id", "aristoteles.praxis.process_id"),
        ("aristoteles.praxis.node_id", "aristoteles.praxis.node_id"),
        ("node_id", "aristoteles.praxis.node_id"),
        ("aristoteles.praxis.attempt_id", "aristoteles.praxis.attempt_id"),
        ("attempt_id", "aristoteles.praxis.attempt_id"),
    ):
        if attr_key not in attrs:
            val = _lookup_mapping_ci(meta, meta_key)
            if val is not None:
                attrs[attr_key] = val
    return attrs


def _attach_response_meta(result: HandlerResult, child: TraceContext) -> HandlerResult:
    if result is None:
        return None
    trace_meta = child.to_meta()
    if isinstance(result, dict):
        existing = result.get("_meta")
        merged = {**(existing if isinstance(existing, Mapping) else {}), **trace_meta}
        return {**result, "_meta": merged}
    if isinstance(result, BaseModel):
        dumped = result.model_dump(by_alias=True, mode="json", exclude_none=True)
        existing = dumped.get("_meta")
        dumped["_meta"] = {**(existing if isinstance(existing, Mapping) else {}), **trace_meta}
        return dumped
    return result


class McpTracingMiddleware(ServerMiddleware[Any]):
    """MCP server middleware extracting W3C ``_meta.traceparent`` and emitting zero-content spans."""

    def __init__(
        self,
        *,
        exporter: SpanExporter | None = None,
        default_custody: str | None = None,
    ) -> None:
        self.exporter: SpanExporter = exporter if exporter is not None else build_default_exporter()
        self.default_custody = default_custody

    async def __call__(self, ctx: ServerRequestContext[Any, Any], call_next: CallNext) -> HandlerResult:
        headers = getattr(ctx.request, "headers", None) if ctx.request is not None else None
        scope = getattr(ctx.request, "scope", None) if ctx.request is not None else None
        if isinstance(scope, dict):
            scope[_TRACED_SCOPE_KEY] = True

        meta_map = _meta_from_params(ctx.params, ctx.meta)
        parent = extract_trace_context(ctx.params, meta=ctx.meta, headers=headers)
        child, parent_span_id = start_child_context(parent)
        custody = resolve_custody_class(meta=meta_map, headers=headers, default=self.default_custody)

        raw_tool_name = ctx.params.get("name") if isinstance(ctx.params, Mapping) else None
        qualified_tool = qualify_tool_name(raw_tool_name) if ctx.method == "tools/call" else None
        span_name = format_span_name(ctx.method, raw_tool_name)

        start_ns = time.time_ns()
        attrs: dict[str, Any] = {
            "mcp.method.name": ctx.method,
            "mcp.protocol.version": ctx.protocol_version,
            "aristoteles.custody.class": custody,
            **_praxis_meta_attributes(meta_map),
        }
        if ctx.request_id is not None:
            attrs["jsonrpc.request.id"] = str(ctx.request_id)
        if ctx.method == "tools/call":
            attrs["gen_ai.operation.name"] = "execute_tool"
            if qualified_tool is not None:
                attrs["gen_ai.tool.name"] = qualified_tool

        result: HandlerResult = None
        caught: BaseException | None = None
        try:
            result = await call_next(ctx)
        except MCPError as exc:
            caught = exc
            code = str(exc.error.code)
            attrs["rpc.response.status_code"] = code
            attrs["error.type"] = code
            raise
        except ValidationError as exc:
            caught = exc
            code = str(INVALID_PARAMS)
            attrs["rpc.response.status_code"] = code
            attrs["error.type"] = code
            raise
        except BaseException as exc:
            caught = exc
            attrs["error.type"] = type(exc).__name__
            raise
        finally:
            end_ns = time.time_ns()
            outcome = classify_outcome(result, error=caught)
            attrs["mcp.tool.outcome"] = outcome
            attrs["aristoteles.artifact.sha256"] = compute_artifact_sha256(result, params=ctx.params)
            if outcome == "tool_error":
                attrs.setdefault("error.type", "tool_error")
            _, _, text_payload = _extract_result_payload(result)
            if text_payload:
                attrs["aristoteles.techne.spill_bytes"] = len(text_payload.encode("utf-8"))
                try:
                    parsed_payload = json.loads(text_payload)
                except ValueError:
                    parsed_payload = None
                if isinstance(parsed_payload, Mapping):
                    if isinstance(parsed_payload.get("flock_wait_ms"), (int, float)) and not isinstance(parsed_payload.get("flock_wait_ms"), bool):
                        attrs["aristoteles.oikos.flock_wait_ms"] = float(parsed_payload["flock_wait_ms"])
                    if parsed_payload.get("lane") in ("fast", "heavy"):
                        attrs["aristoteles.chora.lane"] = str(parsed_payload["lane"])

            status = "ERROR" if outcome in ("tool_error", "protocol_error") else "OK"
            status_message = outcome if status == "ERROR" else ""
            span = SpanRecord(
                name=span_name,
                trace_id=child.trace_id,
                span_id=child.span_id,
                parent_span_id=parent_span_id,
                trace_flags=child.trace_flags,
                start_time_ns=start_ns,
                end_time_ns=end_ns,
                status=status,
                status_message=status_message,
                attributes=sanitize_attributes(attrs),
            )
            self.exporter.export(span)

        if ctx.request_id is None:
            return result
        return _attach_response_meta(result, child)


def _extract_jsonrpc_items(body: bytes) -> list[dict[str, Any]]:
    if not body:
        return []
    try:
        parsed = json.loads(body)
    except ValueError:
        return []
    if isinstance(parsed, dict):
        return [parsed]
    if isinstance(parsed, list):
        return [item for item in parsed if isinstance(item, dict)]
    return []


class HttpMcpTracingMiddleware:
    """ASGI wrapper capturing HTTP-level MCP protocol errors (e.g. ``401``/``403`` from ``Guard``)."""

    def __init__(
        self,
        app: Any,
        *,
        exporter: SpanExporter,
        default_custody: str | None = None,
        mcp_path: str = "/mcp",
    ) -> None:
        self.app = app
        self.exporter = exporter
        self.default_custody = default_custody
        self.mcp_path = mcp_path

    async def __call__(self, scope: Any, receive: Any, send: Any) -> None:
        if scope.get("type") != "http" or scope.get("path") != self.mcp_path:
            await self.app(scope, receive, send)
            return

        start_ns = time.time_ns()
        buffered = bytearray()
        overflow = False
        app_receive = receive

        if scope.get("method") == "POST":
            chunks: list[dict[str, Any]] = []
            while True:
                message = await receive()
                if message.get("type") != "http.request":
                    chunks.append(message)
                    break
                chunk = message.get("body", b"")
                chunks.append(message)
                if not overflow:
                    if len(buffered) + len(chunk) <= _MAX_INSPECT_BODY:
                        buffered += chunk
                    else:
                        overflow = True
                        buffered.clear()
                if not message.get("more_body", False):
                    break

            idx = 0

            async def replay() -> Any:
                nonlocal idx
                if idx < len(chunks):
                    msg = chunks[idx]
                    idx += 1
                    return msg
                return await receive()

            app_receive = replay

        status_code: int | None = None
        recorded = False

        def _emit_if_needed(error: BaseException | None = None) -> None:
            nonlocal recorded
            if recorded or scope.get(_TRACED_SCOPE_KEY):
                return
            if error is not None or (status_code is not None and status_code >= 400):
                recorded = True
                self._record_http_protocol_error(
                    scope=scope,
                    body=b"" if overflow else bytes(buffered),
                    status_code=status_code,
                    error=error,
                    start_ns=start_ns,
                    end_ns=time.time_ns(),
                )

        async def wrapped_send(message: Any) -> None:
            nonlocal status_code
            msg_type = message.get("type")
            if msg_type == "http.response.start":
                status_code = int(message.get("status", 200))
                if status_code >= 400:
                    _emit_if_needed()
            await send(message)

        caught: BaseException | None = None
        try:
            await self.app(scope, app_receive, wrapped_send)
        except BaseException as exc:
            caught = exc
            raise
        finally:
            _emit_if_needed(caught)

    def _record_http_protocol_error(
        self,
        *,
        scope: Mapping[str, Any],
        body: bytes,
        status_code: int | None,
        error: BaseException | None,
        start_ns: int,
        end_ns: int,
    ) -> None:
        headers = scope.get("headers")
        items = _extract_jsonrpc_items(body) or [{}]
        for item in items:
            method = item.get("method") if isinstance(item.get("method"), str) else "mcp/http"
            params = item.get("params") if isinstance(item.get("params"), Mapping) else None
            meta_map = _meta_from_params(params, None)
            parent = extract_trace_context(params, headers=headers)
            child, parent_span_id = start_child_context(parent)
            custody = resolve_custody_class(meta=meta_map, headers=headers, default=self.default_custody)

            raw_tool_name = params.get("name") if isinstance(params, Mapping) else None
            qualified_tool = qualify_tool_name(raw_tool_name) if method == "tools/call" else None
            span_name = format_span_name(method, raw_tool_name)

            attrs: dict[str, Any] = {
                "mcp.method.name": method,
                "mcp.tool.outcome": classify_outcome(error=error, http_status=status_code),
                "aristoteles.custody.class": custody,
                "aristoteles.artifact.sha256": compute_artifact_sha256(params=params, raw_body=body),
                **_praxis_meta_attributes(meta_map),
            }
            if item.get("id") is not None:
                attrs["jsonrpc.request.id"] = str(item["id"])
            if method == "tools/call":
                attrs["gen_ai.operation.name"] = "execute_tool"
                if qualified_tool is not None:
                    attrs["gen_ai.tool.name"] = qualified_tool
            if status_code is not None:
                attrs["http.response.status_code"] = status_code
                attrs["error.type"] = f"http_{status_code}"
            elif error is not None:
                attrs["error.type"] = type(error).__name__

            span = SpanRecord(
                name=span_name,
                trace_id=child.trace_id,
                span_id=child.span_id,
                parent_span_id=parent_span_id,
                trace_flags=child.trace_flags,
                start_time_ns=start_ns,
                end_time_ns=end_ns,
                status="ERROR",
                status_message="protocol_error",
                attributes=sanitize_attributes(attrs),
            )
            self.exporter.export(span)
