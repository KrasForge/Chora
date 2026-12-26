"""ADR-0017 (`CHORA-231`, `CHORA-235`, `CHORA-236`) Pure C++17 Kernel v1 Python/Shell Adapter.

Executes ``chora.model-v1`` validation/sweeps and ``chora.csr-v1`` graph analyses via the compiled
C++17 ``chora-cli`` binary (linked against ``libchora_core.a``), enforcing:
- ``< 1 ms`` pre-flight provenance validation (``CHORA-INV-03``)
- Two-lane Oikos admission (Fast Interactive Lane ``<= 64 MiB`` / ``250 ms`` / 2 threads vs
  Heavy Batch Lane ``<= 1,024 MiB`` acquiring ``heavy_solver.flock`` and recording
  ``aristoteles.oikos.flock_wait_ms``)
- Sub-2 KiB spill pointers via ``Workspace``
"""

from __future__ import annotations

import contextlib
import fcntl
import hashlib
import json
import math
import os
import re
import shutil
import struct
import subprocess
import tempfile
import time
from collections.abc import Iterator, Mapping
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from chora import schema
from chora.canonical import digest, dumps, sha256
from chora.errors import ChoraError
from chora.workspace import LIMIT, Workspace

REPO_ROOT = Path(__file__).resolve().parents[2]

Q96 = 1 << 96
HALF_Q96 = 1 << 95
U64_MAX = (1 << 64) - 1
U256_MAX = (1 << 256) - 1
VALID_ROUNDING_MODES = frozenset({"floor", "ceil", "half_up"})

QUARANTINE_DIR = ".praxis/quarantine"
QUARANTINE_RECEIPT_FILENAME = "chora_quarantine_receipt.json"
_UNSAFE_ATTEMPT_CHARS = str.maketrans({c: "_" for c in '/\\:\0'})

FAST_LANE_ARENA_BYTES = 64 * 1024 * 1024  # 64 MiB
FAST_LANE_WALL_MS = 250.0
FAST_LANE_THREADS = 2
FAST_LANE_MAX_TRAJECTORIES = 256
FAST_LANE_MAX_CSR_EDGES = 50_000

HEAVY_LANE_ARENA_BYTES = 1024 * 1024 * 1024  # 1,024 MiB
DEFAULT_HEAVY_FLOCK_PATH = Path("/run/oikos/locks/heavy_solver.flock")

VALID_SOURCE_KINDS = frozenset(
    {
        "ast_extracted",
        "metron_attested",
        "noesis_cited",
        "morphe_lumped",
        "laplace_calibrated",
        "caller_assumed",
        "unbound",
    }
)

_SHA256_DIGEST_RE = re.compile(r"^sha256:[0-9a-fA-F]{64}$")


def is_valid_sha256_digest(value: Any) -> bool:
    """Return True iff ``value`` is a canonical ``sha256:<64-hex>`` digest."""
    return isinstance(value, str) and bool(_SHA256_DIGEST_RE.match(value))

FORBIDDEN_CORE_HEADERS = (
    "<fstream>",
    "<filesystem>",
    "<iostream>",
    "<chrono>",
    "<sys/socket.h>",
    "<pthread.h>",
    "<unistd.h>",
    "<cstdio>",
    "<stdio.h>",
    "<fcntl.h>",
    "<sys/file.h>",
    "<thread>",
)

_FORBIDDEN_INCLUDE_RE = re.compile(
    r"^\s*#\s*include\s*(?:" + "|".join(re.escape(h) for h in FORBIDDEN_CORE_HEADERS) + r")",
    re.MULTILINE,
)
_FAST_MATH_RE = re.compile(
    r"(-ffast-math|-Ofast|-funsafe-math-optimizations|-fassociative-math|-ffp-contract=(?:fast|on))"
)


@dataclass(frozen=True)
class LaneDecision:
    lane: str  # "fast" | "heavy" | "budget_exceeded"
    arena_estimate_bytes: int
    threads: int
    wall_cap_ms: float | None


@dataclass(frozen=True)
class PreflightResult:
    status: str  # "ok" | "needs_parameters" | "provenance_rejected"
    missing_parameters: list[str]
    rejected_parameters: list[str]
    exploratory_assumptions: bool
    input_provenance_merkle_root: str
    elapsed_ms: float
    quarantine_receipt_path: str | None = None


def _check_u256(value: int, name: str) -> int:
    if isinstance(value, bool) or not isinstance(value, int):
        raise ChoraError("fixed.parse", f"{name} must be an integer")
    if value < 0:
        raise ChoraError("fixed.underflow", f"{name} must be non-negative")
    if value > U256_MAX:
        raise ChoraError("fixed.overflow", f"{name} exceeds U256 range")
    return value


def _check_rounding(rounding: str) -> str:
    if rounding not in VALID_ROUNDING_MODES:
        raise ChoraError("fixed.rounding", f"invalid rounding mode: {rounding!r} (expected floor, ceil, or half_up)")
    return rounding


def mul_div_u256(a: int, b: int, denom: int, *, rounding: str = "floor") -> int:
    """Exact 512-bit intermediate ``(a * b) / denom`` matching C++ ``U256::mul_div`` bit-for-bit."""
    a_i = _check_u256(a, "a")
    b_i = _check_u256(b, "b")
    d_i = _check_u256(denom, "denom")
    mode = _check_rounding(rounding)
    if d_i == 0:
        raise ChoraError("fixed.div_zero", "division by zero in U256")
    prod = a_i * b_i
    q, r = divmod(prod, d_i)
    if r != 0:
        if mode == "ceil":
            q += 1
        elif mode == "half_up":
            half = d_i - (d_i >> 1)
            if r >= half:
                q += 1
    if q > U256_MAX:
        raise ChoraError("fixed.overflow", "512/256 quotient exceeds U256")
    return q


def q64_96_from_u64(v: int) -> int:
    """Convert an unsigned 64-bit integer to exact ``Q64.96`` (``v * 2^96``), matching C++ ``q64_96_from_u64``."""
    if isinstance(v, bool) or not isinstance(v, int):
        raise ChoraError("fixed.parse", "q64_96_from_u64 operand must be an integer")
    if v < 0:
        raise ChoraError("fixed.underflow", "q64_96_from_u64 operand must be non-negative")
    if v > U64_MAX:
        raise ChoraError("fixed.overflow", "q64_96_from_u64 operand exceeds u64")
    return v << 96


def q64_96_mul(a: int, b: int, *, rounding: str = "floor") -> int:
    """Exact ``Q64.96`` multiplication ``(a * b) / 2^96`` matching C++ ``U256::q64_96_mul`` bit-for-bit."""
    return mul_div_u256(a, b, Q96, rounding=rounding)


def q64_96_div(a: int, b: int, *, rounding: str = "floor") -> int:
    """Exact ``Q64.96`` division ``(a * 2^96) / b`` matching C++ ``U256::q64_96_div`` bit-for-bit."""
    return mul_div_u256(a, Q96, b, rounding=rounding)


def q64_96_sqrt(x: int, *, rounding: str = "floor") -> int:
    """Exact ``Q64.96`` square root ``sqrt(x * 2^96)`` matching C++ ``U256::q64_96_sqrt`` bit-for-bit."""
    x_i = _check_u256(x, "x")
    mode = _check_rounding(rounding)
    scaled = x_i << 96
    root = math.isqrt(scaled)
    rem = scaled - root * root
    if rem != 0 and (mode == "ceil" or (mode == "half_up" and rem > root)):
        root += 1
    if root > U256_MAX:
        raise ChoraError("fixed.overflow", "q64_96_sqrt result exceeds U256")
    return root


def _sanitize_attempt_id(attempt_id: str) -> str:
    cleaned = attempt_id.translate(_UNSAFE_ATTEMPT_CHARS).replace("..", "_").lstrip(".")[:128]
    return cleaned or "attempt"


def write_quarantine_receipt(
    workspace_root: Path | str,
    attempt_id: str,
    diagnostic: Mapping[str, Any],
) -> str:
    """Write a compact diagnostic receipt to ``.praxis/quarantine/<attempt>/chora_quarantine_receipt.json``.

    Returns the workspace-relative POSIX path to the written quarantine receipt.
    """
    root = Path(workspace_root).resolve()
    safe_attempt = _sanitize_attempt_id(attempt_id)
    rel_dir = Path(QUARANTINE_DIR) / safe_attempt
    target_dir = (root / rel_dir).resolve()
    if not target_dir.is_relative_to(root):
        raise ChoraError("workspace.outside", "quarantine attempt path escapes workspace")
    target_dir.mkdir(parents=True, exist_ok=True)
    target_file = target_dir / QUARANTINE_RECEIPT_FILENAME

    body: dict[str, Any] = {
        "schema": "chora.quarantine-receipt-v1",
        "attempt_id": safe_attempt,
        "status": str(diagnostic.get("status", "needs_parameters")),
        "model_id": str(diagnostic.get("model_id", "")),
        "model_sha256": str(diagnostic.get("model_sha256", "")),
        "input_provenance_merkle_root": str(diagnostic.get("input_provenance_merkle_root", "")),
        "missing_parameters": list(diagnostic.get("missing_parameters") or []),
        "rejected_parameters": list(diagnostic.get("rejected_parameters") or []),
        "exploratory_assumptions": bool(diagnostic.get("exploratory_assumptions", False)),
        "elapsed_ms": round(float(diagnostic.get("elapsed_ms", 0.0)), 4),
    }
    body["receipt_sha256"] = digest(body)
    target_file.write_text(dumps(body), encoding="utf-8")
    return (rel_dir / QUARANTINE_RECEIPT_FILENAME).as_posix()


def _u64_le(val: int) -> bytes:
    return struct.pack("<Q", val & 0xFFFFFFFFFFFFFFFF)


def _f64_le(val: float) -> bytes:
    if val == 0.0:
        val = 0.0
    return struct.pack("<d", float(val))


def _str_len_prefixed(text: str) -> bytes:
    raw = text.encode("utf-8")
    return _u64_le(len(raw)) + raw


def _hash_param_leaf(key: str, spec: Mapping[str, Any]) -> bytes:
    h = hashlib.sha256()
    h.update(b"leaf:")
    h.update(_str_len_prefixed(key))
    h.update(_str_len_prefixed(str(spec.get("type", "f64"))))
    h.update(_str_len_prefixed(str(spec.get("source_kind", "unbound"))))
    h.update(_str_len_prefixed(str(spec.get("source_ref", ""))))
    h.update(_str_len_prefixed(str(spec.get("source_digest", ""))))
    status_unbound = spec.get("status") == "unbound"
    h.update(_u64_le(1 if status_unbound else 0))

    raw_val = spec.get("value")
    raw_range = spec.get("range")
    has_val = raw_val is not None or (isinstance(raw_range, list) and len(raw_range) == 2)
    h.update(_u64_le(1 if has_val else 0))
    if has_val:
        if isinstance(raw_val, str):
            h.update(_str_len_prefixed(raw_val))
        elif isinstance(raw_val, list) and len(raw_val) == 2:
            h.update(_f64_le(0.5 * (float(raw_val[0]) + float(raw_val[1]))))
        elif raw_val is not None:
            h.update(_f64_le(float(raw_val)))
        elif isinstance(raw_range, list) and len(raw_range) == 2:
            h.update(_f64_le(0.5 * (float(raw_range[0]) + float(raw_range[1]))))

    has_range = (isinstance(raw_range, list) and len(raw_range) == 2) or (
        isinstance(raw_val, list) and len(raw_val) == 2
    )
    h.update(_u64_le(1 if has_range else 0))
    if has_range:
        pair = raw_range if (isinstance(raw_range, list) and len(raw_range) == 2) else raw_val
        assert isinstance(pair, list)
        h.update(_f64_le(float(pair[0])))
        h.update(_f64_le(float(pair[1])))
    return h.digest()


def _merkle_root(leaves: list[bytes]) -> str:
    if not leaves:
        return hashlib.sha256(b"empty_provenance").hexdigest()
    level = list(leaves)
    while len(level) > 1:
        nxt: list[bytes] = []
        for i in range(0, len(level), 2):
            left = level[i]
            right = level[i + 1] if i + 1 < len(level) else left
            nxt.append(hashlib.sha256(b"node:" + left + right).digest())
        level = nxt
    return level[0].hex()


def validate_provenance(
    model: Mapping[str, Any],
    *,
    workspace_root: Path | str | None = None,
    attempt_id: str | None = None,
) -> PreflightResult:
    """Pure `< 1 ms` pre-flight provenance check matching C++ `chora::core::validate_provenance`.

    When halted with ``needs_parameters`` or ``provenance_rejected`` and ``workspace_root`` is
    supplied, writes a compact diagnostic receipt to
    ``.praxis/quarantine/<attempt>/chora_quarantine_receipt.json`` and returns its relative path
    in ``PreflightResult.quarantine_receipt_path``.
    """
    t0 = time.perf_counter_ns()
    policy = model.get("provenance_policy") or {}
    allow_caller = bool(policy.get("allow_caller_assumed", False))
    halt_unbound = bool(policy.get("halt_on_unbound", True))
    params = model.get("parameters") or {}

    missing: list[str] = []
    rejected: list[str] = []
    exploratory = False
    leaves: list[bytes] = []

    for key in sorted(params.keys()):
        p = params[key]
        if not isinstance(p, Mapping):
            rejected.append(key)
            continue
        leaves.append(_hash_param_leaf(key, p))
        source_kind = str(p.get("source_kind", "unbound"))
        status_unbound = p.get("status") == "unbound"
        has_val = p.get("value") is not None
        has_range = isinstance(p.get("range"), list) and len(p["range"]) == 2

        if status_unbound or source_kind == "unbound" or (not has_val and not has_range):
            missing.append(key)
            continue
        if source_kind not in VALID_SOURCE_KINDS:
            rejected.append(key)
            continue
        if source_kind == "laplace_calibrated" and not is_valid_sha256_digest(p.get("source_digest")):
            rejected.append(key)
            continue
        if source_kind == "caller_assumed":
            exploratory = True
            if not allow_caller:
                rejected.append(key)

    root_hex = _merkle_root(leaves)
    if missing and halt_unbound:
        status = "needs_parameters"
    elif rejected:
        status = "provenance_rejected"
    else:
        status = "ok"

    quarantine_path: str | None = None
    if status != "ok" and workspace_root is not None:
        resolved_attempt = attempt_id or f"preflight-{root_hex[:12]}"
        elapsed_so_far_ms = (time.perf_counter_ns() - t0) / 1e6
        quarantine_path = write_quarantine_receipt(
            workspace_root,
            resolved_attempt,
            {
                "status": status,
                "model_id": str(model.get("model_id", "")),
                "model_sha256": sha256(dumps(dict(model)).encode("utf-8")),
                "input_provenance_merkle_root": root_hex,
                "missing_parameters": missing,
                "rejected_parameters": rejected,
                "exploratory_assumptions": exploratory,
                "elapsed_ms": elapsed_so_far_ms,
            },
        )

    elapsed_ms = (time.perf_counter_ns() - t0) / 1e6
    return PreflightResult(
        status=status,
        missing_parameters=missing,
        rejected_parameters=rejected,
        exploratory_assumptions=exploratory,
        input_provenance_merkle_root=root_hex,
        elapsed_ms=elapsed_ms,
        quarantine_receipt_path=quarantine_path,
    )


def find_chora_cli() -> Path:
    """Locate the compiled C++17 ``chora-cli`` binary."""
    env_bin = os.environ.get("CHORA_CLI_BIN")
    if env_bin:
        p = Path(env_bin)
        if p.is_file() and os.access(p, os.X_OK):
            return p

    candidates = [
        REPO_ROOT / "build-adr0017-gcc" / "chora-cli",
        REPO_ROOT / "build-adr0017-clang" / "chora-cli",
        REPO_ROOT / "build" / "chora-cli",
        REPO_ROOT / "build-clang" / "chora-cli",
        REPO_ROOT / "build-py" / "chora-cli",
    ]
    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    found = shutil.which("chora-cli")
    if found:
        return Path(found)
    raise ChoraError("kernel.binary", "compiled chora-cli binary not found; build with CMake or set CHORA_CLI_BIN")


_BINARY_SHA256_CACHE: dict[tuple[str, int, int], str] = {}


def binary_sha256(cli_path: Path | None = None) -> str:
    path = cli_path or find_chora_cli()
    st = path.stat()
    cache_key = (str(path), st.st_mtime_ns, st.st_size)
    cached = _BINARY_SHA256_CACHE.get(cache_key)
    if cached is not None:
        return cached
    digest_hex = sha256(path.read_bytes())
    _BINARY_SHA256_CACHE[cache_key] = digest_hex
    return digest_hex


def estimate_model_arena_bytes(model: Mapping[str, Any]) -> int:
    det = model.get("determinism") or {}
    trajs = int(det.get("trajectories", 1))
    state_count = max(1, len(model.get("state") or {}))
    param_count = max(1, len(model.get("parameters") or {}))
    # Conservative per-trajectory working set estimate
    return trajs * ((state_count + param_count) * 16 + 256) + 1024 * 1024


def estimate_csr_arena_bytes(csr_doc: Mapping[str, Any]) -> int:
    num_nodes = int(csr_doc.get("num_nodes", 0))
    num_edges = len(csr_doc.get("col_idx") or [])
    return (num_nodes + 1) * 4 + num_edges * 12 + num_nodes * (64 + 64)


def classify_model_lane(model: Mapping[str, Any], *, requested_threads: int | None = None) -> LaneDecision:
    det = model.get("determinism") or {}
    trajs = int(det.get("trajectories", 1))
    est = estimate_model_arena_bytes(model)
    if est > HEAVY_LANE_ARENA_BYTES:
        return LaneDecision("budget_exceeded", est, 0, None)
    is_fast = est <= FAST_LANE_ARENA_BYTES and trajs <= FAST_LANE_MAX_TRAJECTORIES
    if is_fast:
        threads = min(FAST_LANE_THREADS, requested_threads or int(det.get("threads", FAST_LANE_THREADS)))
        return LaneDecision("fast", est, max(1, threads), FAST_LANE_WALL_MS)
    threads = requested_threads or int(det.get("threads", min(4, os.cpu_count() or 1)))
    return LaneDecision("heavy", est, max(1, threads), None)


def classify_csr_lane(csr_doc: Mapping[str, Any]) -> LaneDecision:
    est = estimate_csr_arena_bytes(csr_doc)
    cap = int((csr_doc.get("params") or {}).get("arena_cap_bytes", HEAVY_LANE_ARENA_BYTES))
    if est > min(HEAVY_LANE_ARENA_BYTES, cap):
        return LaneDecision("budget_exceeded", est, 0, None)
    num_edges = len(csr_doc.get("col_idx") or [])
    if est <= FAST_LANE_ARENA_BYTES and num_edges <= FAST_LANE_MAX_CSR_EDGES:
        return LaneDecision("fast", est, FAST_LANE_THREADS, FAST_LANE_WALL_MS)
    return LaneDecision("heavy", est, min(4, os.cpu_count() or 1), None)


def resolve_flock_path(flock_path: Path | str | None = None, *, fallback_dir: Path | None = None) -> Path:
    if flock_path is not None:
        return Path(flock_path)
    env_path = os.environ.get("CHORA_HEAVY_FLOCK_PATH")
    if env_path:
        return Path(env_path)
    default = DEFAULT_HEAVY_FLOCK_PATH
    try:
        default.parent.mkdir(parents=True, exist_ok=True)
        return default
    except OSError:
        base = fallback_dir if fallback_dir is not None else Path(tempfile.gettempdir())
        return base / "heavy_solver.flock"


@contextlib.contextmanager
def acquire_heavy_flock(
    flock_path: Path | str | None = None,
    *,
    fallback_dir: Path | None = None,
) -> Iterator[float]:
    """Acquire exclusive POSIX ``heavy_solver.flock`` and yield ``flock_wait_ms``."""
    target = resolve_flock_path(flock_path, fallback_dir=fallback_dir)
    target.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(target), os.O_CREAT | os.O_RDWR, 0o600)
    try:
        t0 = time.monotonic_ns()
        fcntl.flock(fd, fcntl.LOCK_EX)
        wait_ms = (time.monotonic_ns() - t0) / 1e6
        yield wait_ms
    finally:
        with contextlib.suppress(OSError):
            fcntl.flock(fd, fcntl.LOCK_UN)
        os.close(fd)


def _run_cli(args: list[str], payload_json: str, *, timeout_s: float | None = None) -> dict[str, Any]:
    cli = find_chora_cli()
    try:
        proc = subprocess.run(
            [str(cli), *args],
            input=payload_json.encode("utf-8"),
            capture_output=True,
            timeout=timeout_s,
            check=False,
        )
    except subprocess.TimeoutExpired as exc:
        raise ChoraError("limit.time", f"chora-cli exceeded wall cap ({timeout_s}s)") from exc
    if proc.returncode != 0:
        err = proc.stderr.decode("utf-8", errors="replace").strip()
        raise ChoraError("kernel.exec", err or f"chora-cli exited with status {proc.returncode}")
    try:
        parsed: dict[str, Any] = json.loads(proc.stdout.decode("utf-8"))
    except ValueError as exc:
        raise ChoraError("kernel.output", "chora-cli produced invalid JSON") from exc
    return parsed


def validate_model(
    model: Mapping[str, Any],
    *,
    cli_path: Path | None = None,
    workspace_root: Path | str | None = None,
    attempt_id: str | None = None,
) -> dict[str, Any]:
    """Pre-flight schema + `< 1 ms` provenance validation for ``chora.model-v1``."""
    schema.check("chora.model-v1", model)
    preflight = validate_provenance(model, workspace_root=workspace_root, attempt_id=attempt_id)
    canonical_str = dumps(dict(model))
    model_sha = sha256(canonical_str.encode("utf-8"))
    bin_sha = binary_sha256(cli_path)

    if preflight.status != "ok":
        out_sha = sha256(f"{preflight.status}|{model_sha}|{preflight.input_provenance_merkle_root}".encode())
        receipt: dict[str, Any] = {
            "schema": "chora.receipt-v1",
            "status": preflight.status,
            "model_id": str(model["model_id"]),
            "chora_binary_sha256": bin_sha,
            "model_sha256": model_sha,
            "input_provenance_merkle_root": preflight.input_provenance_merkle_root,
            "master_seed": int((model.get("determinism") or {}).get("master_seed", 0)),
            "output_sha256": out_sha,
            "trajectories_executed": 0,
            "violations_count": 0,
            "exploratory_assumptions": preflight.exploratory_assumptions,
            "missing_parameters": preflight.missing_parameters,
            "rejected_parameters": preflight.rejected_parameters,
            "lane": "fast",
            "flock_wait_ms": 0.0,
            "min_violating_witness": None,
        }
        if preflight.quarantine_receipt_path is not None:
            receipt["quarantine_receipt"] = preflight.quarantine_receipt_path
        schema.check("chora.receipt-v1", receipt)
        return receipt

    # Fast lane: verify expression compilation via C++17 chora-cli validate-model
    receipt = _run_cli(["validate-model", "-"], canonical_str, timeout_s=5.0)
    receipt["lane"] = "fast"
    receipt["flock_wait_ms"] = 0.0
    schema.check("chora.receipt-v1", receipt)
    return receipt


def run_sweep(
    model: Mapping[str, Any],
    *,
    threads: int | None = None,
    flock_path: Path | str | None = None,
    fallback_dir: Path | None = None,
    force_lane: str | None = None,
    workspace_root: Path | str | None = None,
    attempt_id: str | None = None,
) -> dict[str, Any]:
    """Execute ``chora.model-v1`` sweep in C++17 with provenance gate and two-lane Oikos admission."""
    schema.check("chora.model-v1", model)
    preflight = validate_provenance(model, workspace_root=workspace_root, attempt_id=attempt_id)
    canonical_str = dumps(dict(model))

    # Halt in < 1 ms before launching C++ sweep or acquiring flock if provenance fails!
    if preflight.status != "ok":
        model_sha = sha256(canonical_str.encode("utf-8"))
        out_sha = sha256(f"{preflight.status}|{model_sha}|{preflight.input_provenance_merkle_root}".encode())
        halted_receipt: dict[str, Any] = {
            "schema": "chora.receipt-v1",
            "status": preflight.status,
            "model_id": str(model["model_id"]),
            "chora_binary_sha256": binary_sha256(),
            "model_sha256": model_sha,
            "input_provenance_merkle_root": preflight.input_provenance_merkle_root,
            "master_seed": int((model.get("determinism") or {}).get("master_seed", 0)),
            "output_sha256": out_sha,
            "trajectories_executed": 0,
            "violations_count": 0,
            "exploratory_assumptions": preflight.exploratory_assumptions,
            "missing_parameters": preflight.missing_parameters,
            "rejected_parameters": preflight.rejected_parameters,
            "lane": "fast",
            "flock_wait_ms": 0.0,
            "min_violating_witness": None,
        }
        if preflight.quarantine_receipt_path is not None:
            halted_receipt["quarantine_receipt"] = preflight.quarantine_receipt_path
        schema.check("chora.receipt-v1", halted_receipt)
        return halted_receipt

    decision = classify_model_lane(model, requested_threads=threads)
    if force_lane in ("fast", "heavy") and decision.lane != "budget_exceeded":
        decision = LaneDecision(
            lane=force_lane,
            arena_estimate_bytes=decision.arena_estimate_bytes,
            threads=FAST_LANE_THREADS if force_lane == "fast" else (threads or decision.threads),
            wall_cap_ms=FAST_LANE_WALL_MS if force_lane == "fast" else None,
        )

    if decision.lane == "budget_exceeded":
        model_sha = sha256(canonical_str.encode("utf-8"))
        receipt: dict[str, Any] = {
            "schema": "chora.receipt-v1",
            "status": "budget_exceeded",
            "model_id": str(model["model_id"]),
            "chora_binary_sha256": binary_sha256(),
            "model_sha256": model_sha,
            "input_provenance_merkle_root": preflight.input_provenance_merkle_root,
            "master_seed": int((model.get("determinism") or {}).get("master_seed", 0)),
            "output_sha256": sha256(f"budget_exceeded|{model_sha}".encode()),
            "trajectories_executed": 0,
            "violations_count": 0,
            "exploratory_assumptions": preflight.exploratory_assumptions,
            "missing_parameters": [],
            "rejected_parameters": [],
            "lane": "heavy",
            "flock_wait_ms": 0.0,
            "min_violating_witness": None,
        }
        schema.check("chora.receipt-v1", receipt)
        return receipt

    cli_args = ["run-sweep", "-", "--threads", str(decision.threads)]
    flock_wait_ms = 0.0
    if decision.lane == "heavy":
        with acquire_heavy_flock(flock_path, fallback_dir=fallback_dir) as waited:
            flock_wait_ms = waited
            receipt = _run_cli(cli_args, canonical_str, timeout_s=120.0)
    else:
        receipt = _run_cli(cli_args, canonical_str, timeout_s=max(2.0, (decision.wall_cap_ms or 250.0) / 1000.0 * 8.0))

    receipt["lane"] = decision.lane
    receipt["flock_wait_ms"] = round(flock_wait_ms, 3)
    schema.check("chora.receipt-v1", receipt)
    if receipt.get("min_violating_witness") is not None:
        schema.check("chora.witness-v1", receipt["min_violating_witness"])
    return receipt


def run_model_v1(
    model: Mapping[str, Any],
    *,
    threads: int | None = None,
    flock_path: Path | str | None = None,
    fallback_dir: Path | None = None,
    force_lane: str | None = None,
    workspace_root: Path | str | None = None,
    attempt_id: str | None = None,
) -> dict[str, Any]:
    """Canonical ``chora.model-v1`` sweep entry point with provenance gate and quarantine receipt support."""
    return run_sweep(
        model,
        threads=threads,
        flock_path=flock_path,
        fallback_dir=fallback_dir,
        force_lane=force_lane,
        workspace_root=workspace_root,
        attempt_id=attempt_id,
    )


def analyze_csr(
    csr_doc: Mapping[str, Any],
    *,
    flock_path: Path | str | None = None,
    fallback_dir: Path | None = None,
    viewport_out: Path | None = None,
    force_lane: str | None = None,
) -> tuple[dict[str, Any], bytes | None]:
    """Execute ``chora.csr-v1`` graph analysis in C++17 with two-lane admission & 64-byte CHORAVP1."""
    schema.check("chora.csr-v1", csr_doc)
    decision = classify_csr_lane(csr_doc)
    if force_lane in ("fast", "heavy") and decision.lane != "budget_exceeded":
        decision = LaneDecision(
            lane=force_lane,
            arena_estimate_bytes=decision.arena_estimate_bytes,
            threads=FAST_LANE_THREADS if force_lane == "fast" else decision.threads,
            wall_cap_ms=FAST_LANE_WALL_MS if force_lane == "fast" else None,
        )

    canonical_str = dumps(dict(csr_doc))
    if decision.lane == "budget_exceeded":
        gsha = sha256(canonical_str.encode("utf-8"))
        return (
            {
                "schema": "chora.csr.result-v1",
                "status": "budget_exceeded",
                "graph_id": str(csr_doc["graph_id"]),
                "chora_binary_sha256": binary_sha256(),
                "graph_sha256": gsha,
                "output_sha256": sha256(f"budget_exceeded|{gsha}".encode()),
                "num_nodes": int(csr_doc["num_nodes"]),
                "num_edges": len(csr_doc["col_idx"]),
                "arena_estimate_bytes": decision.arena_estimate_bytes,
                "lane": "heavy",
                "flock_wait_ms": 0.0,
            },
            None,
        )

    want_vp = "choravp1" in (csr_doc.get("operators") or [])
    tmp_vp: Path | None = None
    vp_bytes: bytes | None = None
    try:
        cli_args = ["analyze-csr", "-"]
        if want_vp:
            if viewport_out is not None:
                vp_target = viewport_out
            else:
                fd, name = tempfile.mkstemp(prefix="choravp1_", suffix=".bin")
                os.close(fd)
                tmp_vp = Path(name)
                vp_target = tmp_vp
            cli_args.extend(["--viewport-out", str(vp_target)])
        else:
            vp_target = None

        flock_wait_ms = 0.0
        if decision.lane == "heavy":
            with acquire_heavy_flock(flock_path, fallback_dir=fallback_dir) as waited:
                flock_wait_ms = waited
                result = _run_cli(cli_args, canonical_str, timeout_s=120.0)
        else:
            result = _run_cli(cli_args, canonical_str, timeout_s=10.0)

        if vp_target is not None and vp_target.is_file():
            vp_bytes = vp_target.read_bytes()
    finally:
        if tmp_vp is not None:
            tmp_vp.unlink(missing_ok=True)

    result["lane"] = decision.lane
    result["flock_wait_ms"] = round(flock_wait_ms, 3)
    return result, vp_bytes


def spill_compact_response(
    ws: Workspace,
    payload: dict[str, Any],
    *,
    optional_keys: tuple[str, ...] = (),
    viewport_bytes: bytes | None = None,
) -> str:
    """Ensure response stays strictly `< 2 KiB`, spilling full receipt / CHORAVP1 into `.praxis/artifacts/`."""
    full_uri = ws.artifact(dumps(payload).encode("utf-8"), "json")
    compact = dict(payload)
    compact["spill_uri"] = full_uri
    if viewport_bytes is not None:
        compact["viewport_uri"] = ws.artifact(viewport_bytes, "bin")

    # Strip large per-node vectors before checking size so summary stays compact
    for large_key in (
        "pagerank",
        "eigenvector_centrality",
        "betweenness_centrality",
        "wcc",
        "scc",
        "shortest_path",
        "widest_path",
        "percolation_rounds_by_node",
    ):
        val = compact.get(large_key)
        if isinstance(val, list) and len(val) > 16:
            compact[large_key] = val[:16]

    text = dumps(compact)
    if len(text.encode("utf-8")) < LIMIT:
        return text

    for key in optional_keys:
        compact.pop(key, None)
        text = dumps(compact)
        if len(text.encode("utf-8")) < LIMIT:
            return text

    # Guaranteed sub-2 KiB minimal receipt envelope
    minimal: dict[str, Any] = {
        str(k): compact[k]
        for k in (
            "schema",
            "status",
            "model_id",
            "graph_id",
            "chora_binary_sha256",
            "model_sha256",
            "graph_sha256",
            "input_provenance_merkle_root",
            "master_seed",
            "output_sha256",
            "trajectories_executed",
            "violations_count",
            "lane",
            "flock_wait_ms",
            "spill_uri",
            "quarantine_receipt",
            "viewport_uri",
            "choravp1_sha256",
            "missing_parameters",
            "rejected_parameters",
        )
        if k in compact
    }
    return ws.fit(minimal, ("missing_parameters", "rejected_parameters", "viewport_uri"))


def validate_model_service(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    *,
    attempt_id: str | None = None,
) -> str:
    doc = ws.document(model_uri)
    receipt = validate_model(doc, workspace_root=ws.root, attempt_id=attempt_id)
    receipt["ok"] = True
    receipt["approved"] = receipt["status"] == "verified_envelope"
    return spill_compact_response(ws, receipt, optional_keys=("summary", "min_violating_witness"))


def run_sweep_service(
    ws: Workspace,
    model_uri: str | dict[str, Any],
    *,
    threads: int | None = None,
    flock_path: Path | str | None = None,
    attempt_id: str | None = None,
) -> str:
    doc = ws.document(model_uri)
    receipt = run_sweep(
        doc,
        threads=threads,
        flock_path=flock_path,
        fallback_dir=ws.root / ".chora",
        workspace_root=ws.root,
        attempt_id=attempt_id,
    )
    receipt["ok"] = True
    receipt["approved"] = receipt["status"] == "verified_envelope"
    if receipt.get("min_violating_witness") is not None:
        receipt["witness_uri"] = ws.artifact(dumps(receipt["min_violating_witness"]).encode("utf-8"), "json")
    return spill_compact_response(ws, receipt, optional_keys=("min_violating_witness", "summary"))


def analyze_csr_service(
    ws: Workspace,
    csr_uri: str | dict[str, Any],
    *,
    flock_path: Path | str | None = None,
) -> str:
    doc = ws.document(csr_uri)
    result, vp_bytes = analyze_csr(doc, flock_path=flock_path, fallback_dir=ws.root / ".chora")
    result["ok"] = True
    result["approved"] = result["status"] == "verified_envelope"
    return spill_compact_response(
        ws,
        result,
        optional_keys=(
            "pagerank",
            "eigenvector_centrality",
            "betweenness_centrality",
            "wcc",
            "scc",
            "shortest_path",
            "widest_path",
            "percolation_rounds_by_node",
        ),
        viewport_bytes=vp_bytes,
    )


def check_pure_core_firewall(repo_root: Path = REPO_ROOT) -> list[str]:
    """Check CHORA-INV-02 pure-core header & fast-math firewall across ``src/core/`` and ``CMakeLists.txt``."""
    violations: list[str] = []
    core_dir = repo_root / "src" / "core"
    if not core_dir.is_dir():
        return [f"missing pure core directory: {core_dir}"]

    for path in sorted(core_dir.rglob("*")):
        if not path.is_file() or path.suffix not in (".h", ".hpp", ".cpp", ".cc", ".c"):
            continue
        text = path.read_text(encoding="utf-8")
        rel = path.relative_to(repo_root).as_posix()
        for match in _FORBIDDEN_INCLUDE_RE.finditer(text):
            violations.append(f"{rel}: forbidden include: {match.group(0).strip()}")
        for match in _FAST_MATH_RE.finditer(text):
            violations.append(f"{rel}: forbidden fast-math flag: {match.group(0)}")

    cmake_file = repo_root / "CMakeLists.txt"
    if not cmake_file.is_file():
        violations.append("missing CMakeLists.txt")
    else:
        cmake_text = cmake_file.read_text(encoding="utf-8")
        for req in ("-ffp-contract=off", "-fno-fast-math", "-fno-associative-math"):
            if req not in cmake_text:
                violations.append(f"CMakeLists.txt: missing required flag {req}")
        for lineno, line in enumerate(cmake_text.splitlines(), 1):
            if "MATCHES" in line or line.lstrip().startswith("#"):
                continue
            fm_match = _FAST_MATH_RE.search(line)
            if fm_match:
                violations.append(f"CMakeLists.txt:{lineno}: forbidden fast-math flag enabled: {fm_match.group(0)}")
    return violations
