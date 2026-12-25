"""Distributed system cascade modeling for ADR-0015 (BASANOS-248).

Couples bounded queues, retry backoff, lease timeouts, connection pools, rate limiters,
and heavy_solver lock contention in Chora's deterministic C++17 Monte Carlo engine.

Strict guarantees:
1. Zero-Source Isolation: raw target source code (``source_code``, ``files``, ``.rs``/``.py``/``.sol``
   snippets) is rejected fail-closed with ``ZeroSourceViolation``.
2. Strict Parameter Completeness: missing required constants are never guessed; sweeps stop cleanly
   with ``status = "needs-parameters"`` and emit ``chora-system.template.json`` listing the missing keys.
3. Lead vs. Reproduced Contract: sweep outputs carry ``kind = "model_result"`` and ``reproduced = False``
   plus a deterministic reproduction spec; ``reproduced`` becomes ``True`` ONLY when verified against
   a real target execution receipt.
"""

from __future__ import annotations

import copy
import re
from collections.abc import Mapping
from pathlib import Path
from typing import Any

import pyarrow as pa
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from chora import model as models
from chora import schema
from chora.canonical import digest, dumps
from chora.errors import ChoraError, ZeroSourceViolation
from chora.sweep import Run, run_sweep

RUNS = 200
WINDOW = 300

SYSTEM_SCHEMA = "chora.system-v1"
MARKET_SCHEMA = "chora.market-v1"
FINDING_SCHEMA = "chora.system-finding-v1"
REPRO_SPEC_SCHEMA = "chora.system-repro-spec-v1"

SYSTEM_TEMPLATE_FILENAME = "chora-system.template.json"
MARKET_TEMPLATE_FILENAME = "chora-market.template.json"

CAUSES = {
    "no retry storm": "RETRY_STORM",
    "no queue collapse": "QUEUE_COLLAPSE",
    "no lease cascade": "LEASE_CASCADE",
    "no lock convoy": "LOCK_CONVOY",
}

_TEMPLATE_META_KEYS = frozenset({"template_status", "missing_parameters"})
_SHA256_RE = re.compile(r"^[0-9a-f]{64}$")

_FORBIDDEN_SOURCE_KEYS = frozenset(
    {
        "source_code",
        "source",
        "raw_source",
        "code",
        "raw_code",
        "snippet",
        "snippets",
        "code_snippet",
        "files",
        "source_files",
        "file_contents",
        "contents",
        "contract_source",
        "patch",
        "diff",
        "ast",
        "body",
        "function_body",
        "implementation",
        "solidity",
        "rust_code",
        "python_code",
        "script",
    }
)

_SOURCE_EXTENSION_RE = re.compile(
    r"(?:^|[/\\\s\"'(=])[\w./-]+\.(?:rs|py|sol|vy|c|cc|cpp|cxx|h|hpp|go|ts|tsx|js|jsx|java|rego|yul)\b",
    re.IGNORECASE,
)

_CODE_SNIPPET_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("markdown code fence", re.compile(r"```")),
    ("Rust function or impl", re.compile(r"\b(?:pub\s+)?(?:async\s+)?fn\s+[A-Za-z_]\w*\s*\(")),
    ("Rust use/unsafe/derive", re.compile(r"\buse\s+[A-Za-z_][\w:]*\s*;|\bunsafe\s*\{|#\[derive\(")),
    ("Python def/class/import", re.compile(r"(?:^|\n)\s*(?:(?:async\s+)?def\s+[A-Za-z_]\w*\s*\(|class\s+[A-Za-z_]\w*\s*[:(]|from\s+[A-Za-z_][\w.]*\s+import\s+|import\s+[A-Za-z_]\w*)")),
    ("Solidity pragma/contract/function", re.compile(r"\bpragma\s+solidity\b|\bcontract\s+[A-Za-z_]\w*\s*\{|\bfunction\s+[A-Za-z_]\w*\s*\([^)]*\)\s*(?:public|external|internal|private|view|pure)\b")),
    ("C/C++/Go/Java/JS code", re.compile(r"#include\s*[<\"']|\bfunc\s+(?:\([^)]*\)\s*)?[A-Za-z_]\w*\s*\(|\b(?:public|private)\s+class\s+[A-Za-z_]\w*|\bexport\s+(?:async\s+)?function\s+")),
)


def assert_zero_source(payload: Any, *, _path: str = "request") -> None:
    """Reject any payload attempting to pass raw target source code fail-closed."""
    if isinstance(payload, Mapping):
        for raw_key, value in payload.items():
            key = str(raw_key)
            key_path = f"{_path}.{key}"
            if key.strip().lower() in _FORBIDDEN_SOURCE_KEYS:
                raise ZeroSourceViolation(f"forbidden source-code field '{key_path}': Chora accepts extracted numeric/structural parameters only")
            if _SOURCE_EXTENSION_RE.search(key):
                raise ZeroSourceViolation(f"forbidden source file key '{key_path}': Chora accepts extracted numeric/structural parameters only")
            assert_zero_source(value, _path=key_path)
    elif isinstance(payload, (list, tuple)):
        for idx, item in enumerate(payload):
            assert_zero_source(item, _path=f"{_path}[{idx}]")
    elif isinstance(payload, str):
        if _SOURCE_EXTENSION_RE.search(payload):
            raise ZeroSourceViolation(f"source file reference detected at '{_path}': raw target source paths/files are forbidden")
        for label, pattern in _CODE_SNIPPET_PATTERNS:
            if pattern.search(payload):
                raise ZeroSourceViolation(f"raw source code snippet ({label}) detected at '{_path}': zero-source isolation violated")
        if "\n" in payload and (";" in payload or "{" in payload or "def " in payload or "fn " in payload):
            raise ZeroSourceViolation(f"multiline code-like content detected at '{_path}': zero-source isolation violated")


def _strip_template_meta(document: Mapping[str, Any]) -> dict[str, Any]:
    return {k: v for k, v in document.items() if k not in _TEMPLATE_META_KEYS}


def missing_parameters(document: Mapping[str, Any], schema_name: str = SYSTEM_SCHEMA) -> list[str]:
    """Return every required parameter path that is absent or null, without guessing any defaults."""
    rule_root = schema.document(schema_name)
    missing: list[str] = []

    def walk(rule: Mapping[str, Any], value: Any, path: str) -> None:
        if not isinstance(value, Mapping):
            return
        props = rule.get("properties", {})
        for key in rule.get("required", []):
            key_path = f"{path}{key}"
            if key not in value or value[key] is None:
                inner = props.get(key, {})
                if inner.get("type") == "object" and inner.get("required"):
                    for sub_key in inner["required"]:
                        missing.append(f"{key_path}.{sub_key}")
                else:
                    missing.append(key_path)
            else:
                inner = props.get(key)
                if isinstance(inner, Mapping) and inner.get("type") == "object":
                    if not isinstance(value[key], Mapping):
                        continue
                    walk(inner, value[key], f"{key_path}.")

    walk(rule_root, document, "")
    return missing


def build_template(
    schema_name: str = SYSTEM_SCHEMA,
    partial: Mapping[str, Any] | None = None,
    missing: list[str] | None = None,
) -> dict[str, Any]:
    """Build ``chora-system.template.json`` or ``chora-market.template.json`` listing missing keys."""
    if partial is not None:
        assert_zero_source(partial)
    rule_root = schema.document(schema_name)
    clean_partial: Mapping[str, Any] = _strip_template_meta(partial) if isinstance(partial, Mapping) else {}
    if missing is not None:
        computed_missing = list(missing)
    else:
        schema_const = rule_root.get("properties", {}).get("schema", {}).get("const")
        seed_partial = dict(clean_partial)
        if schema_const is not None and "schema" not in seed_partial:
            seed_partial["schema"] = schema_const
        computed_missing = missing_parameters(seed_partial, schema_name)

    def populate(rule: Mapping[str, Any], existing: Any) -> Any:
        props = rule.get("properties", {})
        out: dict[str, Any] = {}
        existing_map = existing if isinstance(existing, Mapping) else {}
        for key in rule.get("required", []):
            inner = props.get(key, {})
            if key == "schema" and "const" in inner:
                out[key] = inner["const"]
            elif inner.get("type") == "object":
                out[key] = populate(inner, existing_map.get(key))
            elif key in existing_map and existing_map[key] is not None:
                out[key] = copy.deepcopy(existing_map[key])
            else:
                out[key] = None
        return out

    body = populate(rule_root, clean_partial)
    return {
        "schema": body.pop("schema"),
        "template_status": "needs-parameters",
        "missing_parameters": list(computed_missing),
        **body,
    }


def write_template(
    out_dir: Path,
    schema_name: str = SYSTEM_SCHEMA,
    partial: Mapping[str, Any] | None = None,
    missing: list[str] | None = None,
    filename: str | None = None,
) -> Path:
    """Write ``chora-system.template.json`` (or market template) into ``out_dir``."""
    out_dir.mkdir(parents=True, exist_ok=True)
    name = filename or (SYSTEM_TEMPLATE_FILENAME if schema_name == SYSTEM_SCHEMA else MARKET_TEMPLATE_FILENAME)
    template = build_template(schema_name, partial=partial, missing=missing)
    path = out_dir / name
    path.write_text(dumps(template), encoding="utf-8")
    return path


def check(system: Mapping[str, Any]) -> dict[str, Any]:
    """Enforce zero-source isolation, strict parameter completeness, and schema/semantic validity."""
    assert_zero_source(system)
    cleaned = _strip_template_meta(system)
    missing = missing_parameters(cleaned, SYSTEM_SCHEMA)
    if missing:
        raise ChoraError("system.missing", "the system does not specify: " + ", ".join(missing))
    schema.check(SYSTEM_SCHEMA, cleaned)
    if cleaned["retry"]["max_delay_seconds"] < cleaned["retry"]["base_delay_seconds"]:
        raise ChoraError("system.invalid", "retry.max_delay_seconds must be at least retry.base_delay_seconds")
    if cleaned["lease"]["renew_before_seconds"] > cleaned["lease"]["ttl_seconds"]:
        raise ChoraError("system.invalid", "lease.renew_before_seconds must not exceed lease.ttl_seconds")
    return cleaned


def to_model(system: Mapping[str, Any]) -> dict[str, Any]:
    """Lower ``chora.system-v1`` into a conserved, deterministic ``chora.model-v2`` dynamical system."""
    cfg = check(system)
    queue = cfg["queue"]
    retry = cfg["retry"]
    lease = cfg["lease"]
    pool = cfg["pool"]
    rate_limiter = cfg["rate_limiter"]
    lock = cfg["lock"]
    limits = cfg["limits"]

    one = "1[req]"
    safe_capacity = max(queue["capacity"] * 4, 256)
    safe_backoff = max(2.0, float(retry["backoff_multiplier"]))
    safe_lease_ttl = max(float(lease["ttl_seconds"]) * 4.0, float(queue["service_seconds"]) * 8.0)
    safe_acquire_timeout = max(float(pool["acquire_timeout_seconds"]) * 4.0, float(queue["service_seconds"]) * 4.0)
    safe_rate_limit = max(float(rate_limiter["requests_per_second"]) * 4.0, float(queue["arrival_rate"]) * 4.0 + 10.0)

    return {
        "schema": "chora.model-v2",
        "name": cfg["name"],
        "description": "Distributed system cascade model (bounded queues, retry backoff, lease TTL, connection pool, rate limiter, heavy_solver lock), made by chora.bridges.system_cascade.",
        "units": ["req"],
        "dt": 1,
        "ticks": cfg["horizon_seconds"],
        "pools": {"conn": {"count": pool["size"]}},
        "parameters": {
            "queue_capacity": {"value": queue["capacity"], "unit": "req", "safe": safe_capacity},
            "service_seconds": {"value": queue["service_seconds"], "unit": "s"},
            "failure_share": {"value": queue["failure_share"], "safe": 0},
            "max_attempts": {"value": retry["max_attempts"], "safe": 0},
            "base_delay": {"value": retry["base_delay_seconds"], "unit": "s", "safe": retry["max_delay_seconds"]},
            "backoff_multiplier": {"value": retry["backoff_multiplier"], "safe": safe_backoff},
            "max_delay": {"value": retry["max_delay_seconds"], "unit": "s"},
            "jitter_share": {"value": retry["jitter_share"], "safe": 1},
            "lease_ttl": {"value": lease["ttl_seconds"], "unit": "s", "safe": safe_lease_ttl},
            "lease_renew_before": {"value": lease["renew_before_seconds"], "unit": "s"},
            "expiry_retry_share": {"value": lease["expiry_retry_share"], "safe": 0},
            "pool_size": {"value": pool["size"]},
            "acquire_timeout": {"value": pool["acquire_timeout_seconds"], "unit": "s", "safe": safe_acquire_timeout},
            "rate_limit": {"value": rate_limiter["requests_per_second"], "unit": "req/s", "safe": safe_rate_limit},
            "rate_burst": {"value": rate_limiter["burst_capacity"], "unit": "req"},
            "lock_contention": {"value": lock["contention_share"], "safe": 0},
            "lock_hold": {"value": lock["hold_seconds"], "unit": "s", "safe": 0},
            "lock_max_wait": {"value": lock["max_wait_seconds"], "unit": "s"},
        },
        "stocks": {
            "active": {"pool": "conn", "unit": "req", "initial": 0, "description": "request holding this connection slot"},
            "queue": {"unit": "req", "initial": 0, "description": "bounded ingress queue"},
            "retrying": {"unit": "req", "initial": 0, "description": "requests waiting in retry backoff"},
            "done": {"unit": "req", "initial": 0, "description": "completed requests"},
            "dropped": {"unit": "req", "initial": 0, "description": "overflowed, timed-out, or retry-exhausted requests"},
        },
        "variables": {
            "tokens": {"unit": "req", "initial": "rate_burst"},
            "admit_fresh": {"unit": "req", "initial": 0},
            "overflow_fresh": {"unit": "req", "initial": 0},
            "back_due": {"unit": "req", "initial": 0},
            "admit_retry": {"unit": "req", "initial": 0},
            "overflow_retry": {"unit": "req", "initial": 0},
            "overflow_total": {"initial": 0},
            "fresh_starts": {"unit": "req", "initial": 0},
            "retry_starts": {"unit": "req", "initial": 0},
            "attempt": {"initial": 0},
            "work_left": {"pool": "conn", "unit": "s", "initial": 0},
            "lease_left": {"pool": "conn", "unit": "s", "initial": 0},
            "route_retry": {"pool": "conn", "initial": 0},
            "failed_flag": {"pool": "conn", "initial": 0},
            "lease_expiries": {"initial": 0},
            "timed_out_queue": {"unit": "req", "initial": 0},
            "timed_out_retry": {"unit": "req", "initial": 0},
            "timed_out_drop": {"unit": "req", "initial": 0},
            "convoy_seconds": {"initial": 0},
        },
        "shocks": {
            "arrivals": {"kind": "poisson", "unit": "req", "rate": f"{queue['arrival_rate']!r}[1/s]", "size": 1},
            "burst": {"kind": "impulse", "unit": "req", "at": queue["burst_at_second"], "size": queue["burst_requests"]},
        },
        "formulas": {
            "busy": {"unit": "req", "is": "sum(active)"},
            "contenders": {"is": f"max(0, busy/{one} - 1)"},
            "lock_wait": {"unit": "s", "is": "lock_contention*(lock_hold*contenders + service_seconds*lock_contention*contenders)"},
            "slower": {"is": "1 + lock_wait/max(service_seconds, 0.001[s])"},
            "backoff_wait": {"unit": "s", "is": "min(max_delay, base_delay*(backoff_multiplier^min(attempt, 20)))"},
            "effective_wait": {"unit": "s", "is": "max(dt, backoff_wait*(0.5 + 0.5*jitter_share))"},
            "due_share": {"is": "min(1, dt/effective_wait)"},
            "queue_space": {"unit": "req", "is": "max(0[req], queue_capacity - queue)"},
            "est_drain_rate": {"unit": "req/s", "is": f"max(0.001[req/s], min(rate_limit, (pool_size*{one})/(service_seconds*slower)))"},
            "est_queue_wait": {"unit": "s", "is": "queue/est_drain_rate"},
        },
        "policies": [
            {"name": "refill_tokens", "set": {"tokens": "min(rate_burst, tokens + rate_limit*dt)"}},
            {
                "name": "plan_arrivals",
                "set": {
                    "admit_fresh": "min(arrivals + burst, queue_space)",
                    "overflow_fresh": "max(0[req], arrivals + burst - min(arrivals + burst, queue_space))",
                },
            },
            {
                "name": "arrive",
                "transfers": [
                    {"from": "outside", "to": "queue", "amount": "admit_fresh"},
                    {"from": "outside", "to": "dropped", "amount": "overflow_fresh"},
                ],
                "set": {
                    "overflow_total": f"overflow_total + overflow_fresh/{one}",
                    "fresh_starts": "fresh_starts*0.99 + admit_fresh",
                },
            },
            {
                "name": "plan_retries",
                "set": {"back_due": f"min(retrying, floor(retrying/{one}*due_share + uniform())*{one})"},
            },
            {
                "name": "split_retries",
                "set": {
                    "admit_retry": "min(back_due, queue_space)",
                    "overflow_retry": "max(0[req], back_due - min(back_due, queue_space))",
                },
            },
            {
                "name": "retry_admit",
                "transfers": [
                    {"from": "retrying", "to": "queue", "amount": "admit_retry"},
                    {"from": "retrying", "to": "dropped", "amount": "overflow_retry"},
                ],
                "set": {
                    "overflow_total": f"overflow_total + overflow_retry/{one}",
                    "retry_starts": "retry_starts*0.99 + admit_retry",
                },
            },
            {
                "name": "reset_queue_timeout",
                "set": {"timed_out_queue": "0[req]", "timed_out_retry": "0[req]", "timed_out_drop": "0[req]"},
            },
            {
                "name": "plan_queue_timeout",
                "when": "queue > 0[req] and est_queue_wait > acquire_timeout",
                "set": {"timed_out_queue": f"min(queue, max({one}, floor(queue/{one}*min(1, dt/max(acquire_timeout, dt)))*{one}))"},
            },
            {
                "name": "split_queue_timeout",
                "when": "timed_out_queue > 0[req]",
                "set": {
                    "timed_out_retry": "if(attempt < max_attempts, timed_out_queue, 0[req])",
                    "timed_out_drop": "if(attempt < max_attempts, 0[req], timed_out_queue)",
                    "attempt": "attempt + 1",
                },
            },
            {
                "name": "apply_queue_timeout",
                "when": "timed_out_queue > 0[req]",
                "transfers": [
                    {"from": "queue", "to": "retrying", "amount": "timed_out_retry"},
                    {"from": "queue", "to": "dropped", "amount": "timed_out_drop"},
                ],
            },
            {
                "name": "dispatch",
                "pool": "conn",
                "when": f"active == 0[req] and queue >= {one} and tokens >= {one}",
                "transfers": [{"from": "queue", "to": "active", "amount": one}],
                "set": {"tokens": f"tokens - {one}", "work_left": "service_seconds", "lease_left": "lease_ttl"},
            },
            {
                "name": "work",
                "pool": "conn",
                "when": "active > 0[req]",
                "set": {"work_left": "work_left - dt/slower", "lease_left": "lease_left - dt"},
            },
            {
                "name": "renew_lease",
                "pool": "conn",
                "when": "active > 0[req] and work_left > 0[s] and lease_left > 0[s] and lease_left <= lease_renew_before and lock_wait <= lease_renew_before",
                "set": {"lease_left": "lease_ttl"},
            },
            {
                "name": "lease_expire_route",
                "pool": "conn",
                "when": "active > 0[req] and work_left > 0[s] and lease_left <= 0[s]",
                "set": {"route_retry": "if(attempt < max_attempts and uniform() < expiry_retry_share, 1, 0)"},
            },
            {
                "name": "lease_expire",
                "pool": "conn",
                "when": "active > 0[req] and work_left > 0[s] and lease_left <= 0[s]",
                "transfers": [
                    {"from": "active", "to": "retrying", "amount": "if(route_retry == 1, active, 0[req])"},
                    {"from": "active", "to": "dropped", "amount": "if(route_retry == 0, active, 0[req])"},
                ],
                "set": {"lease_expiries": "lease_expiries + 1", "attempt": "attempt + 1", "work_left": "0[s]", "lease_left": "0[s]"},
            },
            {
                "name": "service_fail_route",
                "pool": "conn",
                "when": "active > 0[req] and work_left <= 0[s]",
                "set": {"failed_flag": "if(uniform() < failure_share, 1, 0)"},
            },
            {
                "name": "service_fail",
                "pool": "conn",
                "when": "active > 0[req] and work_left <= 0[s] and failed_flag == 1",
                "transfers": [
                    {"from": "active", "to": "retrying", "amount": "if(attempt < max_attempts, active, 0[req])"},
                    {"from": "active", "to": "dropped", "amount": "if(attempt < max_attempts, 0[req], active)"},
                ],
                "set": {"attempt": "attempt + 1", "work_left": "0[s]", "lease_left": "0[s]", "failed_flag": 0},
            },
            {
                "name": "service_finish",
                "pool": "conn",
                "when": "active > 0[req] and work_left <= 0[s] and failed_flag == 0",
                "transfers": [{"from": "active", "to": "done", "amount": "active"}],
                "set": {"attempt": "max(0, attempt*0.5)", "work_left": "0[s]", "lease_left": "0[s]"},
            },
            {
                "name": "give_up",
                "when": "attempt > max_attempts and retrying > 0[req]",
                "transfers": [{"from": "retrying", "to": "dropped", "amount": "retrying"}],
                "set": {"attempt": 0},
            },
            {
                "name": "watch_convoy",
                "set": {"convoy_seconds": "if(lock_wait > lock_max_wait or (queue > 0[req] and busy == 0[req] and tokens < 1[req]), convoy_seconds + 1, 0)"},
            },
        ],
        "ledgers": {"requests": {"stocks": ["active", "queue", "retrying", "done", "dropped"]}},
        "invariants": [
            {"name": "no retry storm", "value": "retry_starts/max(10[req], retry_starts + fresh_starts)", "max": limits["retry_share"]},
            {"name": "no queue collapse", "value": "overflow_total", "max": limits["queue_overflow_count"]},
            {"name": "no lease cascade", "value": "lease_expiries", "max": limits["lease_expiry_count"]},
            {"name": "no lock convoy", "value": "convoy_seconds", "max": limits["lock_convoy_seconds"]},
        ],
    }


def sweep_of(system: Mapping[str, Any], runs: int = RUNS) -> dict[str, Any]:
    """Fixed sweep specification for a ``chora.system-v1`` cascade model."""
    horizon = int(system.get("horizon_seconds", WINDOW))
    return {"schema": "chora.sweep-v2", "seeds": {"first": 0, "count": runs}, "window": min(max(WINDOW, 60), horizon)}


def _extract_schedule(system: Mapping[str, Any], run: Run) -> dict[str, Any]:
    """Derive a deterministic, zero-source reproduction schedule from the failing run trace."""
    finding = run.receipt["finding"]
    schedule: dict[str, Any] = {
        "window_start_second": int(finding["window_start"]),
        "breach_second": int(finding["tick"]),
        "burst_at_second": float(system["queue"]["burst_at_second"]),
        "burst_requests": float(system["queue"]["burst_requests"]),
        "steady_arrival_rate": float(system["queue"]["arrival_rate"]),
    }
    if run.trace is None:
        return schedule
    tbl = pa.ipc.open_file(run.trace).read_all()
    cols = {name: tbl[name].to_pylist() for name in tbl.column_names}
    ticks = cols.get("tick", [])
    if not ticks:
        return schedule
    if "queue" in cols:
        peak_q_idx = max(range(len(ticks)), key=lambda idx: cols["queue"][idx])
        schedule["peak_queue"] = float(cols["queue"][peak_q_idx])
        schedule["peak_queue_second"] = int(ticks[peak_q_idx])
    if "retrying" in cols:
        peak_r_idx = max(range(len(ticks)), key=lambda idx: cols["retrying"][idx])
        schedule["peak_retrying"] = float(cols["retrying"][peak_r_idx])
        schedule["peak_retrying_second"] = int(ticks[peak_r_idx])
    if "lease_expiries" in cols:
        first_exp = next((int(ticks[i]) for i, v in enumerate(cols["lease_expiries"]) if v > 0), None)
        schedule["first_lease_expiry_second"] = first_exp
        schedule["total_lease_expiries"] = float(cols["lease_expiries"][-1])
    if "overflow_total" in cols:
        first_ovf = next((int(ticks[i]) for i, v in enumerate(cols["overflow_total"]) if v > 0), None)
        schedule["first_overflow_second"] = first_ovf
        schedule["total_overflows"] = float(cols["overflow_total"][-1])
    return schedule


def build_reproduction_spec(system: Mapping[str, Any], run: Run) -> dict[str, Any]:
    """Generate a deterministic, zero-source reproduction test specification for a cascade lead."""
    finding = run.receipt["finding"]
    if finding is None:
        raise ChoraError("system.no_finding", "cannot build a reproduction spec for a passing sweep")
    failure = CAUSES.get(finding["where"], "CASCADE_BREACH")
    prevented_by = [c[0] if len(c) == 1 else list(c) for c in finding["counterfactual"]["prevented_by"]]
    body: dict[str, Any] = {
        "schema": REPRO_SPEC_SCHEMA,
        "kind": "model_result",
        "failure": failure,
        "invariant": finding["where"],
        "seed": int(finding["seed"]),
        "breach_second": int(finding["tick"]),
        "measured": finding["measured"],
        "limit": finding["limit"],
        "prevented_by": prevented_by,
        "system_sha256": digest(dict(system)),
        "model_sha256": run.receipt["model_sha256"],
        "receipt_sha256": digest(run.receipt),
        "parameters": copy.deepcopy(dict(system)),
        "schedule": _extract_schedule(system, run),
        "verification_contract": {
            "kind": "model_result",
            "lead_only_until_reproduced": True,
            "require_real_target_execution": True,
            "zero_source_isolated": True,
        },
    }
    return body | {"spec_sha256": digest(body)}


def verify_reproduction(finding: Mapping[str, Any], execution_receipt: Mapping[str, Any]) -> dict[str, Any]:
    """Promote a ``model_result`` lead to ``reproduced = True`` ONLY on a valid real-target execution receipt."""
    assert_zero_source(execution_receipt)
    out = copy.deepcopy(dict(finding))
    spec = out.get("reproduction_spec")
    if out.get("status") not in ("model_result", "reproduced") or not isinstance(spec, Mapping):
        raise ChoraError("system.verify", "only a model_result lead with a reproduction_spec can be verified")

    def stay_lead(reason: str) -> dict[str, Any]:
        out["status"] = "model_result"
        out["kind"] = "model_result"
        out["reproduced"] = False
        out["reproduction_receipt"] = None
        out["why"] = reason
        schema.check(FINDING_SCHEMA, out)
        return out

    if execution_receipt.get("target_executed") is not True:
        return stay_lead("execution receipt does not confirm real target execution (target_executed != true); remains model_result lead")
    if execution_receipt.get("mocked", False) is not False:
        return stay_lead("execution receipt indicates mocked target execution; remains model_result lead")
    if execution_receipt.get("reproduced") is not True:
        return stay_lead("real target execution did not reproduce the modeled cascade; remains model_result lead")
    if execution_receipt.get("spec_sha256") != spec.get("spec_sha256"):
        return stay_lead("execution receipt spec_sha256 does not match generated reproduction_spec; remains model_result lead")
    if execution_receipt.get("failure") != out.get("failure"):
        return stay_lead("execution receipt failure kind does not match modeled failure; remains model_result lead")
    receipt_digest = execution_receipt.get("receipt_sha256") or execution_receipt.get("execution_digest")
    if not isinstance(receipt_digest, str) or not _SHA256_RE.fullmatch(receipt_digest):
        return stay_lead("execution receipt is missing a valid 64-hex receipt_sha256/execution_digest; remains model_result lead")

    out["status"] = "reproduced"
    out["kind"] = "model_result"
    out["reproduced"] = True
    out["reproduction_receipt"] = copy.deepcopy(dict(execution_receipt))
    out["why"] = "reproduced against verified real target execution receipt"
    schema.check(FINDING_SCHEMA, out)
    return out


def hunt(
    system: Mapping[str, Any],
    out: Path,
    *,
    execution_receipt: Mapping[str, Any] | None = None,
    key: Ed25519PrivateKey | None = None,
    runs: int = RUNS,
    template_filename: str = SYSTEM_TEMPLATE_FILENAME,
) -> tuple[dict[str, Any], Run | None]:
    """Run a zero-source distributed system cascade sweep.

    - Rejects any raw source code payload fail-closed (``ZeroSourceViolation``).
    - If any required parameter is absent/null, writes ``chora-system.template.json`` into ``out`` and
      stops cleanly with ``status = "needs-parameters"`` (never guessing defaults).
    - On a cascade breach, emits ``kind = "model_result"``, ``reproduced = False`` (lead only) plus a
      deterministic ``reproduction_spec``. Marks ``reproduced = True`` ONLY when ``execution_receipt``
      passes real-target verification.
    """
    assert_zero_source(system)
    if execution_receipt is not None:
        assert_zero_source(execution_receipt)

    cleaned = _strip_template_meta(system)
    missing = missing_parameters(cleaned, SYSTEM_SCHEMA)
    if missing:
        template_path = write_template(out, SYSTEM_SCHEMA, partial=cleaned, missing=missing, filename=template_filename)
        result: dict[str, Any] = {
            "schema": FINDING_SCHEMA,
            "status": "needs-parameters",
            "kind": "model_result",
            "reproduced": False,
            "approved": False,
            "why": "missing required parameters: " + ", ".join(missing),
            "missing_parameters": missing,
            "template_path": str(template_path),
            "reproduction_spec": None,
            "reproduction_receipt": None,
        }
        schema.check(FINDING_SCHEMA, result)
        (out / "finding.json").write_text(dumps(result), encoding="utf-8")
        return result, None

    cfg = check(cleaned)
    model_doc = to_model(cfg)
    models.compile_model(model_doc)
    spec = sweep_of(cfg, runs)
    run = run_sweep(model_doc, spec, key)
    run.save(out / "run")

    found = run.receipt["finding"]
    if run.receipt["invalid"] and found is not None:
        raise ChoraError("system.invalid", f"the model's numbers cannot be trusted: {found['reason']} in {found['where']}")

    if found is None:
        passing: dict[str, Any] = {
            "schema": FINDING_SCHEMA,
            "status": "none",
            "kind": "model_result",
            "reproduced": False,
            "approved": True,
            "why": f"no cascade failure in {runs} runs",
            "system_sha256": digest(cfg),
            "model_sha256": digest(model_doc),
            "receipt_sha256": digest(run.receipt),
            "runs": int(run.receipt["runs"]),
            "breaches": 0,
            "share_of_runs": 0.0,
            "failure": None,
            "reproduction_spec": None,
            "reproduction_receipt": None,
        }
        schema.check(FINDING_SCHEMA, passing)
        (out / "finding.json").write_text(dumps(passing), encoding="utf-8")
        return passing, run

    repro_spec = build_reproduction_spec(cfg, run)
    (out / "reproduction_spec.json").write_text(dumps(repro_spec), encoding="utf-8")
    lead: dict[str, Any] = {
        "schema": FINDING_SCHEMA,
        "status": "model_result",
        "kind": "model_result",
        "reproduced": False,
        "approved": False,
        "why": "cascade detected by simulation (model_result lead only; requires real target reproduction)",
        "system_sha256": digest(cfg),
        "model_sha256": digest(model_doc),
        "receipt_sha256": digest(run.receipt),
        "runs": int(run.receipt["runs"]),
        "breaches": int(run.receipt["breaches"]),
        "share_of_runs": run.receipt["breaches"] / run.receipt["runs"],
        "failure": repro_spec["failure"],
        "seed": int(found["seed"]),
        "second": int(found["tick"]),
        "measured": found["measured"],
        "limit": found["limit"],
        "prevented_by": repro_spec["prevented_by"],
        "reproduction_spec": repro_spec,
        "reproduction_receipt": None,
    }
    if execution_receipt is not None:
        lead = verify_reproduction(lead, execution_receipt)
    schema.check(FINDING_SCHEMA, lead)
    (out / "finding.json").write_text(dumps(lead), encoding="utf-8")
    return lead, run
